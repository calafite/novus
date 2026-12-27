/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct {
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint64_t nlink;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    bool is_reg;
    bool has_xattr;
} FileStat;

typedef struct {
    uint32_t name_off;
    uint32_t name_len;
    bool is_dir;
} FsDirEntry;

typedef enum : uint8_t {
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
[[nodiscard]] ExecStatus fs_resolve_target_path(
    Arena* scratch,
    ByteSlice path,
    HeapBuf* out_real_path
);

/**
 * open an existing file for reading with close-on-exec enabled.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path path to the file to open
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing, or
 * STATUS_ERR_IO on open failure
 */
[[nodiscard]] ExecStatus fs_open_read(Arena* scratch, ByteSlice path, int32_t* out_descriptor);

/**
 * open or create a file for write-only in-place updates with close-on-exec enabled.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path destination file path
 * @param create_mode permission bits masked to 07777 when creating a new file
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on open failure
 */
[[nodiscard]] ExecStatus fs_open_write_inplace(
    Arena* scratch,
    ByteSlice path,
    uint32_t create_mode,
    int32_t* out_descriptor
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
[[nodiscard]] ExecStatus fs_create_temp_sibling(
    Arena* scratch,
    ByteSlice target_path,
    HeapBuf* out_temp_path,
    int32_t* out_descriptor,
    bool* out_perm_denied
);

/**
 * write every byte in data to descriptor, retrying on EINTR.
 *
 * @param descriptor open writable file descriptor
 * @param data byte slice to write; pointer must be non-null when length is nonzero
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on write failure or zero write
 */
[[nodiscard]] ExecStatus fs_write_all(int32_t descriptor, ByteSlice data);

/**
 * truncate or extend an open file to exact byte size, retrying on EINTR.
 *
 * @param descriptor open writable file descriptor
 * @param size desired byte length, must fit in int64_t
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW if size exceeds INT64_MAX,
 * or STATUS_ERR_IO on ftruncate failure
 */
[[nodiscard]] ExecStatus fs_truncate(int32_t descriptor, uint64_t size);

/**
 * flush data and metadata for an open file descriptor to durable storage, retrying on EINTR.
 *
 * @param descriptor open file descriptor to synchronize
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on fsync failure
 */
[[nodiscard]] ExecStatus fs_sync_fd(int32_t descriptor);

/**
 * synchronize the parent directory of target_path to make directory entry updates durable.
 *
 * ignores filesystems returning EINVAL, EBADF, or EROFS on directory fsync.
 *
 * @param scratch non-null arena used for temporary directory path null-termination
 * @param target_path file path whose parent directory should be synced
 * @return execution status; STATUS_OK on success or unsupported directory sync, or STATUS_ERR_IO
 * on open or fatal fsync failure
 */
[[nodiscard]] ExecStatus fs_sync_parent_dir(Arena* scratch, ByteSlice target_path);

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
    int32_t descriptor,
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
void fs_close(int32_t descriptor);

/**
 * read the current monotonic clock timestamp in nanoseconds.
 *
 * @return elapsed monotonic nanoseconds, or zero if clock_gettime fails
 */
[[nodiscard]] uint64_t fs_monotonic_ns(void);

/**
 * create a unique temporary directory under /tmp for testing.
 *
 * @param scratch non-null arena parameter retained for signature consistency
 * @param out_dir_path non-null buffer receiving the created directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO when mkdtemp fails
 */
[[nodiscard]] ExecStatus fs_create_temp_dir(Arena* scratch, HeapBuf* out_dir_path);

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
[[nodiscard]] ExecStatus fs_chmod_path(Arena* scratch, ByteSlice path, uint32_t mode);

/**
 * report whether the process effective user id is root.
 *
 * @return true when geteuid returns zero
 */
[[nodiscard]] bool fs_is_euid_root(void);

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
[[nodiscard]] ExecStatus fs_read_file(Arena* scratch, ByteSlice path, HeapBuf* out_data);

/**
 * compute the default rc configuration file path from XDG_CONFIG_HOME or HOME.
 *
 * @param out_path non-null buffer receiving the resolved path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_default_rc_path(HeapBuf* out_path);

/**
 * compute the default languages.toml path from XDG_CONFIG_HOME or HOME.
 *
 * @param out_path non-null buffer receiving the resolved path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_default_languages_path(HeapBuf* out_path);

/**
 * compute the configuration directory with a trailing slash from XDG_CONFIG_HOME or HOME.
 *
 * @param out_dir non-null buffer receiving the config directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_config_dir(HeapBuf* out_dir);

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
[[nodiscard]] ExecStatus fs_expand_home(ByteSlice path, HeapBuf* out_path);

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
[[nodiscard]] ExecStatus fs_getcwd(HeapBuf* out_path);

/**
 * create a directory at path with the requested permission mode.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path directory path to create
 * @param mode permission bits passed to mkdir
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when the path exists,
 * STATUS_ERR_NOT_FOUND when a parent directory is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_mkdir(Arena* scratch, ByteSlice path, uint32_t mode);

/**
 * create a new empty regular file exclusively at path with the requested permission mode.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path file path to create
 * @param mode permission bits passed to open
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when the path exists,
 * STATUS_ERR_NOT_FOUND when a parent directory is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_create_empty_file(Arena* scratch, ByteSlice path, uint32_t mode);

/**
 * move source_path to dest_path without replacing an existing destination entry.
 *
 * performs an existence check before calling rename, so a path created concurrently between the
 * two calls may still be replaced.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not already exist
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when dest_path exists,
 * STATUS_ERR_NOT_FOUND when source_path is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_rename(Arena* scratch, ByteSlice source_path, ByteSlice dest_path);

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
    HeapBuf* out_names,
    HeapBuf* out_entries
);
