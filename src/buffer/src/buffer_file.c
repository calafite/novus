/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
/** the buffer definition is needed for allocation and field access. */
/* NOLINTNEXTLINE(misc-include-cleaner) */
#include "buffer_internal.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "piece_tree_internal.h"
#include "store_internal.h"

#include <assert.h>

static constexpr u64 BOM_LEN = 3;
static const u8 BOM_BYTES[BOM_LEN] = { 0xEF, 0xBB, 0xBF };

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
    status = byte_buffer_create(allocator, 0, &buffer->recovery_path);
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
