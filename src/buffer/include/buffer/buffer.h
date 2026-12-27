/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct Buffer Buffer;
typedef struct PieceTree PieceTree;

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

constexpr u32 UNDO_LIMIT_UNLIMITED = UINT32_MAX;
constexpr u64 DEFAULT_MMAP_THRESHOLD = 1024ULL * 1024ULL;

/*
 * File encoding state. The buffer text is always LF-separated and BOM-free, so change sets,
 * selections and LSP offsets never see a CR that the file only uses as half of a line ending.
 * buffer_open_file detects a UTF-8 BOM and the line ending: CRLF when the file has more CRLF
 * than bare LF line ends (a tie follows the first line), LF otherwise. A CRLF file is stored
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
 * open a file into a newly allocated buffer, creating an empty named buffer when missing.
 *
 * leaves out_buffer set to null on error.
 *
 * @param allocator valid allocator owning the buffer handle and its managed state
 * @param scratch non-null scratch arena for filesystem path resolution
 * @param path non-empty file path byte slice
 * @param mmap_threshold byte size threshold at or above which file data is memory-mapped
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
[[nodiscard]] bool buffer_is_format_dirty(const Buffer* buffer);

/**
 * explicitly update the format-dirty flag on a buffer.
 *
 * @param buffer non-null buffer handle
 * @param dirty true to mark encoding state dirty, false to clear it
 */
void buffer_set_format_dirty(Buffer* buffer, bool dirty);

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
[[nodiscard]] ExecStatus buffer_set_file_path(Buffer* buffer, ByteSlice path);

/**
 * report whether a buffer carries a recorded on-disk stat snapshot.
 *
 * @param buffer non-null buffer handle
 * @return true when disk stat metadata is populated
 */
[[nodiscard]] bool buffer_has_disk_stat(const Buffer* buffer);

/**
 * return the recorded on-disk stat snapshot for a buffer.
 *
 * @param buffer non-null buffer handle
 * @return copy of the cached file stat metadata
 */
[[nodiscard]] FileStat buffer_disk_stat(const Buffer* buffer);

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
[[nodiscard]] UndoId buffer_saved_undo_id(const Buffer* buffer);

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
[[nodiscard]] ExecStatus buffer_select_undo_branch(Buffer* buffer, u32 child_ordinal);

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
[[nodiscard]] ExecStatus buffer_byte_to_line(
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
[[nodiscard]] ByteOffsetResult buffer_line_start_at(const Buffer* buffer, LineIndex line);

/**
 * resolve the half-open byte range of a typed line index excluding any trailing LF.
 *
 * @param buffer non-null buffer handle
 * @param line zero-based typed line index
 * @return status, inclusive start offset, and exclusive end offset
 */
[[nodiscard]] LineRangeResult buffer_line_range_at(const Buffer* buffer, LineIndex line);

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
 * @param offset starting byte offset for the replacement
 * @param deleted_length number of bytes to remove
 * @param inserted_text replacement text slice
 * @param out_actual_pos optional output receiving the snapped edit offset
 * @param out_actual_del_len optional output receiving the snapped deletion length
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_edit_replace(
    Buffer* buffer,
    u64 offset,
    u64 deleted_length,
    ByteSlice inserted_text,
    u64* out_actual_pos,
    u64* out_actual_del_len
);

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
 * @param offset starting byte offset for the replacement
 * @param deleted_length number of bytes to remove
 * @param inserted_text replacement text slice
 * @param pre_selection encoded selection bytes before the edit
 * @param post_selection encoded selection bytes after the edit
 * @param out_undo_id optional output receiving the resulting undo node identifier
 * @return execution status; STATUS_OK on success or error status on failure
 */
[[nodiscard]] ExecStatus buffer_apply_edit(
    Buffer* buffer,
    u64 offset,
    u64 deleted_length,
    ByteSlice inserted_text,
    ByteSlice pre_selection,
    ByteSlice post_selection,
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
[[nodiscard]] ExecStatus buffer_set_undo_limit(Buffer* buffer, u32 limit);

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
[[nodiscard]] ExecStatus buffer_undo(Buffer* buffer, HeapBuf* out_steps);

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
[[nodiscard]] ExecStatus buffer_redo(Buffer* buffer, HeapBuf* out_steps);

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
[[nodiscard]] ExecStatus buffer_checkout_undo(Buffer* buffer, UndoId target, HeapBuf* out_steps);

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

/*
 * transitional legacy accessors to be deleted once regex, grammar, term, and lsp
 * migrate to TextSource in Waves 4 through 6.
 */

/**
 * return a read-only pointer to the underlying piece tree.
 *
 * @param buffer non-null buffer handle
 * @return const pointer to the internal piece tree
 */
[[nodiscard]] const PieceTree* buffer_pieces(const Buffer* buffer);

/**
 * return the active piece tree root identifier.
 *
 * @param buffer non-null buffer handle
 * @return active root node identifier
 */
[[nodiscard]] NodeId buffer_active_root(const Buffer* buffer);
