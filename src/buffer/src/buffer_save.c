/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#include "buffer_internal.h"

#include "buffer/observer.h"
#include "buffer_test_internal.h"
#include "core/arena.h"
#include "core/slice.h"
#include "piece_tree_internal.h"
#include "store_internal.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

static constexpr u64 WRITE_BLOCK = 8192;
static constexpr u64 BOM_LEN = 3;
static const u8 BOM_BYTES[BOM_LEN] = { 0xEF, 0xBB, 0xBF };

typedef struct {
    i32 descriptor;
    u8 block[WRITE_BLOCK];
    u64 length;
    u64 written;
} Writer;

/**
 * notify attached observers after a successful save to disk.
 *
 * @param buffer saved document buffer
 */
void buffer_notify_saved(const Buffer* buffer) {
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

typedef struct {
    ByteSlice resolved_path;
    ByteSlice opened_path;
    FileStat stat;
    bool exists;
    bool is_symlink;
} SaveTarget;

typedef struct {
    bool did_atomic;
    bool durability_unknown;
    FileStat written_stat;
} SaveResult;

typedef struct {
    ByteSlice path;
    i32 descriptor;
    FileStat stat;
} SaveTemp;

typedef struct {
    i32 descriptor;
    ByteBuffer* backup;
    FileStat backup_stat;
} InplaceTarget;

typedef struct {
    Allocator allocator;
    bool force;
    const BufferSaveInjection* injection;
} SavePolicy;

/** verify a missing target still resolves to the name accepted for publication. */
static ExecStatus check_new_target(Arena* scratch, Allocator allocator, const SaveTarget* target) {
    ByteBuffer* resolved = nullptr;
    TRY(byte_buffer_create(allocator, 0, &resolved));
    ExecStatus status = fs_resolve_path(scratch, target->opened_path, resolved);
    if (status == STATUS_OK && !slice_eq(byte_buffer_slice(resolved), target->resolved_path)) {
        status = STATUS_ERR_CONFLICT;
        FsKind kind = FS_KIND_NONE;
        ExecStatus kind_status = fs_path_kind(scratch, target->resolved_path, &kind);
        if (kind_status != STATUS_OK) {
            status = kind_status;
        } else if (kind != FS_KIND_NONE && kind != FS_KIND_FILE) {
            status = STATUS_ERR_INVALID;
        }
    }
    byte_buffer_destroy(resolved);
    return status;
}

/**
 * publish a completed temporary file after checking the accepted target state.
 *
 * @param scratch scratch arena for path operations
 * @param target resolved save target and accepted metadata
 * @param policy save force and test synchronization policy
 * @param temp_path completed temporary file path
 * @return publication status, including conflicts for changed or occupied targets
 */
static ExecStatus publish_save_temp(
    Arena* scratch,
    const SaveTarget* target,
    const SavePolicy* policy,
    ByteSlice temp_path
) {
    if (!target->exists) {
        TRY(check_new_target(scratch, policy->allocator, target));
        bool unsupported = policy->injection != nullptr && policy->injection->unsupported_publish;
        ExecStatus status = STATUS_ERR_UNSUPPORTED;
        if (!unsupported) {
            status = fs_publish_noreplace(scratch, temp_path, target->resolved_path);
        }
        if (status == STATUS_ERR_UNSUPPORTED && policy->force) {
            if (policy->injection != nullptr && policy->injection->fallback_hook != nullptr) {
                policy->injection->fallback_hook(policy->injection->context, target->resolved_path);
            }
            FsKind kind = FS_KIND_NONE;
            ExecStatus latest_status = fs_path_kind(scratch, target->resolved_path, &kind);
            bool invalid = kind != FS_KIND_NONE && kind != FS_KIND_FILE;
            if (latest_status == STATUS_OK && invalid) {
                return STATUS_ERR_INVALID;
            }
            if (latest_status != STATUS_OK) {
                return latest_status;
            }
            return fs_rename_replace(scratch, temp_path, target->resolved_path);
        }
        return status;
    }
    if (policy->injection != nullptr && policy->injection->fallback_hook != nullptr) {
        policy->injection->fallback_hook(policy->injection->context, target->resolved_path);
    }
    FileStat latest = { 0 };
    ExecStatus status = fs_lstat_path(scratch, target->resolved_path, &latest);
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_ERR_CONFLICT;
    }
    if (status != STATUS_OK) {
        return status;
    }
    bool changed = !buffer_stat_matches_disk(&latest, &target->stat);
    if (changed && !policy->force) {
        return STATUS_ERR_CONFLICT;
    }
    if (!latest.is_reg) {
        return STATUS_ERR_INVALID;
    }
    FileStat opened = { 0 };
    status = fs_stat_path(scratch, target->opened_path, &opened);
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_ERR_CONFLICT;
    }
    if (status != STATUS_OK) {
        return status;
    }
    bool wrong_file = opened.dev != target->stat.dev || opened.ino != target->stat.ino;
    if (!opened.is_reg || wrong_file) {
        return STATUS_ERR_CONFLICT;
    }
    return fs_rename_replace(scratch, temp_path, target->resolved_path);
}

/**
 * verify that the temporary name still refers to the descriptor Novus wrote.
 *
 * @param scratch arena used for path metadata checks
 * @param path temporary name to publish
 * @param written metadata captured from its open descriptor
 * @return success when the name still identifies the written regular file
 */
static ExecStatus check_save_temp(Arena* scratch, ByteSlice path, const FileStat* written) {
    bool is_link = false;
    ExecStatus status = fs_is_symlink(scratch, path, &is_link);
    if (status != STATUS_OK) {
        return status;
    }
    if (is_link) {
        return STATUS_ERR_CONFLICT;
    }
    FileStat current = { 0 };
    status = fs_stat_path(scratch, path, &current);
    if (status != STATUS_OK) {
        return status;
    }
    if (!current.is_reg) {
        return STATUS_ERR_CONFLICT;
    }
    if (current.dev != written->dev) {
        return STATUS_ERR_CONFLICT;
    }
    if (current.ino != written->ino) {
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_OK;
}

/**
 * remove a failed temporary only while its name still refers to the created inode.
 *
 * @param scratch arena used for path metadata and unlink operations
 * @param path temporary name to clean up
 * @param created metadata captured from the open temporary descriptor
 */
static void cleanup_save_temp(Arena* scratch, ByteSlice path, const FileStat* created) {
    bool is_link = false;
    ExecStatus link_status = fs_is_symlink(scratch, path, &is_link);
    if (link_status == STATUS_OK && is_link) {
        return;
    }
    if (link_status != STATUS_OK && link_status != STATUS_ERR_NOT_FOUND) {
        return;
    }
    FileStat current = { 0 };
    ExecStatus status = fs_stat_path(scratch, path, &current);
    if (status != STATUS_OK) {
        return;
    }
    if (current.dev != created->dev || current.ino != created->ino) {
        return;
    }
    static_cast(void, fs_unlink(scratch, path));
}

/**
 * record the published descriptor state and parent-directory sync result.
 *
 * @param scratch arena used to sync the destination parent
 * @param target published destination
 * @param policy hooks used by deterministic tests
 * @param temp temporary path, descriptor, and metadata captured before publication
 * @param result save result receiving metadata and durability state
 * @return descriptor stat status; directory sync failure is recorded as a warning
 */
static ExecStatus finish_atomic_save(
    Arena* scratch,
    const SaveTarget* target,
    const SavePolicy* policy,
    const SaveTemp* temp,
    SaveResult* result
) {
    if (policy->injection != nullptr && policy->injection->publish_hook != nullptr) {
        policy->injection->publish_hook(policy->injection->context, target->resolved_path);
    }
    ExecStatus sync_status = STATUS_OK;
    if (policy->injection != nullptr && policy->injection->sync_hook != nullptr) {
        sync_status =
            policy->injection->sync_hook(policy->injection->context, target->resolved_path);
    } else {
        sync_status = fs_sync_parent(scratch, target->resolved_path);
    }
    cleanup_save_temp(scratch, temp->path, &temp->stat);
    FileStat published = { 0 };
    ExecStatus status = fs_stat_fd(temp->descriptor, &published);
    fs_close(temp->descriptor);
    if (status != STATUS_OK) {
        return status;
    }
    result->written_stat = temp->stat;
    result->written_stat.ctime_sec = published.ctime_sec;
    result->written_stat.ctime_nsec = published.ctime_nsec;
    result->did_atomic = true;
    result->durability_unknown = sync_status != STATUS_OK;
    return STATUS_OK;
}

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
        if (!target->exists || !buffer_stat_matches_disk(&target->stat, &buffer->disk_stat)) {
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
    const SavePolicy* policy,
    SaveResult* result
) {
    result->did_atomic = false;
    result->durability_unknown = false;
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
    FileStat prepared_stat = { 0 };
    if (status == STATUS_OK && owner_ok) {
        status = fs_stat_fd(temp_fd, &prepared_stat);
    }
    bool temp_ready = status == STATUS_OK && owner_ok;
    if (!temp_ready) {
        FileStat created = { 0 };
        bool has_created = fs_stat_fd(temp_fd, &created) == STATUS_OK;
        fs_close(temp_fd);
        if (has_created) {
            cleanup_save_temp(scratch, temp_slice, &created);
        }
    } else {
        if (policy->injection != nullptr && policy->injection->temp_hook != nullptr) {
            policy->injection->temp_hook(policy->injection->context, temp_slice);
        }
        status = check_save_temp(scratch, temp_slice, &prepared_stat);
        if (status == STATUS_OK) {
            status = publish_save_temp(scratch, target, policy, temp_slice);
        }
        if (status != STATUS_OK) {
            fs_close(temp_fd);
            cleanup_save_temp(scratch, temp_slice, &prepared_stat);
        } else {
            SaveTemp published = {
                .path = temp_slice,
                .descriptor = temp_fd,
                .stat = prepared_stat,
            };
            status = finish_atomic_save(scratch, target, policy, &published, result);
        }
    }
    byte_buffer_destroy(temp_path);
    return status;
}

/**
 * construct and create the persistent recovery directory.
 *
 * @param scratch arena used for directory creation
 * @param path buffer receiving the recovery filename prefix
 * @return success or an allocation or filesystem error
 */
static ExecStatus recovery_state_path(Arena* scratch, ByteBuffer* path, const SavePolicy* policy) {
    const char* root = getenv("XDG_STATE_HOME");
    byte_buffer_clear(path);
    if (root != nullptr && root[0] == '/') {
        TRY(byte_buffer_append(path, slice_from_cstr(root)));
    } else {
        root = getenv("HOME");
        if (root == nullptr || root[0] != '/') {
            return STATUS_ERR_NOT_FOUND;
        }
        TRY(byte_buffer_append(path, slice_from_cstr(root)));
        TRY(byte_buffer_append(path, SLICE_LIT("/.local/state")));
    }
    TRY(byte_buffer_append(path, SLICE_LIT("/novus")));
    ByteSlice directory = byte_buffer_slice(path);
    for (u64 index = 1; index <= directory.len; index += 1U) {
        if (index != directory.len && directory.ptr[index] != '/') {
            continue;
        }
        ByteSlice part = slice_take(directory, index);
        ExecStatus status = fs_mkdir(scratch, part, 0700);
        if (status == STATUS_OK) {
            if (policy->injection != nullptr && policy->injection->state_sync_hook != nullptr) {
                status = policy->injection->state_sync_hook(policy->injection->context, part);
            }
            if (status == STATUS_OK) {
                status = fs_sync_parent(scratch, part);
            }
            if (status != STATUS_OK) {
                ExecStatus removal = fs_remove_dir(scratch, part);
                if (removal != STATUS_OK) {
                    return removal;
                }
                return status;
            }
        } else if (status != STATUS_ERR_CONFLICT) {
            return status;
        }
    }
    return byte_buffer_append(path, SLICE_LIT("/recovery"));
}

typedef struct {
    Arena* scratch;
    i32 source_fd;
    ByteBuffer* path;
    FileStat* stat;
} RecoveryCopy;

/** copy an open file to a synced temporary file at the requested location. */
static ExecStatus recovery_copy_at(RecoveryCopy* copy, ByteSlice target_path, bool fail_copy) {
    Arena* scratch = copy->scratch;
    ByteBuffer* backup_path = copy->path;
    i32 backup_fd = -1;
    bool denied = false;
    ExecStatus status = fs_temp_sibling(scratch, target_path, backup_path, &backup_fd, &denied);
    if (status != STATUS_OK) {
        return status;
    }
    FileStat created = { 0 };
    status = fs_stat_fd(backup_fd, &created);
    if (status != STATUS_OK) {
        fs_close(backup_fd);
        return status;
    }
    u8 block[8192];
    off_t offset = 0;
    while (status == STATUS_OK) {
        i64 count = static_cast(
            i64, pread(static_cast(int, copy->source_fd), block, sizeof(block), offset)
        );
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            status = STATUS_ERR_IO;
            break;
        }
        if (count == 0) {
            break;
        }
        status = fs_write_all(backup_fd, slice_from_parts(block, static_cast(u64, count)));
        offset += static_cast(off_t, count);
        if (status == STATUS_OK && fail_copy) {
            status = STATUS_ERR_IO;
        }
    }
    if (status == STATUS_OK) {
        status = fs_sync_fd(backup_fd);
    }
    fs_close(backup_fd);
    if (status == STATUS_OK) {
        status = fs_sync_parent(scratch, byte_buffer_slice(backup_path));
    }
    if (status != STATUS_OK) {
        cleanup_save_temp(scratch, byte_buffer_slice(backup_path), &created);
        return status;
    }
    *copy->stat = created;
    return STATUS_OK;
}

/** make a synced recovery copy beside the target or in persistent state. */
static ExecStatus make_recovery_copy(
    Buffer* buffer,
    Arena* scratch,
    const SaveTarget* target,
    const SavePolicy* policy,
    InplaceTarget* prepared
) {
    const BufferSaveInjection* injection = policy->injection;
    ByteBuffer* backup_path = nullptr;
    TRY(byte_buffer_create(buffer->allocator, 0, &backup_path));
    RecoveryCopy copy = { .scratch = scratch,
                          .source_fd = prepared->descriptor,
                          .path = backup_path,
                          .stat = &prepared->backup_stat };
    bool deny_sibling = injection != nullptr && injection->deny_sibling;
    bool fail_copy = injection != nullptr && injection->fail_sibling_copy;
    ExecStatus status = STATUS_ERR_IO;
    if (!deny_sibling) {
        status = recovery_copy_at(&copy, target->resolved_path, fail_copy);
    }
    if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        bool deny_state = injection != nullptr && injection->deny_state;
        if (!deny_state) {
            status = recovery_state_path(scratch, backup_path, policy);
        }
        if (status == STATUS_OK) {
            ByteSlice state_path = slice_empty();
            status = arena_copy_slice(scratch, byte_buffer_slice(backup_path), &state_path);
            if (status == STATUS_OK) {
                status = recovery_copy_at(&copy, state_path, false);
            }
        }
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(backup_path);
        return status;
    }
    prepared->backup = backup_path;
    return STATUS_OK;
}

/**
 * validate the open in-place target before any buffer bytes are written.
 *
 * @param descriptor open destination descriptor
 * @param target initially accepted destination state
 * @param policy save force setting
 * @return success for an accepted regular file, or a conflict or I/O status
 */
static ExecStatus check_open_target(
    Arena* scratch,
    i32 descriptor,
    const SaveTarget* target,
    const SavePolicy* policy
) {
    FileStat opened = { 0 };
    ExecStatus status = fs_stat_fd(descriptor, &opened);
    if (status != STATUS_OK) {
        return status;
    }
    if (!opened.is_reg) {
        return STATUS_ERR_INVALID;
    }
    FileStat current = { 0 };
    status = fs_stat_path(scratch, target->resolved_path, &current);
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_ERR_CONFLICT;
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (!buffer_stat_matches_disk(&opened, &current)) {
        return STATUS_ERR_CONFLICT;
    }
    bool changed = target->exists && !buffer_stat_matches_disk(&opened, &target->stat);
    if (changed && !policy->force) {
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_OK;
}

/**
 * remove a successful recovery copy or retain its path after a failed write.
 *
 * @param buffer buffer whose recovery path is updated
 * @param scratch scratch arena for unlink operations
 * @param backup_path temporary recovery path, or null when no copy was made
 * @param status write status to preserve or update
 * @return final write status
 */
static ExecStatus finish_recovery_copy(
    Buffer* buffer,
    Arena* scratch,
    ByteBuffer* backup_path,
    const FileStat* backup_stat,
    ExecStatus status
) {
    if (backup_path == nullptr) {
        return status;
    }
    if (status == STATUS_OK) {
        cleanup_save_temp(scratch, byte_buffer_slice(backup_path), backup_stat);
        byte_buffer_clear(buffer->recovery_path);
    } else {
        byte_buffer_clear(buffer->recovery_path);
        ExecStatus path_status =
            byte_buffer_append(buffer->recovery_path, byte_buffer_slice(backup_path));
        if (path_status != STATUS_OK) {
            status = path_status;
        }
    }
    byte_buffer_destroy(backup_path);
    return status;
}

/**
 * open and validate an in-place target, then preserve its original bytes when readable.
 *
 * @param buffer buffer whose recovery path may be retained
 * @param scratch arena used for path and recovery operations
 * @param target accepted destination snapshot
 * @param policy force mode and test hooks
 * @param prepared destination descriptor and recovery copy outputs
 * @return success after the final conflict check, or a conflict or I/O status
 */
static ExecStatus prepare_inplace(
    Buffer* buffer,
    Arena* scratch,
    const SaveTarget* target,
    const SavePolicy* policy,
    InplaceTarget* prepared
) {
    bool write_only = false;
    ExecStatus status = STATUS_OK;
    if (target->exists) {
        status =
            fs_open_existing_inplace(scratch, target->resolved_path, false, &prepared->descriptor);
        if (status == STATUS_ERR_IO && policy->force) {
            status = fs_open_existing_inplace(
                scratch, target->resolved_path, true, &prepared->descriptor
            );
            write_only = status == STATUS_OK;
        }
        if (status == STATUS_ERR_NOT_FOUND) {
            status = STATUS_ERR_CONFLICT;
        }
    } else {
        status = fs_open_inplace(scratch, target->resolved_path, 0644U, &prepared->descriptor);
    }
    if (status != STATUS_OK) {
        return status;
    }
    status = check_open_target(scratch, prepared->descriptor, target, policy);
    if (status == STATUS_OK && target->exists) {
        if (!write_only) {
            status = make_recovery_copy(buffer, scratch, target, policy, prepared);
            bool can_force = status != STATUS_OK && status != STATUS_ERR_OOM;
            if (can_force && policy->force) {
                status = STATUS_OK;
            }
        }
    }
    if (status == STATUS_OK && prepared->backup != nullptr) {
        status = byte_buffer_reserve(buffer->recovery_path, byte_buffer_length(prepared->backup));
    }
    if (status == STATUS_OK && policy->injection != nullptr) {
        if (policy->injection->inplace_hook != nullptr) {
            policy->injection->inplace_hook(policy->injection->context, target->resolved_path);
        }
    }
    if (status == STATUS_OK) {
        status = check_open_target(scratch, prepared->descriptor, target, policy);
    }
    return status;
}

/** confirm that a completed in-place write still belongs to the target path. */
static ExecStatus check_written_path(Arena* scratch, ByteSlice path, const FileStat* written) {
    FileStat current = { 0 };
    ExecStatus status = fs_stat_path(scratch, path, &current);
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_ERR_CONFLICT;
    }
    if (status != STATUS_OK) {
        return status;
    }
    bool different = current.dev != written->dev || current.ino != written->ino;
    if (!current.is_reg || different) {
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_OK;
}

/**
 * promote original data and write buffer contents in place after creating a recovery copy.
 *
 * @param buffer non-null buffer handle
 * @param scratch non-null scratch arena for path operations
 * @param target non-null resolved destination target
 * @param policy force mode and test hooks
 * @param out_written_stat non-null output receiving metadata from the written descriptor
 * @return execution status; STATUS_OK on success or error status on failure
 */
static ExecStatus save_inplace(
    Buffer* buffer,
    Arena* scratch,
    const SaveTarget* target,
    const SavePolicy* policy,
    FileStat* out_written_stat
) {
    ExecStatus status = orig_store_promote(&buffer->orig);
    if (status != STATUS_OK) {
        return status;
    }
    InplaceTarget prepared = { .descriptor = -1 };
    status = prepare_inplace(buffer, scratch, target, policy, &prepared);
    if (status != STATUS_OK) {
        if (prepared.descriptor >= 0) {
            fs_close(prepared.descriptor);
        }
        if (prepared.backup != nullptr) {
            cleanup_save_temp(scratch, byte_buffer_slice(prepared.backup), &prepared.backup_stat);
            byte_buffer_destroy(prepared.backup);
        }
        return status;
    }
    status = fs_truncate(prepared.descriptor, 0);
    u64 written = 0;
    bool fail_write = policy->injection != nullptr && policy->injection->fail_write;
    if (status == STATUS_OK && fail_write) {
        u8 prefix[3] = { 0 };
        u64 length = min_u64(buffer_total_bytes(buffer), sizeof(prefix));
        status = buffer_read(buffer, 0, length, prefix);
        if (status == STATUS_OK) {
            status = fs_write_all(prepared.descriptor, slice_from_parts(prefix, length));
        }
        if (status == STATUS_OK) {
            status = STATUS_ERR_IO;
        }
    } else if (status == STATUS_OK) {
        status = write_tree_to_fd(buffer, prepared.descriptor, &written);
    }
    bool can_truncate = !target->exists || target->stat.is_reg;
    if (status == STATUS_OK && can_truncate) {
        status = fs_truncate(prepared.descriptor, written);
    }
    if (status == STATUS_OK && target->exists) {
        status = fs_set_mode(prepared.descriptor, target->stat.mode);
    }
    bool has_postwrite_hook =
        policy->injection != nullptr && policy->injection->postwrite_hook != nullptr;
    if (status == STATUS_OK && has_postwrite_hook) {
        policy->injection->postwrite_hook(policy->injection->context, target->resolved_path);
    }
    if (status == STATUS_OK) {
        status = fs_stat_fd(prepared.descriptor, out_written_stat);
    }
    if (status == STATUS_OK && out_written_stat->size != written) {
        status = STATUS_ERR_CONFLICT;
    }
    if (status == STATUS_OK) {
        status = fs_sync_fd(prepared.descriptor);
    }
    if (status == STATUS_OK) {
        status = check_written_path(scratch, target->opened_path, out_written_stat);
    }
    fs_close(prepared.descriptor);
    return finish_recovery_copy(buffer, scratch, prepared.backup, &prepared.backup_stat, status);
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
    ByteSlice override_path,
    const SaveResult* result
) {
    if (override_path.len > 0) {
        byte_buffer_clear(buffer->file_path);
        ExecStatus status = byte_buffer_append(buffer->file_path, override_path);
        if (status != STATUS_OK) {
            return status;
        }
    }
    buffer->disk_stat = result->written_stat;
    buffer->has_disk_stat = true;
    buffer->durability_unknown = result->durability_unknown;
    buffer->saved_undo_id = undo_tree_current(buffer->undo);
    buffer->format_dirty = false;
    buffer_notify_saved(buffer);
    return STATUS_OK;
}

/**
 * inspect a resolved save path and record its accepted target metadata.
 *
 * @param scratch scratch arena for filesystem path operations
 * @param target resolved destination and output metadata
 * @return success when absent or regular, otherwise a path or type error
 */
static ExecStatus inspect_save_target(Arena* scratch, SaveTarget* target) {
    ExecStatus status = fs_stat_path(scratch, target->resolved_path, &target->stat);
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    target->exists = true;
    status = fs_is_symlink(scratch, target->resolved_path, &target->is_symlink);
    if (status != STATUS_OK) {
        return status;
    }
    if (!target->stat.is_reg) {
        return STATUS_ERR_INVALID;
    }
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
[[nodiscard]] ExecStatus buffer_save_with_hook(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice override_path,
    bool force,
    const BufferSaveInjection* injection
) {
    assert(buffer != nullptr && scratch != nullptr);
    byte_buffer_clear(buffer->recovery_path);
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
        .opened_path = raw_path,
    };
    status = inspect_save_target(scratch, &target);
    if (status != STATUS_OK) {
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
    bool has_save_hook = injection != nullptr && injection->hook != nullptr;
    if (status == STATUS_OK && has_save_hook) {
        injection->hook(injection->context, target.exists);
    }
    SaveResult result = { 0 };
    SavePolicy policy = { .allocator = buffer->allocator, .force = force, .injection = injection };
    bool regular_file = target.stat.is_reg;
    bool single_link = target.stat.nlink == 1;
    bool no_attributes = !target.stat.has_xattr;
    bool simple_file = regular_file && single_link && no_attributes;
    bool use_atomic = !target.exists || (simple_file && !target.is_symlink);
    if (status == STATUS_OK && use_atomic) {
        status = save_atomic(buffer, scratch, &target, &policy, &result);
    }
    if (status == STATUS_OK && !result.did_atomic) {
        status = save_inplace(buffer, scratch, &target, &policy, &result.written_stat);
    }
    if (status == STATUS_OK) {
        status = commit_save_metadata(buffer, override_path, &result);
    }
    byte_buffer_destroy(resolved_path);
    return status;
}

/**
 * persist buffer contents to disk using no-replace publication for new paths.
 *
 * @param buffer non-null buffer handle
 * @param scratch non-null scratch arena for filesystem path operations
 * @param override_path optional destination path replacing the buffer path when non-empty
 * @param force true to overwrite despite disk conflict or existing target file
 * @return execution status; STATUS_OK on save, STATUS_ERR_CONFLICT on an external change, or
 * another error status
 */
[[nodiscard]] ExecStatus buffer_save(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice override_path,
    bool force
) {
    return buffer_save_with_hook(buffer, scratch, override_path, force, nullptr);
}

/**
 * return the total byte length of a buffer-backed text source.
 *
 * @param context pointer to the backing Buffer
 * @return total bytes in the buffer active root
 */
