/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct Buffer Buffer;

typedef struct {
    Buffer* buffer;
    u32 generation;
    bool active;
} BufferEdit;

typedef struct {
    u64 offset;
    u64 delete_length;
    ByteSlice text;
} BufferReplaceSpec;

typedef struct {
    ExecStatus status;
    u64 actual_offset;
    u64 actual_delete;
} BufferReplaceResult;

typedef struct {
    BufferReplaceSpec* edits;
    u64 count;
    ChangeSet* changes;
} BufferBatch;

typedef struct {
    ExecStatus status;
    u64 applied;
} BufferBatchResult;

typedef struct {
    u64 offset;
    u64 delete_length;
    ByteSlice text;
    ByteSlice pre_selection;
    ByteSlice post_selection;
} BufferApplySpec;

constexpr u32 UNDO_LIMIT_UNLIMITED = UINT32_MAX;
constexpr u64 DEFAULT_MMAP_THRESHOLD = 1024ULL * 1024ULL;

/**
 * file encoding state. the buffer text is always LF-separated and BOM-free, so change sets,
 * selections and LSP offsets never see a CR that the file only uses as half of a line ending.
 * buffer_open_file detects a UTF-8 BOM and the line ending: CRLF when the file has more CRLF
 * than bare LF line ends (a tie follows the first line), LF otherwise. a CRLF file is stored
 * with CRLF folded to LF; an LF file is stored as it is, stray CRs included. buffer_save writes
 * the BOM first and expands every LF to CRLF when crlf is set, so files that use one ending
 * round-trip byte for byte; a CRLF file with some bare LF lines is saved with all CRLF.
 */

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
[[nodiscard]] ExecStatus buffer_create_empty(Allocator allocator, Buffer** out_buffer);

/**
 * return the allocator owning a buffer handle and its managed state.
 *
 * @param buffer non-null buffer handle
 * @return owning allocator copy
 */
[[nodiscard]] Allocator buffer_allocator(const Buffer* buffer);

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
);

/**
 * release a buffer handle and all resources it owns.
 *
 * safely ignores a null pointer.
 *
 * @param buffer handle to destroy, or null for a no-op
 */
void buffer_destroy(Buffer* buffer);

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
[[nodiscard]] ExecStatus buffer_attach_observer(Buffer* buffer, BufferObserver observer);

/**
 * unregister a previously attached observer from a buffer.
 *
 * safely ignores a null buffer or unregistered observer.
 *
 * @param buffer target buffer handle, or null for a no-op
 * @param observer observer binding matching a prior registration
 */
void buffer_detach_observer(Buffer* buffer, BufferObserver observer);

/**
 * set whether saves expand LF line endings to CRLF.
 *
 * marks the buffer format-dirty when the setting changes.
 *
 * @param buffer non-null buffer handle
 * @param crlf true to emit CRLF on save, false for LF
 */
void buffer_set_crlf(Buffer* buffer, bool crlf);

/**
 * set whether saves prepend a UTF-8 byte order mark.
 *
 * marks the buffer format-dirty when the setting changes.
 *
 * @param buffer non-null buffer handle
 * @param bom true to emit a UTF-8 BOM on save
 */
void buffer_set_bom(Buffer* buffer, bool bom);

/**
 * report whether a buffer saves with CRLF line endings.
 *
 * @param buffer non-null buffer handle
 * @return true when CRLF expansion is enabled
 */
[[nodiscard]] bool buffer_is_crlf(const Buffer* buffer);

/**
 * report whether a buffer saves with a UTF-8 byte order mark.
 *
 * @param buffer non-null buffer handle
 * @return true when a UTF-8 BOM is enabled
 */
[[nodiscard]] bool buffer_has_bom(const Buffer* buffer);

/**
 * report whether encoding settings have changed since the last save.
 *
 * @param buffer non-null buffer handle
 * @return true when format state differs from disk
 */
[[nodiscard]] bool buffer_format_dirty(const Buffer* buffer);

/**
 * explicitly update the format-dirty flag on a buffer.
 *
 * @param buffer non-null buffer handle
 * @param dirty true to mark encoding state dirty, false to clear it
 */
void buffer_mark_format(Buffer* buffer, bool dirty);

/**
 * report whether the original backing storage is currently memory-mapped.
 *
 * @param buffer non-null buffer handle
 * @return true when original file bytes remain mapped from disk
 */
[[nodiscard]] bool buffer_is_mapped(const Buffer* buffer);

/**
 * return the current file path associated with a buffer.
 *
 * @param buffer non-null buffer handle
 * @return byte slice viewing the stored path, or empty for unnamed scratch buffers
 */
[[nodiscard]] ByteSlice buffer_file_path(const Buffer* buffer);

/**
 * replace the file path stored in a buffer.
 *
 * @param buffer non-null buffer handle
 * @param path replacement path slice, empty to clear
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null non-empty slice,
 * STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus buffer_set_path(Buffer* buffer, ByteSlice path);

/** reserve enough space for a later path update without changing the path. */
[[nodiscard]] ExecStatus buffer_reserve_path(Buffer* buffer, u64 length);

/**
 * report whether a buffer carries a recorded on-disk stat snapshot.
 *
 * @param buffer non-null buffer handle
 * @return true when disk stat metadata is populated
 */
[[nodiscard]] bool buffer_has_stat(const Buffer* buffer);

/**
 * return the recorded on-disk stat snapshot for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return copy of the cached file stat metadata
 */
[[nodiscard]] FileStat buffer_disk_stat(const Buffer* buffer);

/**
 * refresh the accepted disk snapshot after an editor-controlled path rename.
 *
 * @param buffer buffer whose file was renamed without changing its contents
 * @param scratch scratch arena for path stat operations
 * @param path new path of the same regular file
 * @return execution status; STATUS_OK on success or a filesystem error
 */
[[nodiscard]] ExecStatus buffer_refresh_disk_stat(Buffer* buffer, Arena* scratch, ByteSlice path);
/**
 * confirm that the saved file snapshot still matches its current path.
 *
 * @param buffer non-null buffer handle
 * @param scratch scratch arena for path stat operations
 * @param path current path of the saved file
 * @return STATUS_OK when unchanged, STATUS_ERR_CONFLICT when disk state differs
 */
[[nodiscard]] ExecStatus buffer_check_disk(Buffer* buffer, Arena* scratch, ByteSlice path);

/**
 * report whether the last replacement could not confirm directory durability.
 *
 * @param buffer non-null buffer handle
 * @return true when the file was replaced but directory sync failed
 */
[[nodiscard]] bool buffer_durability_unknown(const Buffer* buffer);

/**
 * return the path of a recovery copy retained after a failed in-place save.
 *
 * @param buffer non-null buffer handle
 * @return recovery path, or an empty slice when no recovery copy is retained
 */
[[nodiscard]] ByteSlice buffer_recovery_path(const Buffer* buffer);

/**
 * return a read-only pointer to the buffer undo tree.
 *
 * @param buffer non-null buffer handle
 * @return const pointer to the undo tree
 */
[[nodiscard]] const UndoTree* buffer_undo_tree(const Buffer* buffer);

/**
 * return the undo node identifier matching the last saved state.
 *
 * @param buffer non-null buffer handle
 * @return saved undo node identifier
 */
[[nodiscard]] UndoId buffer_saved_undo(const Buffer* buffer);

/**
 * record the current undo node as the saved baseline without writing to disk.
 *
 * @param buffer non-null buffer handle
 */
void buffer_mark_saved(Buffer* buffer);

/**
 * select which direct child branch redo follows from the current undo node.
 *
 * @param buffer non-null buffer handle
 * @param child_ordinal zero-based child ordinal in creation order
 * @return execution status; STATUS_OK on success or STATUS_ERR_NOT_FOUND when out of range
 */
[[nodiscard]] ExecStatus buffer_select_branch(Buffer* buffer, u32 child_ordinal);

/**
 * return the configured undo history group limit for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return maximum retained undo groups, or UNDO_LIMIT_UNLIMITED
 */
[[nodiscard]] u32 buffer_undo_limit(const Buffer* buffer);

/**
 * return the generation identifier of the currently open edit transaction.
 *
 * @param buffer non-null buffer handle
 * @return active generation identifier, or zero when no edit group is open
 */
[[nodiscard]] u32 buffer_open_gen(const Buffer* buffer);

/**
 * return the monotonic content mutation revision counter for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return revision counter incremented whenever buffer content changes
 */
[[nodiscard]] u64 buffer_edit_rev(const Buffer* buffer);

/**
 * return a read-only pointer to the open transaction change set.
 *
 * @param buffer non-null buffer handle
 * @return const pointer to the open change set
 */
[[nodiscard]] const ChangeSet* buffer_open_changes(const Buffer* buffer);

/**
 * report whether a buffer has unsaved content, an open edit, or format changes.
 *
 * @param buffer non-null buffer handle
 * @return true when dirty
 */
[[nodiscard]] bool buffer_is_dirty(const Buffer* buffer);

/**
 * return the total byte length of the active document text.
 *
 * @param buffer non-null buffer handle
 * @return document byte length
 */
[[nodiscard]] u64 buffer_total_bytes(const Buffer* buffer);

/**
 * return the total line count of the active document text.
 *
 * @param buffer non-null buffer handle
 * @return line count, always at least one
 */
[[nodiscard]] u64 buffer_line_count(const Buffer* buffer);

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
);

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
);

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
);

/**
 * copy a contiguous byte range from the active document into a caller buffer.
 *
 * @param buffer non-null buffer handle
 * @param offset starting byte offset to copy from
 * @param length number of bytes to copy
 * @param dest destination buffer pointer, nullable only when length is zero
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when out of range
 */
[[nodiscard]] ExecStatus buffer_read(const Buffer* buffer, u64 offset, u64 length, u8* dest);

/**
 * resolve the starting byte offset of a typed line index.
 *
 * @param buffer non-null buffer handle
 * @param line zero-based typed line index
 * @return status and starting byte offset
 */
[[nodiscard]] ByteOffsetResult buffer_line_offset(const Buffer* buffer, LineIndex line);

/**
 * resolve the half-open byte range of a typed line index excluding any trailing LF.
 *
 * @param buffer non-null buffer handle
 * @param line zero-based typed line index
 * @return status, inclusive start offset, and exclusive end offset
 */
[[nodiscard]] LineRangeResult buffer_line_span(const Buffer* buffer, LineIndex line);

/**
 * map a typed byte offset to its containing line index and line start offset.
 *
 * @param buffer non-null buffer handle
 * @param offset typed byte offset within the document
 * @return status, line index, and line starting byte offset
 */
[[nodiscard]] LineLookupResult buffer_lookup_line(const Buffer* buffer, ByteOffset offset);

/**
 * open a multi-edit transaction on a buffer and snapshot the pre-edit selection.
 *
 * @param buffer non-null buffer handle with no currently open transaction
 * @param pre_selection encoded selection bytes captured before editing
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus buffer_begin_edit(Buffer* buffer, ByteSlice pre_selection);

/**
 * replace a byte range within the currently open edit transaction.
 *
 * @param buffer non-null buffer handle with an active open transaction
 * @param spec replacement offset, delete length, and inserted text
 * @return execution status and snapped actual offset and delete length
 */
[[nodiscard]] BufferReplaceResult buffer_edit_replace(Buffer* buffer, BufferReplaceSpec spec);

/**
 * apply an ordered list of disjoint replacements inside the open edit transaction.
 *
 * every offset is given in the coordinates before the batch, and no edit may start before the
 * previous one ends. the text, change records, and revision count end up as if each edit had been
 * passed to buffer_edit_replace in order with its offset shifted by the earlier edits. each
 * applied edit is rewritten in place with its actual offset and delete length at the moment it
 * applied.
 *
 * on failure the first applied edits, possibly none, are in the text and in both change sets. the
 * edit that failed may also be half applied, its range deleted and its text not inserted, in which
 * case the text no longer matches the change sets. the caller must abort the group to recover,
 * which needs a transaction opened with buffer_edit_begin and ended with buffer_edit_abort.
 *
 * @param buffer non-null buffer handle with an active open transaction
 * @param batch edits to apply, and an optional change set replaced by this batch's records in
 * pre-batch coordinates
 * @return execution status and the number of edits applied
 */
[[nodiscard]] BufferBatchResult buffer_edit_batch(Buffer* buffer, BufferBatch batch);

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
);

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
);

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
);

/**
 * apply a replacement inside an active explicit edit transaction handle.
 *
 * @param edit active transaction handle returned by buffer_edit_begin
 * @param spec replacement offset, delete length, and inserted text
 * @return execution status and snapped actual offset and delete length
 */
[[nodiscard]] BufferReplaceResult buffer_edit_replace_in(BufferEdit* edit, BufferReplaceSpec spec);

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
);

/**
 * discard an active explicit edit transaction without committing or updating saved state.
 *
 * safely ignores a null or already inactive transaction handle.
 *
 * @param edit transaction handle to abort, or null for a no-op
 */
void buffer_edit_abort(BufferEdit* edit);

/**
 * compact unreachable piece nodes referenced by no live undo snapshot.
 *
 * @param buffer non-null buffer handle
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_compact_pieces(Buffer* buffer);

/**
 * configure the maximum retained undo history groups and prune immediately if lowered.
 *
 * @param buffer non-null buffer handle
 * @param limit maximum undo groups to retain, or UNDO_LIMIT_UNLIMITED
 * @return execution status; STATUS_OK on success or compaction error status
 */
[[nodiscard]] ExecStatus buffer_cap_undo(Buffer* buffer, u32 limit);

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
[[nodiscard]] ExecStatus buffer_undo(Buffer* buffer, ByteBuffer* out_steps);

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
[[nodiscard]] ExecStatus buffer_redo(Buffer* buffer, ByteBuffer* out_steps);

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
[[nodiscard]] ExecStatus buffer_checkout_undo(Buffer* buffer, UndoId target, ByteBuffer* out_steps);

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
);

/**
 * construct a text source reflecting the current active root of a buffer.
 *
 * queries observe the buffer active root dynamically without storing a snapshot pointer.
 * the buffer must outlive the returned source.
 *
 * @param buffer non-null pointer to the backing buffer
 * @return text source bound to the buffer
 */
[[nodiscard]] TextSource buffer_text_source(const Buffer* buffer);
