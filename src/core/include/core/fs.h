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

[[nodiscard]] ExecStatus fs_stat_path(Arena* scratch, ByteSlice path, FileStat* out_stat);
[[nodiscard]] ExecStatus fs_is_symlink(Arena* scratch, ByteSlice path, bool* out_is_link);
[[nodiscard]] ExecStatus fs_resolve_target_path(
    Arena* scratch,
    ByteSlice path,
    HeapBuf* out_real_path
);
[[nodiscard]] ExecStatus fs_open_read(Arena* scratch, ByteSlice path, int32_t* out_fd);
[[nodiscard]] ExecStatus fs_open_write_inplace(
    Arena* scratch,
    ByteSlice path,
    uint32_t create_mode,
    int32_t* out_fd
);
[[nodiscard]] ExecStatus fs_create_temp_sibling(
    Arena* scratch,
    ByteSlice target_path,
    HeapBuf* out_tmp_path,
    int32_t* out_fd,
    bool* out_perm_denied
);
[[nodiscard]] ExecStatus fs_write_all(int32_t fd, ByteSlice data);
[[nodiscard]] ExecStatus fs_truncate(int32_t fd, uint64_t size);
[[nodiscard]] ExecStatus fs_sync_fd(int32_t fd);
[[nodiscard]] ExecStatus fs_sync_parent_dir(Arena* scratch, ByteSlice target_path);
[[nodiscard]] ExecStatus fs_copy_metadata(int32_t fd, const FileStat* st, bool* out_owner_ok);
[[nodiscard]] ExecStatus fs_rename_replace(Arena* scratch, ByteSlice src_path, ByteSlice dst_path);
[[nodiscard]] ExecStatus fs_unlink(Arena* scratch, ByteSlice path);
void fs_close(int32_t fd);
uint64_t fs_monotonic_ns(void);

[[nodiscard]] ExecStatus fs_create_temp_dir(Arena* scratch, HeapBuf* out_dir_path);
[[nodiscard]] ExecStatus fs_remove_dir(Arena* scratch, ByteSlice dir_path);
[[nodiscard]] ExecStatus fs_create_symlink(Arena* scratch, ByteSlice target, ByteSlice link_path);
[[nodiscard]] ExecStatus fs_create_hardlink(
    Arena* scratch,
    ByteSlice existing_path,
    ByteSlice link_path
);
[[nodiscard]] ExecStatus fs_chmod_path(Arena* scratch, ByteSlice path, uint32_t mode);
bool fs_is_euid_root(void);
[[nodiscard]] ExecStatus fs_read_file(Arena* scratch, ByteSlice path, HeapBuf* out_data);
[[nodiscard]] ExecStatus fs_default_rc_path(HeapBuf* out_path);
[[nodiscard]] ExecStatus fs_default_languages_path(HeapBuf* out_path);

/* The directory of the rc file, with a trailing slash, from XDG_CONFIG_HOME or HOME. */
[[nodiscard]] ExecStatus fs_config_dir(HeapBuf* out_dir);

/* A leading "~" or "~/" becomes $HOME; STATUS_ERR_NOT_FOUND when that is needed but unset. */
[[nodiscard]] ExecStatus fs_expand_home(ByteSlice path, HeapBuf* out_path);
typedef enum : uint8_t {
    FS_KIND_NONE = 0,
    FS_KIND_FILE,
    FS_KIND_DIR,
    FS_KIND_SYMLINK,
    FS_KIND_OTHER,
} FsKind;

/* What the path itself is, without following a final symlink; FS_KIND_NONE when it is absent. */
[[nodiscard]] ExecStatus fs_path_kind(Arena* scratch, ByteSlice path, FsKind* out_kind);

/* The current directory with symlinks resolved, without a trailing slash (except for "/"). */
[[nodiscard]] ExecStatus fs_getcwd(HeapBuf* out_path);

/* STATUS_ERR_CONFLICT when the path exists, STATUS_ERR_NOT_FOUND when its parent is missing. */
[[nodiscard]] ExecStatus fs_mkdir(Arena* scratch, ByteSlice path, uint32_t mode);

/* Creates an empty regular file; STATUS_ERR_CONFLICT when the path exists. */
[[nodiscard]] ExecStatus fs_create_empty_file(Arena* scratch, ByteSlice path, uint32_t mode);

/*
 * Moves src to dst without ever replacing an existing dst (STATUS_ERR_CONFLICT). The existence
 * check and the rename are separate calls, so a path created in between is still replaced.
 */
[[nodiscard]] ExecStatus fs_rename(Arena* scratch, ByteSlice src_path, ByteSlice dst_path);

/* Removes an empty directory. */
[[nodiscard]] ExecStatus fs_rmdir(Arena* scratch, ByteSlice dir_path);

[[nodiscard]] ExecStatus fs_list_dir(
    Arena* scratch,
    ByteSlice dir_path,
    HeapBuf* out_names,
    HeapBuf* out_entries
);
