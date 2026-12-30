/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-30
 */
#pragma once

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct {
    u64 dev;
    u64 ino;
    u64 size;
    i64 mtime_sec;
    i64 mtime_nsec;
    i64 ctime_sec;
    i64 ctime_nsec;
    u64 nlink;
    u32 mode;
    u32 uid;
    u32 gid;
    bool is_reg;
    bool has_xattr;
} FileStat;

typedef struct {
    u32 name_off;
    u32 name_len;
    bool is_dir;
} FsDirEntry;

typedef enum : u8 {
    FS_KIND_NONE = 0,
    FS_KIND_FILE,
    FS_KIND_DIR,
    FS_KIND_SYMLINK,
    FS_KIND_OTHER,
} FsKind;

/**
 * retrieve metadata for path, following any final symlink.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path target filesystem path
 * @param out_stat non-null output receiving the populated metadata record
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing,
 * STATUS_ERR_INVALID or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM from arena encoding, or
 * STATUS_ERR_IO on other stat failures
 */
[[nodiscard]] ExecStatus fs_stat_path(Arena* scratch, ByteSlice path, FileStat* out_stat);

/** retrieve path metadata without following the final symbolic link, with stat path errors. */
[[nodiscard]] ExecStatus fs_lstat_path(Arena* scratch, ByteSlice path, FileStat* out_stat);

/**
 * retrieve metadata from an open descriptor without resolving a path again.
 *
 * @param descriptor open file descriptor
 * @param out_stat non-null output receiving the populated metadata record
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on fstat failure
 */
[[nodiscard]] ExecStatus fs_stat_fd(i32 descriptor, FileStat* out_stat);

/**
 * test whether path itself is a symbolic link without following the final component.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path target filesystem path
 * @param out_is_link non-null output receiving true when path is a symlink
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing, or
 * STATUS_ERR_IO on other lstat failures
 */
[[nodiscard]] ExecStatus fs_is_symlink(Arena* scratch, ByteSlice path, bool* out_is_link);

/**
 * canonicalize path by resolving relative prefixes, dot segments, and symbolic links.
 *
 * allows a missing final component while failing if an intermediate component does not exist or
 * if symlink expansion exceeds the hop limit.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path non-empty input path to resolve
 * @param out_real_path non-null buffer receiving the resolved path without a trailing nul
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for empty path,
 * STATUS_ERR_NOT_FOUND for a missing intermediate directory, STATUS_ERR_OOM on growth failure, or
 * STATUS_ERR_IO on system call or symlink loop errors
 */
[[nodiscard]] ExecStatus fs_resolve_path(Arena* scratch, ByteSlice path, ByteBuffer* out_real_path);

/** normalize a path to an absolute path without resolving filesystem entries. */
[[nodiscard]] ExecStatus fs_normalize_path(ByteSlice path, ByteBuffer* out);

/**
 * open an existing regular file for reading without blocking on special files.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path path to the file to open
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing,
 * STATUS_ERR_INVALID for a nonregular file, or STATUS_ERR_IO on open or stat failure
 */
[[nodiscard]] ExecStatus fs_open_read(Arena* scratch, ByteSlice path, i32* out_descriptor);

/**
 * open or create a regular file for in-place updates and recovery reads without blocking on
 * special files.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path destination file path
 * @param create_mode permission bits masked to 07777 when creating a new file
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for a nonregular file,
 * or STATUS_ERR_IO on open or stat failure
 */
[[nodiscard]] ExecStatus fs_open_inplace(
    Arena* scratch,
    ByteSlice path,
    u32 create_mode,
    i32* out_descriptor
);

/**
 * open an existing regular file for in-place updates without creating a replacement path.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path existing destination path
 * @param write_only true to request a write-only descriptor when force permits it
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when removed, or an error
 */
[[nodiscard]] ExecStatus fs_open_existing_inplace(
    Arena* scratch,
    ByteSlice path,
    bool write_only,
    i32* out_descriptor
);

/**
 * create a uniquely named temporary sibling file in the parent directory of target_path.
 *
 * sets out_perm_denied when creation fails due to permissions or a read-only filesystem.
 *
 * @param scratch non-null arena parameter retained for signature consistency
 * @param target_path destination file path whose parent directory hosts the temporary file
 * @param out_temp_path non-null buffer receiving the created temporary path
 * @param out_descriptor non-null output receiving the open descriptor with close-on-exec set
 * @param out_perm_denied optional output flag indicating permission or read-only failure
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM on path growth failure, or
 * STATUS_ERR_IO when mkstemp fails
 */
[[nodiscard]] ExecStatus fs_temp_sibling(
    Arena* scratch,
    ByteSlice target_path,
    ByteBuffer* out_temp_path,
    i32* out_descriptor,
    bool* out_perm_denied
);

/**
 * write every byte in data to descriptor, retrying on EINTR.
 *
 * @param descriptor open writable file descriptor
 * @param data byte slice to write; pointer must be non-null when length is nonzero
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on write failure or zero write
 */
[[nodiscard]] ExecStatus fs_write_all(i32 descriptor, ByteSlice data);

/**
 * restore permission bits on an open file after writing.
 *
 * @param descriptor open file descriptor
 * @param mode permission and special bits to restore
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on failure
 */
[[nodiscard]] ExecStatus fs_set_mode(i32 descriptor, u32 mode);

/**
 * truncate or extend an open file to exact byte size, retrying on EINTR.
 *
 * @param descriptor open writable file descriptor
 * @param size desired byte length, must fit in int64_t
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW if size exceeds INT64_MAX,
 * or STATUS_ERR_IO on ftruncate failure
 */
[[nodiscard]] ExecStatus fs_truncate(i32 descriptor, u64 size);

/**
 * flush data and metadata for an open file descriptor to durable storage, retrying on EINTR.
 *
 * @param descriptor open file descriptor to synchronize
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on fsync failure
 */
[[nodiscard]] ExecStatus fs_sync_fd(i32 descriptor);

/**
 * synchronize the parent directory of target_path to make directory entry updates durable.
 *
 * reports unsupported and failed directory sync operations to the caller.
 *
 * @param scratch non-null arena used for temporary directory path null-termination
 * @param target_path file path whose parent directory should be synced
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO when directory sync is
 * unsupported or fails
 */
[[nodiscard]] ExecStatus fs_sync_parent(Arena* scratch, ByteSlice target_path);

/**
 * copy permission bits and ownership from file_stat onto an open file descriptor.
 *
 * reports ownership failure via out_owner_ok set to false instead of returning an error when
 * fchown fails with EPERM or EACCES.
 *
 * @param descriptor open file descriptor to update
 * @param file_stat non-null source metadata record
 * @param out_owner_ok non-null output receiving true when ownership matched or was applied
 * @return execution status; STATUS_OK on success or unprivileged chown denial, or STATUS_ERR_IO
 * on chmod or other chown failures
 */
[[nodiscard]] ExecStatus fs_copy_metadata(
    i32 descriptor,
    const FileStat* file_stat,
    bool* out_owner_ok
);

/**
 * rename source_path to dest_path, atomically replacing any existing target file.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path to replace
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on rename failure
 */
[[nodiscard]] ExecStatus fs_rename_replace(
    Arena* scratch,
    ByteSlice source_path,
    ByteSlice dest_path
);

/**
 * publish source_path only when dest_path has no directory entry.
 *
 * uses atomic no-replace rename where available and an exclusive hard-link fallback for files.
 * the link fallback leaves the source name for the caller to remove. this primitive is
 * intended for temporary files owned by the caller. directories fail safely when the
 * platform cannot provide atomic no-replace rename.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not exist
 * @return execution status; STATUS_OK on publication, STATUS_ERR_CONFLICT when occupied,
 * STATUS_ERR_NOT_FOUND when a source or parent is missing, STATUS_ERR_UNSUPPORTED when no safe
 * operation is available, or STATUS_ERR_IO on failure
 */
[[nodiscard]] ExecStatus fs_publish_noreplace(
    Arena* scratch,
    ByteSlice source_path,
    ByteSlice dest_path
);

typedef void (*FsPublishHook)(void* context);

/**
 * publish a path after an optional test callback injects a concurrent directory entry.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not exist
 * @param hook optional callback invoked immediately before no-replace publication
 * @param context opaque callback context
 * @return publication status, including STATUS_ERR_CONFLICT when the callback creates the target
 */
[[nodiscard]] ExecStatus fs_publish_hook(
    Arena* scratch,
    ByteSlice source_path,
    ByteSlice dest_path,
    FsPublishHook hook,
    void* context
);

/**
 * remove a directory entry pointing to a file or symlink.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path path to unlink
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing, or
 * STATUS_ERR_IO on other unlink failures
 */
[[nodiscard]] ExecStatus fs_unlink(Arena* scratch, ByteSlice path);

/**
 * close a file descriptor when nonnegative.
 *
 * @param descriptor file descriptor to close, or negative for a no-op
 */
void fs_close(i32 descriptor);

/**
 * read the current monotonic clock timestamp in nanoseconds.
 *
 * @return elapsed monotonic nanoseconds, or zero if clock_gettime fails
 */
[[nodiscard]] u64 fs_monotonic_ns(void);

/**
 * create a unique temporary directory under /tmp for testing.
 *
 * @param scratch non-null arena parameter retained for signature consistency
 * @param out_dir_path non-null buffer receiving the created directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO when mkdtemp fails
 */
[[nodiscard]] ExecStatus fs_temp_dir(Arena* scratch, ByteBuffer* out_dir_path);

/**
 * remove an empty directory.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path path to the empty directory to remove
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on rmdir failure
 */
[[nodiscard]] ExecStatus fs_remove_dir(Arena* scratch, ByteSlice dir_path);

/**
 * create a symbolic link at link_path pointing to target.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param target link destination text
 * @param link_path path of the symbolic link to create
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on symlink failure
 */
[[nodiscard]] ExecStatus fs_create_symlink(Arena* scratch, ByteSlice target, ByteSlice link_path);

/**
 * create a hard link at link_path referencing existing_path.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param existing_path path to an existing file
 * @param link_path new hard link path to create
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on link failure
 */
[[nodiscard]] ExecStatus fs_create_hardlink(
    Arena* scratch,
    ByteSlice existing_path,
    ByteSlice link_path
);

/**
 * update permission bits of path masked to 07777.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path target filesystem path
 * @param mode permission bits to apply
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on chmod failure
 */
[[nodiscard]] ExecStatus fs_chmod_path(Arena* scratch, ByteSlice path, u32 mode);

/**
 * report whether the process effective user id is root.
 *
 * @return true when geteuid returns zero
 */
[[nodiscard]] bool fs_is_root(void);

/**
 * read the entire contents of a regular file into out_data.
 *
 * rewinds the scratch arena after opening the file. fails on non-regular files.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path non-empty path to the regular file
 * @param out_data non-null buffer cleared and populated with file contents
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for empty path or non-regular
 * file, STATUS_ERR_NOT_FOUND when missing, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO on open, fstat, or read failure
 */
[[nodiscard]] ExecStatus fs_read_file(Arena* scratch, ByteSlice path, ByteBuffer* out_data);

/**
 * read up to max_bytes from the start of a regular file into out_data.
 *
 * rewinds the scratch arena after opening the file. fails on non-regular files.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path non-empty path to the regular file
 * @param max_bytes maximum number of bytes to read from the beginning of the file
 * @param out_data non-null buffer cleared and populated with the file prefix
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for empty path or non-regular
 * file, STATUS_ERR_NOT_FOUND when missing, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO on open, fstat, or read failure
 */
[[nodiscard]] ExecStatus fs_read_prefix(
    Arena* scratch,
    ByteSlice path,
    u64 max_bytes,
    ByteBuffer* out_data
);

/**
 * compute the default rc configuration file path from XDG_CONFIG_HOME or HOME.
 *
 * @param out_path non-null buffer receiving the resolved path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_rc_path(ByteBuffer* out_path);

/**
 * compute the default languages.toml path from XDG_CONFIG_HOME or HOME.
 *
 * @param out_path non-null buffer receiving the resolved path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_languages_path(ByteBuffer* out_path);

/**
 * compute the configuration directory with a trailing slash from XDG_CONFIG_HOME or HOME.
 *
 * @param out_dir non-null buffer receiving the config directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_config_dir(ByteBuffer* out_dir);

/**
 * expand a leading tilde or tilde-slash prefix using the HOME environment variable.
 *
 * leaves paths without a tilde prefix unchanged.
 *
 * @param path input path slice
 * @param out_path non-null buffer receiving the expanded path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when HOME is needed but
 * unset, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_expand_home(ByteSlice path, ByteBuffer* out_path);

/**
 * classify what path itself refers to without following a final symlink.
 *
 * sets out_kind to FS_KIND_NONE and returns STATUS_OK when the path is absent or under a
 * non-directory component.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path path to inspect
 * @param out_kind non-null output receiving the entry kind
 * @return execution status; STATUS_OK on success or absence, or STATUS_ERR_IO on other lstat
 * failures
 */
[[nodiscard]] ExecStatus fs_path_kind(Arena* scratch, ByteSlice path, FsKind* out_kind);

/**
 * retrieve the current working directory with symlinks resolved and no trailing slash except root.
 *
 * @param out_path non-null buffer receiving the working directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO when getcwd fails
 */
[[nodiscard]] ExecStatus fs_getcwd(ByteBuffer* out_path);

/**
 * create a directory at path with the requested permission mode.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path directory path to create
 * @param mode permission bits passed to mkdir
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when the path exists,
 * STATUS_ERR_NOT_FOUND when a parent directory is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_mkdir(Arena* scratch, ByteSlice path, u32 mode);

/**
 * create a new empty regular file exclusively at path with the requested permission mode.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path file path to create
 * @param mode permission bits passed to open
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when the path exists,
 * STATUS_ERR_NOT_FOUND when a parent directory is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_create_file(Arena* scratch, ByteSlice path, u32 mode);

/**
 * move source_path to dest_path, checking that the destination is absent.
 * when no-replace rename is unsupported, a concurrent creation between the
 * check and the plain rename can be replaced.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not already exist
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when dest_path is occupied,
 * STATUS_ERR_NOT_FOUND when source_path is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_rename(Arena* scratch, ByteSlice source_path, ByteSlice dest_path);

/**
 * move a path and invoke an optional test callback immediately before publication.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not exist
 * @param hook optional callback used to inject a concurrent destination
 * @param context opaque callback context
 * @return publication status, including STATUS_ERR_CONFLICT when the destination appears
 */
[[nodiscard]] ExecStatus fs_rename_hook(
    Arena* scratch,
    ByteSlice source_path,
    ByteSlice dest_path,
    FsPublishHook hook,
    void* context
);

/**
 * remove an empty directory at dir_path.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path path to the empty directory to remove
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on rmdir failure
 */
[[nodiscard]] ExecStatus fs_rmdir(Arena* scratch, ByteSlice dir_path);

/**
 * list all entries in dir_path excluding dot and dot-dot, sorted lexicographically by name.
 *
 * packs entry names contiguously into out_names and stores offset-length records in out_entries.
 * clears both outputs on error.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path non-empty directory path to enumerate
 * @param out_names non-null buffer receiving packed entry name bytes
 * @param out_entries non-null buffer receiving sorted FsDirEntry records
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for empty path or non-dir,
 * STATUS_ERR_NOT_FOUND when missing, STATUS_ERR_OVERFLOW if names exceed UINT32_MAX bytes,
 * STATUS_ERR_OOM on buffer growth failure, or STATUS_ERR_IO on directory read failure
 */
[[nodiscard]] ExecStatus fs_list_dir(
    Arena* scratch,
    ByteSlice dir_path,
    ByteBuffer* out_names,
    ByteBuffer* out_entries
);

/**
 * list a directory like fs_list_dir, but stop once it holds more than max_entries entries.
 *
 * the limit applies to the entries read from the opened directory, so a directory that grows
 * while being read cannot exceed it. both outputs are cleared on error.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path non-empty directory path to enumerate
 * @param max_entries largest accepted number of entries
 * @param out_names non-null buffer receiving packed entry name bytes
 * @param out_entries non-null buffer receiving sorted FsDirEntry records
 * @return the statuses of fs_list_dir, or STATUS_ERR_OVERFLOW past the entry limit
 */
[[nodiscard]] ExecStatus fs_list_bounded(
    Arena* scratch,
    ByteSlice dir_path,
    u32 max_entries,
    ByteBuffer* out_names,
    ByteBuffer* out_entries
);
