/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-30
 */
#include "buffer/buffer.h"

#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "buffer_test_internal.h"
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

static constexpr u64 WRITE_BLOCK = 8192;
static constexpr u64 BOM_LEN = 3;
static const u8 BOM_BYTES[BOM_LEN] = { 0xEF, 0xBB, 0xBF };

struct Buffer {
    Allocator allocator;
    OrigStore orig;
    AddStore add;
    PieceTree pieces;
    UndoTree* undo;
    NodeId active_root;
    ByteBuffer* file_path;
    FileStat disk_stat;
    bool has_disk_stat;
    u32 next_gen;
    u32 open_gen;
    u64 edit_rev;
    ChangeSet* open_changes;
    ByteBuffer* open_pre_sel;
    ByteBuffer* observers;
    u32 undo_limit;
    UndoId saved_undo_id;
    bool bom;
    bool crlf;
    bool format_dirty;
};

typedef struct {
    i32 descriptor;
    u8 block[WRITE_BLOCK];
    u64 length;
    u64 written;
} Writer;

/**
 * flush buffered output bytes to the writer file descriptor.
 *
 * @param writer active buffered writer
 * @return execution status from fs_write_all
 */
static ExecStatus writer_flush(Writer* writer) {
    ExecStatus status =
        fs_write_all(writer->descriptor, slice_from_parts(writer->block, writer->length));
    writer->written += writer->length;
    writer->length = 0;
    return status;
}

/**
 * append a single byte to the writer buffer, flushing when nearing capacity.
 *
 * @param writer active buffered writer
 * @param byte output byte to append
 * @return execution status from any triggered flush
 */
static ExecStatus writer_put(Writer* writer, u8 byte) {
    writer->block[writer->length] = byte;
    writer->length += 1U;
    if (writer->length + 2U > WRITE_BLOCK) {
        return writer_flush(writer);
    }
    return STATUS_OK;
}

/**
 * stream buffer contents to a file descriptor with optional BOM and CRLF expansion.
 *
 * @param buffer source document buffer
 * @param descriptor open writable file descriptor
 * @param out_written non-null output receiving total written byte count
 * @return execution status from writing
 */
static ExecStatus write_tree_to_fd(const Buffer* buffer, i32 descriptor, u64* out_written) {
    Writer writer = { .descriptor = descriptor };
    ExecStatus status = STATUS_OK;
    for (u64 index = 0; buffer->bom && index < BOM_LEN && status == STATUS_OK; index += 1U) {
        status = writer_put(&writer, BOM_BYTES[index]);
    }
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, &buffer->pieces, buffer->active_root, 0);
    ByteSlice chunk = slice_empty();
    while (status == STATUS_OK && piece_cursor_next_chunk(&cursor, &chunk)) {
        if (!buffer->crlf) {
            status = writer_flush(&writer);
            if (status == STATUS_OK) {
                status = fs_write_all(descriptor, chunk);
                writer.written += chunk.len;
            }
            continue;
        }
        for (u64 index = 0; index < chunk.len && status == STATUS_OK; index += 1U) {
            if (chunk.ptr[index] == '\n') {
                status = writer_put(&writer, '\r');
            }
            if (status == STATUS_OK) {
                status = writer_put(&writer, chunk.ptr[index]);
            }
        }
    }
    if (status == STATUS_OK) {
        status = writer_flush(&writer);
    }
    *out_written = writer.written;
    return status;
}

/**
 * detect whether a byte slice starts with a UTF-8 byte order mark.
 *
 * @param text raw loaded file bytes
 * @return true when a UTF-8 BOM prefix is present
 */
static bool has_bom(ByteSlice text) {
    return text.len >= BOM_LEN && text.ptr[0] == BOM_BYTES[0] && text.ptr[1] == BOM_BYTES[1]
           && text.ptr[2] == BOM_BYTES[2];
}

/**
 * infer whether a raw file slice predominantly uses CRLF line endings.
 *
 * ties break in favor of the first line ending observed.
 *
 * @param text raw loaded file bytes
 * @return true when CRLF should be selected
 */
static bool prefers_crlf(ByteSlice text) {
    u64 crlf_count = 0;
    u64 bare_count = 0;
    i32 first_kind = -1;
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] != '\n') {
            continue;
        }
        bool is_crlf = index > 0 && text.ptr[index - 1U] == '\r';
        if (is_crlf) {
            crlf_count += 1U;
            if (first_kind < 0) {
                first_kind = 1;
            }
        } else {
            bare_count += 1U;
            if (first_kind < 0) {
                first_kind = 0;
            }
        }
    }
    return crlf_count > bare_count || (crlf_count == bare_count && first_kind == 1);
}

/**
 * detect BOM and line ending style and normalize loaded original bytes to LF without BOM.
 *
 * @param buffer buffer whose original store has just been loaded
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus normalize_loaded(Buffer* buffer) {
    ByteSlice raw = mapped_buffer_slice(buffer->orig.backing);
    buffer->bom = has_bom(raw);
    buffer->crlf = prefers_crlf(raw);
    if (!buffer->bom && !buffer->crlf) {
        return STATUS_OK;
    }
    u64 skip = 0U;
    if (buffer->bom) {
        skip = BOM_LEN;
    }
    ByteBuffer* clean = nullptr;
    ExecStatus status = byte_buffer_create(buffer->allocator, raw.len - skip, &clean);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_resize(clean, raw.len - skip);
    if (status != STATUS_OK) {
        byte_buffer_destroy(clean);
        return status;
    }
    u8* out_bytes = byte_buffer_mutable_data(clean);
    u64 written = 0;
    for (u64 index = skip; index < raw.len; index += 1U) {
        bool fold = buffer->crlf && raw.ptr[index] == '\r' && index + 1U < raw.len
                    && raw.ptr[index + 1U] == '\n';
        if (!fold) {
            out_bytes[written] = raw.ptr[index];
            written += 1U;
        }
    }
    status = orig_store_from_slice(&buffer->orig, slice_from_parts(out_bytes, written));
    byte_buffer_destroy(clean);
    return status;
}

/**
 * compare two file stat snapshots for identity and modification equality.
 *
 * @param left first stat snapshot
 * @param right second stat snapshot
 * @return true when device, inode, size, and modification timestamps match
 */
static bool stat_matches_disk(const FileStat* left, const FileStat* right) {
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
 * notify attached observers after a successful save to disk.
 *
 * @param buffer saved document buffer
 */
static void notify_saved(const Buffer* buffer) {
    if (buffer->observers == nullptr) {
        return;
    }
    u64 observer_count =
        byte_buffer_length(buffer->observers) / static_cast(u64, sizeof(BufferObserver));
    const BufferObserver* items =
        reinterpret_cast(const BufferObserver*, byte_buffer_data(buffer->observers));
    for (u64 index = 0; index < observer_count; index += 1U) {
        BufferObserver observer = items[index];
        if (observer.vtable != nullptr && observer.vtable->on_saved != nullptr) {
            observer.vtable->on_saved(observer.context);
        }
    }
}

/**
 * allocate the base Buffer shell and its dynamic internal byte buffers.
 *
 * @param allocator valid allocator owning the handle and sub-allocations
 * @param out_buffer non-null output receiving the initialized shell
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus buffer_alloc_shell(Allocator allocator, Buffer** out_buffer) {
    void* raw_buffer = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(Buffer)), static_cast(u64, alignof(Buffer)), &raw_buffer
    );
    if (status != STATUS_OK) {
        return status;
    }
    Buffer* buffer = static_cast(Buffer*, raw_buffer);
    buffer->allocator = allocator;
    orig_store_init_empty(&buffer->orig, allocator);
    add_store_init(&buffer->add, allocator);

    status = byte_buffer_create(allocator, 0, &buffer->file_path);
    if (status != STATUS_OK) {
        goto fail;
    }
    status = byte_buffer_create(allocator, 0, &buffer->open_pre_sel);
    if (status != STATUS_OK) {
        goto fail;
    }
    status = byte_buffer_create(allocator, 0, &buffer->observers);
    if (status != STATUS_OK) {
        goto fail;
    }
    *out_buffer = buffer;
    return STATUS_OK;

fail:
    buffer_destroy(buffer);
    return status;
}

/**
 * allocate an empty document buffer backed by the given allocator.
 *
 * leaves out_buffer set to null on error.
 *
 * @param allocator valid allocator owning the buffer handle and its managed state
 * @param out_buffer non-null output receiving the created buffer handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on capacity overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus buffer_create_empty(Allocator allocator, Buffer** out_buffer) {
    if (out_buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_buffer = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    Buffer* buffer = nullptr;
    ExecStatus status = buffer_alloc_shell(allocator, &buffer);
    if (status != STATUS_OK) {
        return status;
    }
    status = change_set_create(allocator, &buffer->open_changes);
    if (status != STATUS_OK) {
        goto fail;
    }
    status = piece_tree_init(&buffer->pieces, allocator, &buffer->orig, &buffer->add, 16);
    if (status != STATUS_OK) {
        goto fail;
    }
    status = undo_tree_create(allocator, NODE_NULL, &buffer->undo);
    if (status != STATUS_OK) {
        goto fail;
    }
    buffer->active_root = NODE_NULL;
    buffer->next_gen = 1;
    buffer->open_gen = 0;
    buffer->undo_limit = UNDO_LIMIT_UNLIMITED;
    buffer->saved_undo_id = undo_tree_current(buffer->undo);
    *out_buffer = buffer;
    return STATUS_OK;

fail:
    buffer_destroy(buffer);
    return status;
}

/**
 * allocate an empty named buffer when opening a file path that does not yet exist.
 *
 * @param allocator valid allocator owning the new buffer
 * @param path non-empty file path slice to store on the buffer
 * @param out_buffer non-null output receiving the created buffer handle
 * @return execution status; STATUS_OK on success or allocation failure
 */
static ExecStatus create_missing_named_buffer(
    Allocator allocator,
    ByteSlice path,
    Buffer** out_buffer
) {
    Buffer* created = nullptr;
    ExecStatus status = buffer_create_empty(allocator, &created);
    if (status != STATUS_OK) {
        return status;
    }
    status = buffer_set_path(created, path);
    if (status != STATUS_OK) {
        buffer_destroy(created);
        return status;
    }
    *out_buffer = created;
    return STATUS_OK;
}

/**
 * open and load file contents from path into buffer->orig and normalize line endings.
 *
 * @param buffer non-null buffer shell owning buffer->orig
 * @param scratch non-null scratch arena for path null-termination
 * @param path non-empty file path byte slice
 * @param file_size expected file byte length from stat
 * @param mmap_threshold retained for compatibility; editable data is always copied
 * @return execution status; STATUS_OK on success or IO/memory failure
 */
static ExecStatus load_orig_file(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice path,
    u64 file_size,
    u64 mmap_threshold
) {
    i32 descriptor = -1;
    ExecStatus status = fs_open_read(scratch, path, &descriptor);
    if (status != STATUS_OK) {
        return status;
    }
    static_cast(void, mmap_threshold);
    status = orig_store_load_fd(&buffer->orig, descriptor, file_size, UINT64_MAX);
    fs_close(descriptor);
    if (status != STATUS_OK) {
        return status;
    }
    return normalize_loaded(buffer);
}

/**
 * initialize change set, piece tree, undo tree, and stored path for a freshly loaded buffer.
 *
 * @param buffer non-null buffer shell with orig data already loaded
 * @param path non-empty file path byte slice
 * @param out_root non-null output receiving the initial piece tree root
 * @return execution status; STATUS_OK on success or allocation failure
 */
static ExecStatus init_loaded_trees(Buffer* buffer, ByteSlice path, NodeId* out_root) {
    ExecStatus status = change_set_create(buffer->allocator, &buffer->open_changes);
    if (status == STATUS_OK) {
        status =
            piece_tree_init(&buffer->pieces, buffer->allocator, &buffer->orig, &buffer->add, 16);
    }
    NodeId initial_root = NODE_NULL;
    if (status == STATUS_OK) {
        status = piece_tree_build_orig(&buffer->pieces, &initial_root);
    }
    if (status == STATUS_OK) {
        status = undo_tree_create(buffer->allocator, initial_root, &buffer->undo);
    }
    if (status == STATUS_OK) {
        status = buffer_set_path(buffer, path);
    }
    if (status == STATUS_OK) {
        *out_root = initial_root;
    }
    return status;
}

/**
 * open a file into a newly allocated buffer, creating an empty named buffer when missing.
 *
 * leaves out_buffer set to null on error.
 *
 * @param allocator valid allocator owning the buffer handle and its managed state
 * @param scratch non-null scratch arena for filesystem path resolution
 * @param path non-empty file path byte slice
 * @param mmap_threshold retained for compatibility; editable data is always copied
 * @param out_buffer non-null output receiving the created buffer handle
 * @return execution status; STATUS_OK on success or error status describing failure
 */
[[nodiscard]] ExecStatus buffer_open_file(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    u64 mmap_threshold,
    Buffer** out_buffer
) {
    if (out_buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_buffer = nullptr;
    if (!allocator_is_valid(allocator) || scratch == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (path.len == 0 || path.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    FileStat disk_stat = { 0 };
    ExecStatus status = fs_stat_path(scratch, path, &disk_stat);
    if (status == STATUS_ERR_NOT_FOUND) {
        return create_missing_named_buffer(allocator, path, out_buffer);
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (!disk_stat.is_reg) {
        return STATUS_ERR_INVALID;
    }
    Buffer* buffer = nullptr;
    status = buffer_alloc_shell(allocator, &buffer);
    if (status != STATUS_OK) {
        return status;
    }
    NodeId initial_root = NODE_NULL;
    status = load_orig_file(buffer, scratch, path, disk_stat.size, mmap_threshold);
    if (status == STATUS_OK) {
        status = init_loaded_trees(buffer, path, &initial_root);
    }
    if (status != STATUS_OK) {
        buffer_destroy(buffer);
        return status;
    }
    buffer->active_root = initial_root;
    buffer->disk_stat = disk_stat;
    buffer->has_disk_stat = true;
    buffer->next_gen = 1;
    buffer->open_gen = 0;
    buffer->undo_limit = UNDO_LIMIT_UNLIMITED;
    buffer->saved_undo_id = undo_tree_current(buffer->undo);
    *out_buffer = buffer;
    return STATUS_OK;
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
    byte_buffer_destroy(buffer->file_path);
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
 * set whether saves expand LF line endings to CRLF.
 *
 * marks the buffer format-dirty when the setting changes.
 *
 * @param buffer non-null buffer handle
 * @param crlf true to emit CRLF on save, false for LF
 */
void buffer_set_crlf(Buffer* buffer, bool crlf) {
    assert(buffer != nullptr);
    if (buffer->crlf != crlf) {
        buffer->crlf = crlf;
        buffer->format_dirty = true;
    }
}

/**
 * set whether saves prepend a UTF-8 byte order mark.
 *
 * marks the buffer format-dirty when the setting changes.
 *
 * @param buffer non-null buffer handle
 * @param bom true to emit a UTF-8 BOM on save
 */
void buffer_set_bom(Buffer* buffer, bool bom) {
    assert(buffer != nullptr);
    if (buffer->bom != bom) {
        buffer->bom = bom;
        buffer->format_dirty = true;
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
    PieceSpan snapped = { 0 };
    ExecStatus status =
        piece_tree_replace(&buffer->pieces, &buffer->active_root, replace_spec, &snapped);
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
 * apply a single begin, replace, and commit edit transaction.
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
    if (replaced.status != STATUS_OK) {
        return replaced.status;
    }
    return buffer_commit_edit(buffer, spec.post_selection, out_undo_id);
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
    piece_tree_release_open(&buffer->pieces, buffer->active_root, buffer->open_gen);
    UndoId current = undo_tree_current(buffer->undo);
    buffer->active_root = undo_node_tree_root(undo_tree_get_const(buffer->undo, current));
    buffer->open_gen = 0;
    buffer->edit_rev += 1U;
    change_set_clear(buffer->open_changes);
    byte_buffer_clear(buffer->open_pre_sel);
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

typedef struct {
    ByteSlice resolved_path;
    FileStat stat;
    bool exists;
} SaveTarget;

/**
 * detect whether saving to target would clobber an external modification or existing file.
 *
 * @param buffer non-null buffer handle
 * @param override_path optional destination path overriding the buffer path
 * @param current_path existing path recorded on buffer
 * @param target non-null resolved target metadata
 * @return execution status; STATUS_OK when safe to save, or STATUS_ERR_CONFLICT when blocked
 */
static ExecStatus check_save_conflict(
    const Buffer* buffer,
    ByteSlice override_path,
    ByteSlice current_path,
    const SaveTarget* target
) {
    bool saving_own_path = override_path.len == 0 || slice_eq(override_path, current_path);
    if (!saving_own_path) {
        if (target->exists) {
            return STATUS_ERR_CONFLICT;
        }
        return STATUS_OK;
    }
    if (buffer->has_disk_stat) {
        if (!target->exists || !stat_matches_disk(&target->stat, &buffer->disk_stat)) {
            return STATUS_ERR_CONFLICT;
        }
        return STATUS_OK;
    }
    if (target->exists) {
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_OK;
}

/**
 * attempt to write buffer contents to a sibling temp file and atomically replace target.
 *
 * sets out_did_atomic false when unprivileged ownership transfer or temp creation falls back to
 * in-place writing.
 *
 * @param buffer non-null buffer handle
 * @param scratch non-null scratch arena for path operations
 * @param target non-null resolved destination target
 * @param out_did_atomic non-null output reporting whether atomic rename succeeded
 * @return execution status; STATUS_OK on success or fallback, or error status on hard failure
 */
static ExecStatus save_atomic(
    Buffer* buffer,
    Arena* scratch,
    const SaveTarget* target,
    bool* out_did_atomic
) {
    *out_did_atomic = false;
    ByteBuffer* temp_path = nullptr;
    TRY(byte_buffer_create(buffer->allocator, 0, &temp_path));
    i32 temp_fd = -1;
    bool perm_denied = false;
    ExecStatus status =
        fs_temp_sibling(scratch, target->resolved_path, temp_path, &temp_fd, &perm_denied);
    if (status != STATUS_OK) {
        byte_buffer_destroy(temp_path);
        if (perm_denied && target->exists) {
            return STATUS_OK;
        }
        return status;
    }
    ByteSlice temp_slice = byte_buffer_slice(temp_path);
    u64 written = 0;
    status = write_tree_to_fd(buffer, temp_fd, &written);
    bool owner_ok = true;
    if (status == STATUS_OK && target->exists) {
        status = fs_copy_metadata(temp_fd, &target->stat, &owner_ok);
    }
    if (status == STATUS_OK && owner_ok) {
        status = fs_sync_fd(temp_fd);
    }
    fs_close(temp_fd);
    if (status != STATUS_OK || !owner_ok) {
        static_cast(void, fs_unlink(scratch, temp_slice));
    } else {
        status = fs_rename_replace(scratch, temp_slice, target->resolved_path);
        if (status != STATUS_OK) {
            static_cast(void, fs_unlink(scratch, temp_slice));
        } else {
            static_cast(void, fs_sync_parent(scratch, target->resolved_path));
            *out_did_atomic = true;
        }
    }
    byte_buffer_destroy(temp_path);
    return status;
}

/**
 * promote mapped original data to heap and write buffer contents in place to target.
 *
 * @param buffer non-null buffer handle
 * @param scratch non-null scratch arena for path operations
 * @param target non-null resolved destination target
 * @return execution status; STATUS_OK on success or error status on failure
 */
static ExecStatus save_inplace(Buffer* buffer, Arena* scratch, const SaveTarget* target) {
    ExecStatus status = orig_store_promote(&buffer->orig);
    if (status != STATUS_OK) {
        return status;
    }
    u32 create_mode = 0644U;
    if (target->exists) {
        create_mode = target->stat.mode;
    }
    i32 out_fd = -1;
    status = fs_open_inplace(scratch, target->resolved_path, create_mode, &out_fd);
    if (status != STATUS_OK) {
        return status;
    }
    u64 written = 0;
    status = write_tree_to_fd(buffer, out_fd, &written);
    bool can_truncate = !target->exists || target->stat.is_reg;
    if (status == STATUS_OK && can_truncate) {
        status = fs_truncate(out_fd, written);
    }
    if (status == STATUS_OK && target->exists) {
        status = fs_set_mode(out_fd, target->stat.mode);
    }
    if (status == STATUS_OK) {
        status = fs_sync_fd(out_fd);
    }
    fs_close(out_fd);
    return status;
}

/**
 * persist buffer path, updated disk stat, saved undo marker, and notify observers after save.
 *
 * @param buffer non-null buffer handle
 * @param scratch non-null scratch arena for stat lookup
 * @param override_path optional replacement path saved to buffer->file_path
 * @param resolved_path resolved filesystem path to stat
 * @return execution status; STATUS_OK on success or error status on failure
 */
static ExecStatus commit_save_metadata(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice override_path,
    ByteSlice resolved_path
) {
    if (override_path.len > 0) {
        byte_buffer_clear(buffer->file_path);
        ExecStatus status = byte_buffer_append(buffer->file_path, override_path);
        if (status != STATUS_OK) {
            return status;
        }
    }
    ExecStatus status = fs_stat_path(scratch, resolved_path, &buffer->disk_stat);
    if (status != STATUS_OK) {
        return status;
    }
    buffer->has_disk_stat = true;
    buffer->saved_undo_id = undo_tree_current(buffer->undo);
    buffer->format_dirty = false;
    notify_saved(buffer);
    return STATUS_OK;
}

/**
 * persist buffer contents to disk using atomic rename when safe or in-place write otherwise.
 *
 * commits any open edit transaction before writing and notifies observers after success.
 *
 * @param buffer non-null buffer handle
 * @param scratch non-null scratch arena for filesystem path operations
 * @param override_path optional destination path replacing the buffer path when non-empty
 * @param force true to overwrite despite disk conflict or existing target file
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT on external change, or error
 * status
 */
[[nodiscard]] ExecStatus buffer_save(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice override_path,
    bool force
) {
    assert(buffer != nullptr);
    assert(scratch != nullptr);
    if (buffer->open_gen != 0) {
        ExecStatus status = buffer_commit_edit(buffer, slice_empty(), nullptr);
        if (status != STATUS_OK) {
            return status;
        }
    }
    ByteSlice current_path = byte_buffer_slice(buffer->file_path);
    ByteSlice raw_path = current_path;
    if (override_path.len > 0) {
        raw_path = override_path;
    }
    if (raw_path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* resolved_path = nullptr;
    TRY(byte_buffer_create(buffer->allocator, 0, &resolved_path));
    ExecStatus status = fs_resolve_path(scratch, raw_path, resolved_path);
    if (status != STATUS_OK) {
        byte_buffer_destroy(resolved_path);
        return status;
    }
    SaveTarget target = {
        .resolved_path = byte_buffer_slice(resolved_path),
    };
    status = fs_stat_path(scratch, target.resolved_path, &target.stat);
    if (status == STATUS_OK) {
        target.exists = true;
        if (!target.stat.is_reg) {
            byte_buffer_destroy(resolved_path);
            return STATUS_ERR_INVALID;
        }
    } else if (status != STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(resolved_path);
        return status;
    }
    status = STATUS_OK;
    if (!force) {
        status = check_save_conflict(buffer, override_path, current_path, &target);
    }
    if (status == STATUS_OK && override_path.len > 0) {
        status = byte_buffer_reserve(buffer->file_path, override_path.len);
    }
    bool did_atomic = false;
    bool use_atomic =
        !target.exists || (target.stat.is_reg && target.stat.nlink == 1 && !target.stat.has_xattr);
    if (status == STATUS_OK && use_atomic) {
        status = save_atomic(buffer, scratch, &target, &did_atomic);
    }
    if (status == STATUS_OK && !did_atomic) {
        status = save_inplace(buffer, scratch, &target);
    }
    if (status == STATUS_OK) {
        status = commit_save_metadata(buffer, scratch, override_path, target.resolved_path);
    }
    byte_buffer_destroy(resolved_path);
    return status;
}

/**
 * return the total byte length of a buffer-backed text source.
 *
 * @param context pointer to the backing Buffer
 * @return total bytes in the buffer active root
 */
static u64 buffer_source_total_bytes(const void* context) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_total_bytes(buffer);
}

/**
 * return the total line count of a buffer-backed text source.
 *
 * @param context pointer to the backing Buffer
 * @return line count in the buffer active root
 */
static u64 buffer_source_line_count(const void* context) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_line_count(buffer);
}

/**
 * resolve the starting byte offset of a zero-based line in a buffer.
 *
 * @param context pointer to the backing Buffer
 * @param line zero-based line index
 * @return status and starting byte offset of the requested line
 */
static ByteOffsetResult buffer_source_line_start(const void* context, LineIndex line) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_line_offset(buffer, line);
}

/**
 * resolve the byte range of a zero-based line in a buffer excluding any trailing LF.
 *
 * @param context pointer to the backing Buffer
 * @param line zero-based line index
 * @return status and half-open byte range for the requested line
 */
static LineRangeResult buffer_source_line_range(const void* context, LineIndex line) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_line_span(buffer, line);
}

/**
 * map a byte offset in a buffer to its zero-based line and line start offset.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to map
 * @return status, containing line index, and starting byte offset of that line
 */
static LineLookupResult buffer_source_line_of(const void* context, ByteOffset offset) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_lookup_line(buffer, offset);
}

/**
 * copy a byte range from a buffer-backed text source into a caller buffer.
 *
 * @param context pointer to the backing Buffer
 * @param offset starting byte offset to copy from
 * @param length number of bytes to copy
 * @param dest destination buffer, nullable only when length is zero
 * @return execution status from buffer_read
 */
static ExecStatus buffer_source_read_bytes(
    const void* context,
    ByteOffset offset,
    u64 length,
    u8* dest
) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_read(buffer, offset.raw, length, dest);
}

/**
 * return the contiguous piece slice containing offset in a buffer.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to locate
 * @param out_start optional output receiving the starting byte offset of the piece
 * @return full piece slice containing offset, or empty at or past EOF
 */
static ByteSlice buffer_source_chunk_at(
    const void* context,
    ByteOffset offset,
    ByteOffset* out_start
) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    u64 total = buffer_total_bytes(buffer);
    if (offset.raw >= total || node_id_is_null(buffer->active_root)) {
        if (out_start != nullptr) {
            *out_start = byte_offset(total);
        }
        return slice_empty();
    }
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, &buffer->pieces, buffer->active_root, offset.raw);
    assert(cursor.depth > 0);
    const PieceNode* node = reinterpret_cast(
        const PieceNode*, slab_get_const(buffer->pieces.nodes, cursor.stack[cursor.depth - 1].raw)
    );
    if (out_start != nullptr) {
        *out_start = byte_offset(cursor.piece_start);
    }
    if (node->source_kind == PIECE_SRC_ORIG) {
        return orig_store_slice(&buffer->orig, node->src_offset, node->piece_len);
    }
    assert(node->source_kind == PIECE_SRC_ADD);
    return add_store_slice(&buffer->add, node->src_offset, node->piece_len);
}

/**
 * return the contiguous piece slice strictly before offset ending at offset.
 *
 * @param context pointer to the backing Buffer
 * @param offset exclusive ending byte offset
 * @param out_start optional output receiving the starting byte offset of the returned slice
 * @return contiguous slice ending at clamped offset, or empty when offset is zero
 */
static ByteSlice buffer_source_chunk_before(
    const void* context,
    ByteOffset offset,
    ByteOffset* out_start
) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, &buffer->pieces, buffer->active_root, offset.raw);
    ByteSlice chunk = slice_empty();
    if (!piece_cursor_prev_chunk(&cursor, &chunk)) {
        if (out_start != nullptr) {
            *out_start = byte_offset(0);
        }
        return slice_empty();
    }
    if (out_start != nullptr) {
        *out_start = byte_offset(cursor.pos);
    }
    return chunk;
}

/**
 * snap a buffer byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
static ByteOffset buffer_source_snap_floor(const void* context, ByteOffset offset) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return byte_offset(piece_tree_snap_floor(&buffer->pieces, buffer->active_root, offset.raw));
}

/**
 * snap a buffer byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
static ByteOffset buffer_source_snap_ceil(const void* context, ByteOffset offset) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return byte_offset(piece_tree_snap_ceil(&buffer->pieces, buffer->active_root, offset.raw));
}

static const TextSourceVtable BUFFER_TEXT_VTABLE = {
    .total_bytes = buffer_source_total_bytes,
    .line_count = buffer_source_line_count,
    .line_start = buffer_source_line_start,
    .line_range = buffer_source_line_range,
    .byte_to_line = buffer_source_line_of,
    .read_bytes = buffer_source_read_bytes,
    .chunk_at = buffer_source_chunk_at,
    .chunk_before = buffer_source_chunk_before,
    .snap_floor = buffer_source_snap_floor,
    .snap_ceil = buffer_source_snap_ceil,
};

/**
 * construct a text source reflecting the current active root of a buffer.
 *
 * queries observe the buffer active root dynamically without storing a snapshot pointer.
 * the buffer must outlive the returned source.
 *
 * @param buffer non-null pointer to the backing buffer
 * @return text source bound to the buffer
 */
[[nodiscard]] TextSource buffer_text_source(const Buffer* buffer) {
    assert(buffer != nullptr);
    return (TextSource){
        .vtable = &BUFFER_TEXT_VTABLE,
        .context = buffer,
    };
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
