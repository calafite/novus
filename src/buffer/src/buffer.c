/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-31
 */
#include "buffer_internal.h"

#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/undo.h"
#include "buffer_test_internal.h"
#include "change_internal.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "piece_tree_internal.h"
#include "store_internal.h"

#include <assert.h>

/**
 * compare two file stat snapshots for identity and modification equality.
 *
 * @param left first stat snapshot
 * @param right second stat snapshot
 * @return true when device, inode, size, and modification timestamps match
 */
bool buffer_stat_matches_disk(const FileStat* left, const FileStat* right) {
    return left->dev == right->dev && left->ino == right->ino && left->size == right->size
           && left->mtime_sec == right->mtime_sec && left->mtime_nsec == right->mtime_nsec
           && left->ctime_sec == right->ctime_sec && left->ctime_nsec == right->ctime_nsec;
}

/**
 * compare file identity, size, and modification time after a path-only rename.
 *
 * @param left first file snapshot
 * @param right second file snapshot
 * @return true when rename-compatible metadata is unchanged
 */
static bool stat_matches_rename(const FileStat* left, const FileStat* right) {
    return left->dev == right->dev && left->ino == right->ino && left->size == right->size
           && left->mtime_sec == right->mtime_sec && left->mtime_nsec == right->mtime_nsec;
}

/**
 * trigger piece compaction automatically when undo limits bound history growth.
 *
 * @param buffer target document buffer
 * @return execution status; STATUS_OK on success or compaction error status
 */
static ExecStatus maybe_auto_compact(Buffer* buffer) {
    if (buffer->undo_limit >= UNDO_LIMIT_UNLIMITED || buffer->pieces.last_compact_cap == 0) {
        return STATUS_OK;
    }
    u64 cap = static_cast(u64, slab_capacity(buffer->pieces.nodes));
    if (cap >= static_cast(u64, buffer->pieces.last_compact_cap) * 2ULL) {
        return buffer_compact_pieces(buffer);
    }
    return STATUS_OK;
}

/**
 * notify attached observers of committed change records.
 *
 * @param buffer source document buffer
 * @param changes committed change set to broadcast
 */
static void notify_changes(const Buffer* buffer, const ChangeSet* changes) {
    if (buffer->observers == nullptr || changes == nullptr) {
        return;
    }
    u64 count = byte_buffer_length(buffer->observers) / static_cast(u64, sizeof(BufferObserver));
    const BufferObserver* items =
        reinterpret_cast(const BufferObserver*, byte_buffer_data(buffer->observers));
    for (u64 index = 0; index < count; index += 1U) {
        BufferObserver observer = items[index];
        if (observer.vtable != nullptr && observer.vtable->on_changes != nullptr) {
            observer.vtable->on_changes(observer.context, changes);
        }
    }
}

/**
 * notify attached observers of emitted undo or redo navigation steps.
 *
 * @param buffer source document buffer
 * @param steps step array describing the navigation path
 * @param count number of entries in steps
 */
static void notify_undo_steps(const Buffer* buffer, const UndoStep* steps, u64 count) {
    if (buffer->observers == nullptr || count == 0) {
        return;
    }
    u64 observer_count =
        byte_buffer_length(buffer->observers) / static_cast(u64, sizeof(BufferObserver));
    const BufferObserver* items =
        reinterpret_cast(const BufferObserver*, byte_buffer_data(buffer->observers));
    for (u64 index = 0; index < observer_count; index += 1U) {
        BufferObserver observer = items[index];
        if (observer.vtable != nullptr && observer.vtable->on_undo_steps != nullptr) {
            observer.vtable->on_undo_steps(observer.context, steps, count);
        }
    }
}

/**
 * release a buffer handle and all resources it owns.
 *
 * safely ignores a null pointer.
 *
 * @param buffer handle to destroy, or null for a no-op
 */
void buffer_destroy(Buffer* buffer) {
    if (buffer == nullptr) {
        return;
    }
    Allocator allocator = buffer->allocator;
    byte_buffer_destroy(buffer->observers);
    byte_buffer_destroy(buffer->open_pre_sel);
    change_set_destroy(buffer->open_changes);
    change_set_destroy(buffer->batch_changes);
    byte_buffer_destroy(buffer->file_path);
    byte_buffer_destroy(buffer->recovery_path);
    undo_tree_destroy(buffer->undo);
    piece_tree_destroy(&buffer->pieces);
    add_store_destroy(&buffer->add);
    orig_store_destroy(&buffer->orig);
    allocator_free(allocator, buffer, static_cast(u64, sizeof(Buffer)));
}

/**
 * register an observer for buffer edit, undo navigation, and save notifications.
 *
 * rejects invalid observers and duplicate vtable plus context pairs.
 *
 * @param buffer target buffer handle
 * @param observer observer binding containing callbacks and user context
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null buffer or invalid
 * observer, STATUS_ERR_CONFLICT for a duplicate registration, or allocation failure status
 */
[[nodiscard]] ExecStatus buffer_attach_observer(Buffer* buffer, BufferObserver observer) {
    if (buffer == nullptr || !buffer_observer_is_valid(observer)) {
        return STATUS_ERR_INVALID;
    }
    u64 count = byte_buffer_length(buffer->observers) / static_cast(u64, sizeof(BufferObserver));
    const BufferObserver* items =
        reinterpret_cast(const BufferObserver*, byte_buffer_data(buffer->observers));
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].vtable == observer.vtable && items[index].context == observer.context) {
            return STATUS_ERR_CONFLICT;
        }
    }
    return byte_buffer_append(
        buffer->observers,
        slice_from_parts(reinterpret_cast(const u8*, &observer), static_cast(u64, sizeof(observer)))
    );
}

/**
 * unregister a previously attached observer from a buffer.
 *
 * safely ignores a null buffer or unregistered observer.
 *
 * @param buffer target buffer handle, or null for a no-op
 * @param observer observer binding matching a prior registration
 */
void buffer_detach_observer(Buffer* buffer, BufferObserver observer) {
    if (buffer == nullptr || buffer->observers == nullptr) {
        return;
    }
    u64 entry_size = static_cast(u64, sizeof(BufferObserver));
    u64 count = byte_buffer_length(buffer->observers) / entry_size;
    BufferObserver* items =
        reinterpret_cast(BufferObserver*, byte_buffer_mutable_data(buffer->observers));
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].vtable == observer.vtable && items[index].context == observer.context) {
            u64 remaining = count - index - 1U;
            if (remaining > 0) {
                core_memmove(&items[index], &items[index + 1U], remaining * entry_size);
            }
            ExecStatus status = byte_buffer_resize(buffer->observers, (count - 1U) * entry_size);
            assert(status == STATUS_OK);
            static_cast(void, status);
            return;
        }
    }
}

/**
 * report whether a buffer saves with CRLF line endings.
 *
 * @param buffer non-null buffer handle
 * @return true when CRLF expansion is enabled
 */
[[nodiscard]] bool buffer_is_crlf(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->crlf;
}

/**
 * report whether a buffer saves with a UTF-8 byte order mark.
 *
 * @param buffer non-null buffer handle
 * @return true when a UTF-8 BOM is enabled
 */
[[nodiscard]] bool buffer_has_bom(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->bom;
}

/**
 * report whether encoding settings have changed since the last save.
 *
 * @param buffer non-null buffer handle
 * @return true when format state differs from disk
 */
[[nodiscard]] bool buffer_format_dirty(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->format_dirty;
}

/**
 * explicitly update the format-dirty flag on a buffer.
 *
 * @param buffer non-null buffer handle
 * @param dirty true to mark encoding state dirty, false to clear it
 */
void buffer_mark_format(Buffer* buffer, bool dirty) {
    assert(buffer != nullptr);
    buffer->format_dirty = dirty;
}

/**
 * report whether the original backing storage is currently memory-mapped.
 *
 * @param buffer non-null buffer handle
 * @return true when original file bytes remain mapped from disk
 */
[[nodiscard]] bool buffer_is_mapped(const Buffer* buffer) {
    assert(buffer != nullptr);
    return mapped_buffer_is_mapped(buffer->orig.backing);
}

/**
 * return the current file path associated with a buffer.
 *
 * @param buffer non-null buffer handle
 * @return byte slice viewing the stored path, or empty for unnamed scratch buffers
 */
[[nodiscard]] ByteSlice buffer_file_path(const Buffer* buffer) {
    assert(buffer != nullptr);
    return byte_buffer_slice(buffer->file_path);
}

/**
 * replace the file path stored in a buffer.
 *
 * @param buffer non-null buffer handle
 * @param path replacement path slice, empty to clear
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null non-empty slice,
 * STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus buffer_set_path(Buffer* buffer, ByteSlice path) {
    assert(buffer != nullptr);
    if (path.len > 0 && path.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus status = byte_buffer_reserve(buffer->file_path, path.len);
    if (status != STATUS_OK) {
        return status;
    }
    byte_buffer_clear(buffer->file_path);
    return byte_buffer_append(buffer->file_path, path);
}

/** reserve path storage before a filesystem operation that cannot be rolled back. */
[[nodiscard]] ExecStatus buffer_reserve_path(Buffer* buffer, u64 length) {
    assert(buffer != nullptr);
    return byte_buffer_reserve(buffer->file_path, length);
}

/**
 * report whether a buffer carries a recorded on-disk stat snapshot.
 *
 * @param buffer non-null buffer handle
 * @return true when disk stat metadata is populated
 */
[[nodiscard]] bool buffer_has_stat(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->has_disk_stat;
}

/**
 * return the recorded on-disk stat snapshot for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return copy of the cached file stat metadata
 */
[[nodiscard]] FileStat buffer_disk_stat(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->disk_stat;
}

/**
 * refresh the accepted disk snapshot after an editor-controlled path rename.
 *
 * @param buffer buffer whose file was renamed without changing its contents
 * @param scratch scratch arena for path stat operations
 * @param path new path of the same regular file
 * @return execution status; STATUS_OK on success or a filesystem error
 */
[[nodiscard]] ExecStatus buffer_refresh_disk_stat(Buffer* buffer, Arena* scratch, ByteSlice path) {
    assert(buffer != nullptr);
    FileStat latest = { 0 };
    ExecStatus status = fs_stat_path(scratch, path, &latest);
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (!latest.is_reg) {
        return STATUS_ERR_INVALID;
    }
    if (stat_matches_rename(&latest, &buffer->disk_stat)) {
        buffer->disk_stat.ctime_sec = latest.ctime_sec;
        buffer->disk_stat.ctime_nsec = latest.ctime_nsec;
    }
    return STATUS_OK;
}

/**
 * check that a path still names the file snapshot accepted by the buffer.
 *
 * @param buffer non-null buffer handle
 * @param scratch scratch arena for path stat operations
 * @param path current path of the saved file
 * @return success when unchanged, or a conflict when metadata differs
 */
[[nodiscard]] ExecStatus buffer_check_disk(Buffer* buffer, Arena* scratch, ByteSlice path) {
    assert(buffer != nullptr && scratch != nullptr);
    if (!buffer->has_disk_stat) {
        return STATUS_OK;
    }
    FileStat latest = { 0 };
    ExecStatus status = fs_stat_path(scratch, path, &latest);
    bool missing = status == STATUS_ERR_NOT_FOUND;
    bool changed = false;
    if (status == STATUS_OK) {
        changed = !buffer_stat_matches_disk(&latest, &buffer->disk_stat);
    }
    if (missing || changed) {
        return STATUS_ERR_CONFLICT;
    }
    return status;
}

/**
 * report whether the last replacement could not confirm directory durability.
 *
 * @param buffer non-null buffer handle
 * @return true when the file was replaced but directory sync failed
 */
[[nodiscard]] bool buffer_durability_unknown(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->durability_unknown;
}

/**
 * return the path of a recovery copy retained after a failed in-place save.
 *
 * @param buffer non-null buffer handle
 * @return recovery path, or an empty slice when no recovery copy is retained
 */
[[nodiscard]] ByteSlice buffer_recovery_path(const Buffer* buffer) {
    assert(buffer != nullptr);
    return byte_buffer_slice(buffer->recovery_path);
}

/**
 * return a read-only pointer to the buffer undo tree.
 *
 * @param buffer non-null buffer handle
 * @return const pointer to the undo tree
 */
[[nodiscard]] const UndoTree* buffer_undo_tree(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->undo;
}

/**
 * return the undo node identifier matching the last saved state.
 *
 * @param buffer non-null buffer handle
 * @return saved undo node identifier
 */
[[nodiscard]] UndoId buffer_saved_undo(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->saved_undo_id;
}

/**
 * record the current undo node as the saved baseline without writing to disk.
 *
 * @param buffer non-null buffer handle
 */
void buffer_mark_saved(Buffer* buffer) {
    assert(buffer != nullptr);
    buffer->saved_undo_id = undo_tree_current(buffer->undo);
}

/**
 * select which direct child branch redo follows from the current undo node.
 *
 * @param buffer non-null buffer handle
 * @param child_ordinal zero-based child ordinal in creation order
 * @return execution status; STATUS_OK on success or STATUS_ERR_NOT_FOUND when out of range
 */
[[nodiscard]] ExecStatus buffer_select_branch(Buffer* buffer, u32 child_ordinal) {
    assert(buffer != nullptr);
    return undo_tree_select_branch(buffer->undo, child_ordinal);
}

/**
 * return the configured undo history group limit for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return maximum retained undo groups, or UNDO_LIMIT_UNLIMITED
 */
[[nodiscard]] u32 buffer_undo_limit(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->undo_limit;
}

/**
 * return the generation identifier of the currently open edit transaction.
 *
 * @param buffer non-null buffer handle
 * @return active generation identifier, or zero when no edit group is open
 */
[[nodiscard]] u32 buffer_open_gen(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->open_gen;
}

/**
 * return the monotonic content mutation revision counter for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return revision counter incremented whenever buffer content changes
 */
[[nodiscard]] u64 buffer_edit_rev(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->edit_rev;
}

/**
 * return a read-only pointer to the open transaction change set.
 *
 * @param buffer non-null buffer handle
 * @return const pointer to the open change set
 */
[[nodiscard]] const ChangeSet* buffer_open_changes(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->open_changes;
}

/**
 * report whether a buffer has unsaved content, an open edit, or format changes.
 *
 * @param buffer non-null buffer handle
 * @return true when dirty
 */
[[nodiscard]] bool buffer_is_dirty(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->open_gen != 0 || buffer->format_dirty
           || !undo_id_eq(undo_tree_current(buffer->undo), buffer->saved_undo_id);
}

/**
 * return the total byte length of the active document text.
 *
 * @param buffer non-null buffer handle
 * @return document byte length
 */
[[nodiscard]] u64 buffer_total_bytes(const Buffer* buffer) {
    assert(buffer != nullptr);
    return piece_tree_total_bytes(&buffer->pieces, buffer->active_root);
}

/**
 * return the total line count of the active document text.
 *
 * @param buffer non-null buffer handle
 * @return line count, always at least one
 */
[[nodiscard]] u64 buffer_line_count(const Buffer* buffer) {
    assert(buffer != nullptr);
    return piece_tree_line_count(&buffer->pieces, buffer->active_root);
}

/**
 * resolve the starting byte offset of a zero-based line.
 *
 * @param buffer non-null buffer handle
 * @param line_index zero-based line index
 * @param out_byte_offset non-null output receiving the byte offset
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when line_index is out of
 * bounds
 */
[[nodiscard]] ExecStatus buffer_line_start(
    const Buffer* buffer,
    u64 line_index,
    u64* out_byte_offset
) {
    assert(buffer != nullptr);
    return piece_tree_line_start(&buffer->pieces, buffer->active_root, line_index, out_byte_offset);
}

/**
 * resolve the byte range of a zero-based line excluding any trailing LF.
 *
 * @param buffer non-null buffer handle
 * @param line_index zero-based line index
 * @param out_start non-null output receiving the inclusive start byte offset
 * @param out_end_excl_lf non-null output receiving the exclusive end byte offset before LF
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when line_index is out of
 * bounds
 */
[[nodiscard]] ExecStatus buffer_line_range(
    const Buffer* buffer,
    u64 line_index,
    u64* out_start,
    u64* out_end_excl_lf
) {
    assert(buffer != nullptr);
    return piece_tree_line_range(
        &buffer->pieces, buffer->active_root, line_index, out_start, out_end_excl_lf
    );
}

/**
 * map a byte offset to its containing zero-based line and line start offset.
 *
 * @param buffer non-null buffer handle
 * @param byte_offset byte offset within the document
 * @param out_line_index non-null output receiving the zero-based line index
 * @param out_line_start non-null output receiving the line starting byte offset
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when byte_offset is past EOF
 */
[[nodiscard]] ExecStatus buffer_line_at(
    const Buffer* buffer,
    u64 byte_offset,
    u64* out_line_index,
    u64* out_line_start
) {
    assert(buffer != nullptr);
    return piece_tree_line_of(
        &buffer->pieces, buffer->active_root, byte_offset, out_line_index, out_line_start
    );
}

/**
 * copy a contiguous byte range from the active document into a caller buffer.
 *
 * @param buffer non-null buffer handle
 * @param offset starting byte offset to copy from
 * @param length number of bytes to copy
 * @param dest destination buffer pointer, nullable only when length is zero
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when out of range
 */
[[nodiscard]] ExecStatus buffer_read(const Buffer* buffer, u64 offset, u64 length, u8* dest) {
    assert(buffer != nullptr);
    return piece_tree_read(&buffer->pieces, buffer->active_root, offset, length, dest);
}

/**
 * resolve the starting byte offset of a typed line index.
 *
 * @param buffer non-null buffer handle
 * @param line zero-based typed line index
 * @return status and starting byte offset
 */
[[nodiscard]] ByteOffsetResult buffer_line_offset(const Buffer* buffer, LineIndex line) {
    assert(buffer != nullptr);
    u64 offset = 0;
    ExecStatus status = buffer_line_start(buffer, line.raw, &offset);
    return (ByteOffsetResult){ .status = status, .offset = byte_offset(offset) };
}

/**
 * resolve the half-open byte range of a typed line index excluding any trailing LF.
 *
 * @param buffer non-null buffer handle
 * @param line zero-based typed line index
 * @return status, inclusive start offset, and exclusive end offset
 */
[[nodiscard]] LineRangeResult buffer_line_span(const Buffer* buffer, LineIndex line) {
    assert(buffer != nullptr);
    u64 start = 0;
    u64 end = 0;
    ExecStatus status = buffer_line_range(buffer, line.raw, &start, &end);
    return (LineRangeResult){
        .status = status,
        .start = byte_offset(start),
        .end = byte_offset(end),
    };
}

/**
 * map a typed byte offset to its containing line index and line start offset.
 *
 * @param buffer non-null buffer handle
 * @param offset typed byte offset within the document
 * @return status, line index, and line starting byte offset
 */
[[nodiscard]] LineLookupResult buffer_lookup_line(const Buffer* buffer, ByteOffset offset) {
    assert(buffer != nullptr);
    u64 line = 0;
    u64 line_start = 0;
    ExecStatus status = buffer_line_at(buffer, offset.raw, &line, &line_start);
    return (LineLookupResult){
        .status = status,
        .line = line_index(line),
        .line_start = byte_offset(line_start),
    };
}

/**
 * open a multi-edit transaction on a buffer and snapshot the pre-edit selection.
 *
 * @param buffer non-null buffer handle with no currently open transaction
 * @param pre_selection encoded selection bytes captured before editing
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus buffer_begin_edit(Buffer* buffer, ByteSlice pre_selection) {
    assert(buffer != nullptr);
    assert(buffer->open_gen == 0);
    assert(pre_selection.ptr != nullptr || pre_selection.len == 0);
    byte_buffer_clear(buffer->open_pre_sel);
    ExecStatus status = byte_buffer_append(buffer->open_pre_sel, pre_selection);
    if (status != STATUS_OK) {
        return status;
    }
    change_set_clear(buffer->open_changes);
    buffer->open_gen = buffer->next_gen;
    buffer->next_gen += 1U;
    return STATUS_OK;
}

/**
 * replace a byte range within the currently open edit transaction.
 *
 * on failure the text and the open changes are as they were before the call.
 *
 * @param buffer non-null buffer handle with an active open transaction
 * @param spec replacement offset, delete length, and inserted text
 * @return execution status and snapped actual offset and delete length
 */
[[nodiscard]] BufferReplaceResult buffer_edit_replace(Buffer* buffer, BufferReplaceSpec spec) {
    assert(buffer != nullptr);
    assert(buffer->open_gen != 0);
    PieceReplaceSpec replace_spec = {
        .generation = buffer->open_gen,
        .offset = spec.offset,
        .delete_length = spec.delete_length,
        .text = spec.text,
    };
    u64 records = change_set_count(buffer->open_changes);
    ExecStatus status = change_set_reserve(buffer->open_changes, records + 1U);
    if (status != STATUS_OK) {
        return (BufferReplaceResult){ .status = status };
    }
    PieceSpan snapped = { 0 };
    status = piece_tree_replace(&buffer->pieces, &buffer->active_root, replace_spec, &snapped);
    if (status != STATUS_OK) {
        return (BufferReplaceResult){ .status = status };
    }
    status =
        change_set_record_open(buffer->open_changes, snapped.offset, snapped.length, spec.text.len);
    if (status != STATUS_OK) {
        return (BufferReplaceResult){ .status = status };
    }
    buffer->edit_rev += 1U;
    return (BufferReplaceResult){
        .status = STATUS_OK,
        .actual_offset = snapped.offset,
        .actual_delete = snapped.length,
    };
}

/**
 * commit the open edit transaction into the undo tree and notify observers.
 *
 * releases temporary piece nodes without adding an undo node when net changes are empty.
 *
 * @param buffer non-null buffer handle with an active open transaction
 * @param post_selection encoded selection bytes captured after editing
 * @param out_undo_id optional output receiving the committed or current undo node identifier
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_commit_edit(
    Buffer* buffer,
    ByteSlice post_selection,
    UndoId* out_undo_id
) {
    assert(buffer != nullptr);
    assert(buffer->open_gen != 0);
    if (change_set_count(buffer->open_changes) == 0) {
        piece_tree_release_open(&buffer->pieces, buffer->active_root, buffer->open_gen);
        UndoId current = undo_tree_current(buffer->undo);
        buffer->active_root = undo_node_tree_root(undo_tree_get_const(buffer->undo, current));
        buffer->open_gen = 0;
        byte_buffer_clear(buffer->open_pre_sel);
        if (out_undo_id != nullptr) {
            *out_undo_id = current;
        }
        return STATUS_OK;
    }
    UndoId committed_id = UNDO_NULL;
    UndoCommitSpec spec = {
        .frozen_root = buffer->active_root,
        .gen_id = buffer->open_gen,
        .timestamp_ns = fs_monotonic_ns(),
        .changes = buffer->open_changes,
        .pre_selection = byte_buffer_slice(buffer->open_pre_sel),
        .post_selection = post_selection,
    };
    ExecStatus status = undo_tree_commit(buffer->undo, spec, &committed_id);
    if (status != STATUS_OK) {
        return status;
    }
    buffer->open_gen = 0;
    buffer->edit_rev += 1U;
    byte_buffer_clear(buffer->open_pre_sel);
    if (buffer->undo_limit < UNDO_LIMIT_UNLIMITED) {
        undo_tree_prune(buffer->undo, buffer->undo_limit);
        status = maybe_auto_compact(buffer);
        if (status != STATUS_OK) {
            change_set_clear(buffer->open_changes);
            return status;
        }
    }
    notify_changes(buffer, buffer->open_changes);
    change_set_clear(buffer->open_changes);
    if (out_undo_id != nullptr) {
        *out_undo_id = committed_id;
    }
    return STATUS_OK;
}

/**
 * drop the open transaction and return to the text of the current undo node.
 *
 * @param buffer non-null buffer handle with an open transaction
 */
static void discard_open(Buffer* buffer) {
    assert(buffer != nullptr);
    assert(buffer->open_gen != 0);

    piece_tree_release_open(&buffer->pieces, buffer->active_root, buffer->open_gen);
    UndoId current = undo_tree_current(buffer->undo);
    buffer->active_root = undo_node_tree_root(undo_tree_get_const(buffer->undo, current));
    buffer->open_gen = 0;
    buffer->edit_rev += 1U;
    change_set_clear(buffer->open_changes);
    byte_buffer_clear(buffer->open_pre_sel);
}

/**
 * apply a single begin, replace, and commit edit transaction.
 *
 * leaves the text as it was and no transaction open on failure.
 *
 * @param buffer non-null buffer handle with no currently open transaction
 * @param spec replacement range, inserted text, and pre/post selection snapshots
 * @param out_undo_id optional output receiving the resulting undo node identifier
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_apply_edit(
    Buffer* buffer,
    BufferApplySpec spec,
    UndoId* out_undo_id
) {
    ExecStatus status = buffer_begin_edit(buffer, spec.pre_selection);
    if (status != STATUS_OK) {
        return status;
    }
    BufferReplaceSpec replace_spec = {
        .offset = spec.offset,
        .delete_length = spec.delete_length,
        .text = spec.text,
    };
    BufferReplaceResult replaced = buffer_edit_replace(buffer, replace_spec);
    status = replaced.status;
    if (status == STATUS_OK) {
        status = buffer_commit_edit(buffer, spec.post_selection, out_undo_id);
    }
    if (status != STATUS_OK && buffer->open_gen != 0) {
        discard_open(buffer);
    }
    return status;
}

/**
 * begin an explicit edit transaction handle on a buffer.
 *
 * clears out_edit on failure.
 *
 * @param buffer target buffer handle with no open transaction
 * @param pre_selection encoded selection bytes captured before editing
 * @param out_edit non-null output receiving the active transaction handle
 * @return execution status; STATUS_OK on success or error status
 */
[[nodiscard]] ExecStatus buffer_edit_begin(
    Buffer* buffer,
    ByteSlice pre_selection,
    BufferEdit* out_edit
) {
    assert(out_edit != nullptr);
    *out_edit = (BufferEdit){ 0 };
    if (buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus status = buffer_begin_edit(buffer, pre_selection);
    if (status != STATUS_OK) {
        return status;
    }
    *out_edit = (BufferEdit){
        .buffer = buffer,
        .generation = buffer->open_gen,
        .active = true,
    };
    return STATUS_OK;
}

/**
 * apply a replacement inside an active explicit edit transaction handle.
 *
 * @param edit active transaction handle returned by buffer_edit_begin
 * @param spec replacement offset, delete length, and inserted text
 * @return execution status and snapped actual offset and delete length
 */
[[nodiscard]] BufferReplaceResult buffer_edit_replace_in(BufferEdit* edit, BufferReplaceSpec spec) {
    if (edit == nullptr || !edit->active) {
        return (BufferReplaceResult){ .status = STATUS_ERR_INVALID };
    }
    if (edit->buffer == nullptr) {
        return (BufferReplaceResult){ .status = STATUS_ERR_INVALID };
    }
    assert(edit->buffer->open_gen == edit->generation);
    return buffer_edit_replace(edit->buffer, spec);
}

/**
 * commit an explicit edit transaction handle into the undo tree and clear the handle.
 *
 * leaves the handle active on error so callers may abort it during cleanup.
 *
 * @param edit active transaction handle returned by buffer_edit_begin
 * @param post_selection encoded selection bytes captured after editing
 * @param out_undo_id optional output receiving the committed or current undo identifier
 * @return execution status; STATUS_OK on success or error status
 */
[[nodiscard]] ExecStatus buffer_edit_commit(
    BufferEdit* edit,
    ByteSlice post_selection,
    UndoId* out_undo_id
) {
    if (edit == nullptr || !edit->active) {
        return STATUS_ERR_INVALID;
    }
    if (edit->buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    Buffer* buffer = edit->buffer;
    assert(buffer->open_gen == edit->generation);
    ExecStatus status = buffer_commit_edit(buffer, post_selection, out_undo_id);
    if (status == STATUS_OK) {
        *edit = (BufferEdit){ 0 };
    }
    return status;
}

/**
 * discard an active explicit edit transaction without committing or updating saved state.
 *
 * safely ignores a null or already inactive transaction handle.
 *
 * @param edit transaction handle to abort, or null for a no-op
 */
void buffer_edit_abort(BufferEdit* edit) {
    if (edit == nullptr || !edit->active) {
        return;
    }
    if (edit->buffer == nullptr) {
        return;
    }
    Buffer* buffer = edit->buffer;
    assert(buffer->open_gen == edit->generation);
    discard_open(buffer);
    *edit = (BufferEdit){ 0 };
}

/**
 * compact unreachable piece nodes referenced by no live undo snapshot.
 *
 * @param buffer non-null buffer handle
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_compact_pieces(Buffer* buffer) {
    assert(buffer != nullptr);
    ByteBuffer* roots_buf = nullptr;
    TRY(byte_buffer_create(buffer->allocator, 0, &roots_buf));
    ExecStatus status = undo_tree_collect_roots(buffer->undo, buffer->active_root, roots_buf);
    if (status != STATUS_OK) {
        byte_buffer_destroy(roots_buf);
        return status;
    }
    u64 root_count = byte_buffer_length(roots_buf) / static_cast(u64, sizeof(NodeId));
    NodeId* roots = reinterpret_cast(NodeId*, byte_buffer_mutable_data(roots_buf));
    status = piece_tree_compact(&buffer->pieces, roots, root_count);
    if (status == STATUS_OK) {
        undo_tree_remap_roots(buffer->undo, roots, &buffer->active_root);
    }
    byte_buffer_destroy(roots_buf);
    return status;
}

/**
 * configure the maximum retained undo history groups and prune immediately if lowered.
 *
 * @param buffer non-null buffer handle
 * @param limit maximum undo groups to retain, or UNDO_LIMIT_UNLIMITED
 * @return execution status; STATUS_OK on success or compaction error status
 */
[[nodiscard]] ExecStatus buffer_cap_undo(Buffer* buffer, u32 limit) {
    assert(buffer != nullptr);
    buffer->undo_limit = limit;
    if (limit < UNDO_LIMIT_UNLIMITED) {
        undo_tree_prune(buffer->undo, limit);
        return maybe_auto_compact(buffer);
    }
    return STATUS_OK;
}

/**
 * step backward one undo node and notify attached observers.
 *
 * commits any open edit transaction first.
 *
 * @param buffer non-null buffer handle
 * @param out_steps non-null output receiving emitted UndoStep entries
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when at root, or error
 * status
 */
[[nodiscard]] ExecStatus buffer_undo(Buffer* buffer, ByteBuffer* out_steps) {
    assert(buffer != nullptr);
    assert(out_steps != nullptr);
    if (buffer->open_gen != 0) {
        ExecStatus status = buffer_commit_edit(buffer, slice_empty(), nullptr);
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (!undo_tree_can_undo(buffer->undo)) {
        byte_buffer_clear(out_steps);
        return STATUS_ERR_NOT_FOUND;
    }
    UndoId target =
        undo_node_parent(undo_tree_get_const(buffer->undo, undo_tree_current(buffer->undo)));
    return buffer_checkout_undo(buffer, target, out_steps);
}

/**
 * step forward along the active redo branch and notify attached observers.
 *
 * commits any open edit transaction first.
 *
 * @param buffer non-null buffer handle
 * @param out_steps non-null output receiving emitted UndoStep entries
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when no redo child exists,
 * or error status
 */
[[nodiscard]] ExecStatus buffer_redo(Buffer* buffer, ByteBuffer* out_steps) {
    assert(buffer != nullptr);
    assert(out_steps != nullptr);
    if (buffer->open_gen != 0) {
        ExecStatus status = buffer_commit_edit(buffer, slice_empty(), nullptr);
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (!undo_tree_can_redo(buffer->undo)) {
        byte_buffer_clear(out_steps);
        return STATUS_ERR_NOT_FOUND;
    }
    UndoId target =
        undo_node_active_child(undo_tree_get_const(buffer->undo, undo_tree_current(buffer->undo)));
    return buffer_checkout_undo(buffer, target, out_steps);
}

/**
 * navigate directly to a live undo node and notify attached observers.
 *
 * commits any open edit transaction first.
 *
 * @param buffer non-null buffer handle
 * @param target live destination undo node identifier
 * @param out_steps non-null output receiving emitted UndoStep entries
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_checkout_undo(
    Buffer* buffer,
    UndoId target,
    ByteBuffer* out_steps
) {
    assert(buffer != nullptr);
    assert(out_steps != nullptr);
    if (buffer->open_gen != 0) {
        ExecStatus status = buffer_commit_edit(buffer, slice_empty(), nullptr);
        if (status != STATUS_OK) {
            return status;
        }
    }
    ExecStatus status = undo_tree_navigate(buffer->undo, target, out_steps);
    if (status != STATUS_OK) {
        return status;
    }
    buffer->active_root =
        undo_node_tree_root(undo_tree_get_const(buffer->undo, undo_tree_current(buffer->undo)));
    buffer->edit_rev += 1U;
    u64 step_count = byte_buffer_length(out_steps) / static_cast(u64, sizeof(UndoStep));
    const UndoStep* step_items = reinterpret_cast(const UndoStep*, byte_buffer_data(out_steps));
    notify_undo_steps(buffer, step_items, step_count);
    return STATUS_OK;
}

/**
 * assert structural, balance, line count, and backing slice invariants on the active piece tree.
 *
 * @param buffer non-null buffer handle to verify
 */
void buffer_verify_invariants(const Buffer* buffer) {
    assert(buffer != nullptr);
    piece_tree_verify_invariants(&buffer->pieces, buffer->active_root);
}

/**
 * return live node count and backing slab capacity for the buffer piece tree.
 *
 * @param buffer non-null buffer handle to inspect
 * @return value copy of the piece tree slab counters
 */
[[nodiscard]] BufferTreeStats buffer_tree_stats(const Buffer* buffer) {
    assert(buffer != nullptr);
    return (BufferTreeStats){
        .live_nodes = slab_live_count(buffer->pieces.nodes),
        .node_capacity = slab_capacity(buffer->pieces.nodes),
    };
}

/**
 * snap a buffer byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param buffer non-null buffer handle
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
[[nodiscard]] u64 buffer_snap_codepoint_floor(const Buffer* buffer, u64 offset) {
    assert(buffer != nullptr);
    return piece_tree_snap_floor(&buffer->pieces, buffer->active_root, offset);
}

/**
 * snap a buffer byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param buffer non-null buffer handle
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
[[nodiscard]] u64 buffer_snap_codepoint_ceil(const Buffer* buffer, u64 offset) {
    assert(buffer != nullptr);
    return piece_tree_snap_ceil(&buffer->pieces, buffer->active_root, offset);
}

/**
 * return the allocator owning a buffer handle and its managed state.
 *
 * @param buffer non-null buffer handle
 * @return owning allocator copy
 */
[[nodiscard]] Allocator buffer_allocator(const Buffer* buffer) {
    assert(buffer != nullptr);
    return buffer->allocator;
}
