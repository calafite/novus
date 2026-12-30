/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-30
 */
#include "core/fs.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
extern long int syscall(long int number, ...);
#endif
#if defined(__linux__) || defined(__APPLE__)
#include <sys/xattr.h>
#endif
#include <time.h>
#include <unistd.h>

#ifdef PATH_MAX
static constexpr u64 FS_PATH_BUF_CAP = static_cast(u64, PATH_MAX);
#else
constexpr u64 FS_PATH_BUF_CAP = 4096;
#endif

static constexpr u32 FS_MAX_SYMLINK_HOPS = 32;

/**
 * test whether the file at cpath carries any extended attributes.
 *
 * returns false on platforms without listxattr support.
 *
 * @param cpath null-terminated filesystem path
 * @return true when at least one extended attribute is present
 */
static bool path_has_xattr(const char* cpath) {
#if defined(__linux__)
    i64 n = static_cast(i64, listxattr(cpath, nullptr, 0));
    return n > 0;
#elif defined(__APPLE__)
    i64 n = static_cast(i64, listxattr(cpath, nullptr, 0, 0));
    return n > 0;
#else
    static_cast(void, cpath);
    return false;
#endif
}

/**
 * split a path slice into its parent directory slice and final base component.
 *
 * defaults parent to "." when no slash is present and "/" for entries directly under root.
 *
 * @param path input path slice
 * @param out_parent non-null output receiving the parent directory slice
 * @param out_base non-null output receiving the base component slice
 */
static void split_parent_and_base(ByteSlice path, ByteSlice* out_parent, ByteSlice* out_base) {
    u64 last_slash = UINT64_MAX;
    for (u64 i = path.len; i > 0; i -= 1) {
        if (path.ptr[i - 1] == '/') {
            last_slash = i - 1;
            break;
        }
    }
    if (last_slash == UINT64_MAX) {
        *out_parent = slice_from_cstr(".");
        *out_base = path;
        return;
    }
    if (last_slash == 0) {
        *out_parent = slice_from_cstr("/");
        *out_base = slice_sub(path, 1, path.len);
        return;
    }
    *out_parent = slice_sub(path, 0, last_slash);
    *out_base = slice_sub(path, last_slash + 1, path.len);
}

/**
 * replace out with the bytes of a null-terminated C string excluding the terminator.
 *
 * @param out non-null destination buffer
 * @param cstr non-null null-terminated source string
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM
 */
static ExecStatus set_buf_cstr(ByteBuffer* out, const char* cstr) {
    u64 len = static_cast(u64, strlen(cstr));
    byte_buffer_clear(out);
    return byte_buffer_append(out, slice_from_parts(reinterpret_cast(const u8*, cstr), len));
}

/**
 * join directory and base slices into a ByteBuffer with a single slash separator when needed.
 *
 * @param out non-null destination buffer cleared before writing
 * @param directory parent directory slice
 * @param base child entry name slice
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM
 */
static ExecStatus join_dir_base_buf(ByteBuffer* out, ByteSlice directory, ByteSlice base) {
    byte_buffer_clear(out);
    ExecStatus st = byte_buffer_append(out, directory);
    if (st != STATUS_OK) {
        return st;
    }
    if (directory.len > 0 && directory.ptr[directory.len - 1] != '/') {
        u8 slash = '/';
        st = byte_buffer_append(out, slice_from_parts(&slash, 1));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return byte_buffer_append(out, base);
}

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
static ExecStatus stat_path(Arena* scratch, ByteSlice path, FileStat* out_stat, bool follow) {
    assert(scratch != nullptr);
    assert(out_stat != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    struct stat sb = { 0 };
    int result = 0;
    if (follow) {
        result = stat(cpath, &sb);
    } else {
        result = lstat(cpath, &sb);
    }
    if (result != 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    u64 file_size = 0;
    if (sb.st_size >= 0) {
        file_size = static_cast(u64, sb.st_size);
    }
    bool has_xattr = false;
    if (S_ISREG(sb.st_mode)) {
        has_xattr = path_has_xattr(cpath);
    }
    *out_stat = (FileStat){
        .dev = static_cast(u64, sb.st_dev),
        .ino = static_cast(u64, sb.st_ino),
        .size = file_size,
#if defined(__APPLE__)
        .mtime_sec = static_cast(i64, sb.st_mtimespec.tv_sec),
        .mtime_nsec = static_cast(i64, sb.st_mtimespec.tv_nsec),
        .ctime_sec = static_cast(i64, sb.st_ctimespec.tv_sec),
        .ctime_nsec = static_cast(i64, sb.st_ctimespec.tv_nsec),
#else
        .mtime_sec = static_cast(i64, sb.st_mtim.tv_sec),
        .mtime_nsec = static_cast(i64, sb.st_mtim.tv_nsec),
        .ctime_sec = static_cast(i64, sb.st_ctim.tv_sec),
        .ctime_nsec = static_cast(i64, sb.st_ctim.tv_nsec),
#endif
        .nlink = static_cast(u64, sb.st_nlink),
        .mode = static_cast(u32, sb.st_mode),
        .uid = static_cast(u32, sb.st_uid),
        .gid = static_cast(u32, sb.st_gid),
        .is_reg = S_ISREG(sb.st_mode),
        .has_xattr = has_xattr,
    };
    return STATUS_OK;
}

/** retrieve path metadata following the final symbolic link. */
[[nodiscard]] ExecStatus fs_stat_path(Arena* scratch, ByteSlice path, FileStat* out_stat) {
    return stat_path(scratch, path, out_stat, true);
}

/** retrieve path metadata without following the final symbolic link. */
[[nodiscard]] ExecStatus fs_lstat_path(Arena* scratch, ByteSlice path, FileStat* out_stat) {
    return stat_path(scratch, path, out_stat, false);
}

/**
 * retrieve metadata from an open descriptor without resolving a path again.
 *
 * @param descriptor open file descriptor
 * @param out_stat non-null output receiving the populated metadata record
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on fstat failure
 */
[[nodiscard]] ExecStatus fs_stat_fd(i32 descriptor, FileStat* out_stat) {
    assert(out_stat != nullptr);
    struct stat metadata = { 0 };
    if (fstat(static_cast(int, descriptor), &metadata) != 0) {
        return STATUS_ERR_IO;
    }
    u64 file_size = 0;
    if (metadata.st_size >= 0) {
        file_size = static_cast(u64, metadata.st_size);
    }
    *out_stat = (FileStat){
        .dev = static_cast(u64, metadata.st_dev),
        .ino = static_cast(u64, metadata.st_ino),
        .size = file_size,
#if defined(__APPLE__)
        .mtime_sec = static_cast(i64, metadata.st_mtimespec.tv_sec),
        .mtime_nsec = static_cast(i64, metadata.st_mtimespec.tv_nsec),
        .ctime_sec = static_cast(i64, metadata.st_ctimespec.tv_sec),
        .ctime_nsec = static_cast(i64, metadata.st_ctimespec.tv_nsec),
#else
        .mtime_sec = static_cast(i64, metadata.st_mtim.tv_sec),
        .mtime_nsec = static_cast(i64, metadata.st_mtim.tv_nsec),
        .ctime_sec = static_cast(i64, metadata.st_ctim.tv_sec),
        .ctime_nsec = static_cast(i64, metadata.st_ctim.tv_nsec),
#endif
        .nlink = static_cast(u64, metadata.st_nlink),
        .mode = static_cast(u32, metadata.st_mode),
        .uid = static_cast(u32, metadata.st_uid),
        .gid = static_cast(u32, metadata.st_gid),
        .is_reg = S_ISREG(metadata.st_mode),
    };
    return STATUS_OK;
}

/**
 * test whether path itself is a symbolic link without following the final component.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path target filesystem path
 * @param out_is_link non-null output receiving true when path is a symlink
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing, or
 * STATUS_ERR_IO on other lstat failures
 */
[[nodiscard]] ExecStatus fs_is_symlink(Arena* scratch, ByteSlice path, bool* out_is_link) {
    assert(scratch != nullptr);
    assert(out_is_link != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    struct stat sb = { 0 };
    if (lstat(cpath, &sb) != 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    *out_is_link = S_ISLNK(sb.st_mode);
    return STATUS_OK;
}

/**
 * append a normalized path component onto out, collapsing dot and dot-dot segments.
 *
 * @param out non-null buffer holding the accumulated absolute path
 * @param comp path component slice without slashes
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM
 */
static ExecStatus push_component(ByteBuffer* out, ByteSlice comp) {
    bool is_dot = comp.len == 1 && comp.ptr[0] == '.';
    if (comp.len == 0 || is_dot) {
        return STATUS_OK;
    }
    bool is_dotdot = comp.len == 2 && comp.ptr[0] == '.' && comp.ptr[1] == '.';
    u64 len = byte_buffer_length(out);
    const u8* data = byte_buffer_data(out);
    if (is_dotdot) {
        while (len > 1 && data[len - 1] != '/') {
            len -= 1;
        }
        if (len > 1) {
            len -= 1;
        }
        return byte_buffer_resize(out, len);
    }
    if (len == 0 || data[len - 1] != '/') {
        u8 slash = '/';
        ExecStatus st = byte_buffer_append(out, slice_from_parts(&slash, 1));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return byte_buffer_append(out, comp);
}

/** normalize a path lexically without inspecting its filesystem entries. */
[[nodiscard]] ExecStatus fs_normalize_path(ByteSlice path, ByteBuffer* out) {
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out);
    if (path.ptr[0] == '/') {
        TRY(byte_buffer_append(out, SLICE_LIT("/")));
    } else {
        char cwd[FS_PATH_BUF_CAP] = { 0 };
        if (getcwd(cwd, sizeof(cwd)) == nullptr) {
            return STATUS_ERR_IO;
        }
        TRY(byte_buffer_append(out, slice_from_cstr(cwd)));
    }
    u64 start = 0;
    while (start < path.len) {
        u64 end = start;
        while (end < path.len && path.ptr[end] != '/') {
            end += 1U;
        }
        TRY(push_component(out, slice_sub(path, start, end)));
        start = end + 1U;
    }
    return STATUS_OK;
}

typedef struct {
    ByteBuffer* real_path;
    ByteBuffer* rem;
    ByteBuffer* next_rem;
    u64 pos;
    u32 hops;
} ResolveState;

/**
 * seed resolve state with the initial absolute base path and remaining components.
 *
 * @param path non-empty input path to normalize
 * @param state non-null resolution state whose buffers are initialized
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM, or STATUS_ERR_IO on getcwd
 * failure
 */
static ExecStatus init_resolve_state(ByteSlice path, ResolveState* state) {
    byte_buffer_clear(state->real_path);
    if (path.ptr[0] == '/') {
        u8 slash = '/';
        ExecStatus st = byte_buffer_append(state->real_path, slice_from_parts(&slash, 1));
        if (st != STATUS_OK) {
            return st;
        }
        return byte_buffer_append(state->rem, slice_from_parts(path.ptr + 1, path.len - 1));
    }
    char cwd[FS_PATH_BUF_CAP] = { 0 };
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
        return STATUS_ERR_IO;
    }
    ExecStatus st = set_buf_cstr(state->real_path, cwd);
    if (st != STATUS_OK) {
        return st;
    }
    return byte_buffer_append(state->rem, path);
}

/**
 * extract the next slash-delimited path component starting at state->pos.
 *
 * @param state non-null resolution state holding the remaining path queue
 * @param out_comp non-null output receiving the next component slice
 * @return true when a component was extracted, false when only slashes or end remain
 */
static bool next_path_component(ResolveState* state, ByteSlice* out_comp) {
    u64 rem_len = byte_buffer_length(state->rem);
    const u8* rem_data = byte_buffer_data(state->rem);
    while (state->pos < rem_len && rem_data[state->pos] == '/') {
        state->pos += 1;
    }
    if (state->pos >= rem_len) {
        return false;
    }
    u64 end = state->pos;
    while (end < rem_len && rem_data[end] != '/') {
        end += 1;
    }
    *out_comp = slice_from_parts(rem_data + state->pos, end - state->pos);
    state->pos = end;
    return true;
}

/**
 * report whether the unconsumed tail of rem contains only slash characters.
 *
 * @param rem non-null remaining path buffer
 * @param start_offset starting byte offset within rem
 * @return true when no non-slash bytes remain at or after start_offset
 */
static bool trailing_slashes_only(const ByteBuffer* rem, u64 start_offset) {
    u64 rem_len = byte_buffer_length(rem);
    const u8* rem_data = byte_buffer_data(rem);
    for (u64 index = start_offset; index < rem_len; index += 1) {
        if (rem_data[index] != '/') {
            return false;
        }
    }
    return true;
}

/**
 * read a symlink target and prepend it to the remaining path queue for continued resolution.
 *
 * @param cur_c null-terminated path of the symbolic link to read
 * @param saved_len real_path length prior to appending the symlink component
 * @param state non-null resolution state updated with the expanded target
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM, or STATUS_ERR_IO on loop or read
 * failure
 */
static ExecStatus expand_symlink(const char* cur_c, u64 saved_len, ResolveState* state) {
    if (state->hops >= FS_MAX_SYMLINK_HOPS) {
        return STATUS_ERR_IO;
    }
    char link_buf[FS_PATH_BUF_CAP] = { 0 };
    i64 rlen = static_cast(i64, readlink(cur_c, link_buf, sizeof(link_buf) - 1));
    if (rlen <= 0) {
        return STATUS_ERR_IO;
    }
    state->hops += 1;
    byte_buffer_clear(state->next_rem);
    ExecStatus st = byte_buffer_append(
        state->next_rem,
        slice_from_parts(reinterpret_cast(const u8*, link_buf), static_cast(u64, rlen))
    );
    u64 rem_len = byte_buffer_length(state->rem);
    if (st == STATUS_OK && state->pos < rem_len) {
        u8 slash = '/';
        st = byte_buffer_append(state->next_rem, slice_from_parts(&slash, 1));
        if (st == STATUS_OK) {
            const u8* rem_data = byte_buffer_data(state->rem);
            st = byte_buffer_append(
                state->next_rem, slice_from_parts(rem_data + state->pos, rem_len - state->pos)
            );
        }
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (link_buf[0] == '/') {
        st = byte_buffer_resize(state->real_path, 1);
        if (st != STATUS_OK) {
            return st;
        }
        byte_buffer_mutable_data(state->real_path)[0] = '/';
    } else {
        st = byte_buffer_resize(state->real_path, saved_len);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ByteBuffer* swap = state->rem;
    state->rem = state->next_rem;
    state->next_rem = swap;
    state->pos = 0;
    return STATUS_OK;
}

/**
 * inspect the current resolved path prefix via lstat and expand symlinks or validate absence.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param saved_len real_path length prior to appending the current component
 * @param state non-null resolution state updated when following symlinks
 * @param out_stop non-null output set to true when a missing final component stops traversal
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND for a missing intermediate
 * directory, STATUS_ERR_OOM, or STATUS_ERR_IO
 */
static ExecStatus probe_resolved_prefix(
    Arena* scratch,
    u64 saved_len,
    ResolveState* state,
    bool* out_stop
) {
    *out_stop = false;
    ArenaMark mark = arena_mark(scratch);
    const char* cur_c = nullptr;
    ExecStatus st = arena_push_cstr(scratch, byte_buffer_slice(state->real_path), &cur_c);
    if (st != STATUS_OK) {
        arena_rewind(scratch, mark);
        return st;
    }
    struct stat lsb = { 0 };
    if (lstat(cur_c, &lsb) == 0) {
        if (S_ISLNK(lsb.st_mode)) {
            st = expand_symlink(cur_c, saved_len, state);
        }
        arena_rewind(scratch, mark);
        return st;
    }
    i32 saved_err = static_cast(i32, errno);
    arena_rewind(scratch, mark);
    if (saved_err != ENOENT) {
        return STATUS_ERR_IO;
    }
    bool has_remaining = state->pos < byte_buffer_length(state->rem);
    if (has_remaining && !trailing_slashes_only(state->rem, state->pos)) {
        return STATUS_ERR_NOT_FOUND;
    }
    *out_stop = true;
    return STATUS_OK;
}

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
[[nodiscard]] ExecStatus fs_resolve_path(
    Arena* scratch,
    ByteSlice path,
    ByteBuffer* out_real_path
) {
    assert(scratch != nullptr);
    assert(out_real_path != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }

    Allocator allocator = byte_buffer_allocator(out_real_path);
    ByteBuffer* rem = nullptr;
    ByteBuffer* next_rem = nullptr;
    ExecStatus st = byte_buffer_create(allocator, 0, &rem);
    if (st != STATUS_OK) {
        return st;
    }
    st = byte_buffer_create(allocator, 0, &next_rem);
    if (st != STATUS_OK) {
        byte_buffer_destroy(rem);
        return st;
    }
    ResolveState state = {
        .real_path = out_real_path,
        .rem = rem,
        .next_rem = next_rem,
        .pos = 0,
        .hops = 0,
    };
    st = init_resolve_state(path, &state);
    ByteSlice comp = slice_empty();
    while (st == STATUS_OK && next_path_component(&state, &comp)) {
        u64 saved_len = byte_buffer_length(state.real_path);
        st = push_component(state.real_path, comp);
        if (st != STATUS_OK || byte_buffer_length(state.real_path) == saved_len) {
            continue;
        }
        bool stop = false;
        st = probe_resolved_prefix(scratch, saved_len, &state, &stop);
        if (stop) {
            break;
        }
    }
    byte_buffer_destroy(next_rem);
    byte_buffer_destroy(rem);
    return st;
}

/**
 * open an existing regular file for reading without blocking on special files.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path path to the file to open
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing, or
 * STATUS_ERR_IO on open failure
 */
[[nodiscard]] ExecStatus fs_open_read(Arena* scratch, ByteSlice path, i32* out_descriptor) {
    assert(scratch != nullptr);
    assert(out_descriptor != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    i32 descriptor = static_cast(i32, open(cpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (descriptor < 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    struct stat metadata = { 0 };
    if (fstat(static_cast(int, descriptor), &metadata) != 0) {
        fs_close(descriptor);
        return STATUS_ERR_IO;
    }
    if (!S_ISREG(metadata.st_mode)) {
        fs_close(descriptor);
        return STATUS_ERR_INVALID;
    }
    *out_descriptor = descriptor;
    return STATUS_OK;
}

/**
 * open or create a file for read/write in-place updates with close-on-exec enabled.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path destination file path
 * @param create_mode permission bits masked to 07777 when creating a new file
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on open failure
 */
[[nodiscard]] ExecStatus fs_open_inplace(
    Arena* scratch,
    ByteSlice path,
    u32 create_mode,
    i32* out_descriptor
) {
    assert(scratch != nullptr);
    assert(out_descriptor != nullptr);
    const char* cpath = nullptr;
    ExecStatus status = arena_push_cstr(scratch, path, &cpath);
    if (status != STATUS_OK) {
        return status;
    }
    i32 descriptor = static_cast(
        i32, open(
                 cpath, O_RDWR | O_CREAT | O_CLOEXEC | O_NONBLOCK,
                 static_cast(mode_t, create_mode & 07777U)
             )
    );
    if (descriptor < 0) {
        return STATUS_ERR_IO;
    }
    struct stat metadata = { 0 };
    if (fstat(static_cast(int, descriptor), &metadata) != 0) {
        fs_close(descriptor);
        return STATUS_ERR_IO;
    }
    if (!S_ISREG(metadata.st_mode)) {
        fs_close(descriptor);
        return STATUS_ERR_INVALID;
    }
    *out_descriptor = descriptor;
    return STATUS_OK;
}

/**
 * open an existing regular file for in-place updates without creating a replacement path.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path existing destination path
 * @param out_descriptor non-null output receiving the open file descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when removed, or an error
 */
[[nodiscard]] ExecStatus fs_open_existing_inplace(
    Arena* scratch,
    ByteSlice path,
    bool write_only,
    i32* out_descriptor
) {
    assert(scratch != nullptr);
    assert(out_descriptor != nullptr);
    const char* cpath = nullptr;
    ExecStatus status = arena_push_cstr(scratch, path, &cpath);
    if (status != STATUS_OK) {
        return status;
    }
    i32 flags = O_RDWR;
    if (write_only) {
        flags = O_WRONLY;
    }
    i32 descriptor = static_cast(i32, open(cpath, flags | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW));
    if (descriptor < 0) {
        if (errno == ELOOP) {
            return STATUS_ERR_INVALID;
        }
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    struct stat metadata = { 0 };
    if (fstat(static_cast(int, descriptor), &metadata) != 0) {
        fs_close(descriptor);
        return STATUS_ERR_IO;
    }
    if (!S_ISREG(metadata.st_mode)) {
        fs_close(descriptor);
        return STATUS_ERR_INVALID;
    }
    *out_descriptor = descriptor;
    return STATUS_OK;
}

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
) {
    assert(scratch != nullptr);
    static_cast(void, scratch);
    assert(out_temp_path != nullptr);
    assert(out_descriptor != nullptr);
    if (out_perm_denied != nullptr) {
        *out_perm_denied = false;
    }
    ByteSlice parent = slice_empty();
    ByteSlice base = slice_empty();
    split_parent_and_base(target_path, &parent, &base);
    static_cast(void, base);
    ExecStatus st = join_dir_base_buf(out_temp_path, parent, slice_from_cstr(".novus-tmp-XXXXXX"));
    if (st != STATUS_OK) {
        return st;
    }
    u8 nul = 0;
    st = byte_buffer_append(out_temp_path, slice_from_parts(&nul, 1));
    if (st != STATUS_OK) {
        return st;
    }
    i32 descriptor =
        static_cast(i32, mkstemp(reinterpret_cast(char*, byte_buffer_mutable_data(out_temp_path))));
    if (descriptor < 0) {
        if (out_perm_denied != nullptr) {
            *out_perm_denied = errno == EACCES || errno == EPERM || errno == EROFS;
        }
        byte_buffer_clear(out_temp_path);
        return STATUS_ERR_IO;
    }
    static_cast(void, fcntl(static_cast(int, descriptor), F_SETFD, FD_CLOEXEC));
    st = byte_buffer_resize(out_temp_path, byte_buffer_length(out_temp_path) - 1U);
    if (st != STATUS_OK) {
        fs_close(descriptor);
        return st;
    }
    *out_descriptor = descriptor;
    return STATUS_OK;
}

/**
 * write every byte in data to descriptor, retrying on EINTR.
 *
 * @param descriptor open writable file descriptor
 * @param data byte slice to write; pointer must be non-null when length is nonzero
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on write failure or zero write
 */
[[nodiscard]] ExecStatus fs_write_all(i32 descriptor, ByteSlice data) {
    if (data.len == 0) {
        return STATUS_OK;
    }
    assert(data.ptr != nullptr);
    u64 written = 0;
    while (written < data.len) {
        u64 rem = min_u64(data.len - written, static_cast(u64, SIZE_MAX));
        i64 n = static_cast(
            i64, write(static_cast(int, descriptor), data.ptr + written, static_cast(usize, rem))
        );
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            return STATUS_ERR_IO;
        }
        written += static_cast(u64, n);
    }
    return STATUS_OK;
}

/**
 * restore permission bits cleared by a write to an open file.
 *
 * @param descriptor open file descriptor
 * @param mode permission and special bits to restore
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on failure
 */
[[nodiscard]] ExecStatus fs_set_mode(i32 descriptor, u32 mode) {
    struct stat metadata = { 0 };
    if (fstat(static_cast(int, descriptor), &metadata) != 0) {
        return STATUS_ERR_IO;
    }
    if ((static_cast(u32, metadata.st_mode) & 07777U) == (mode & 07777U)) {
        return STATUS_OK;
    }
    if (fchmod(static_cast(int, descriptor), static_cast(mode_t, mode & 07777U)) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * truncate or extend an open file to exact byte size, retrying on EINTR.
 *
 * @param descriptor open writable file descriptor
 * @param size desired byte length, must fit in int64_t
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW if size exceeds INT64_MAX,
 * or STATUS_ERR_IO on ftruncate failure
 */
[[nodiscard]] ExecStatus fs_truncate(i32 descriptor, u64 size) {
    if (size > static_cast(u64, INT64_MAX)) {
        return STATUS_ERR_OVERFLOW;
    }
    while (ftruncate(static_cast(int, descriptor), static_cast(off_t, size)) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * flush data and metadata for an open file descriptor to durable storage, retrying on EINTR.
 *
 * @param descriptor open file descriptor to synchronize
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on fsync failure
 */
[[nodiscard]] ExecStatus fs_sync_fd(i32 descriptor) {
    while (fsync(static_cast(int, descriptor)) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * synchronize the parent directory of target_path to make directory entry updates durable.
 *
 * reports unsupported and failed directory sync operations to the caller.
 *
 * @param scratch non-null arena used for temporary directory path null-termination
 * @param target_path file path whose parent directory should be synced
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on open or fsync failure
 */
[[nodiscard]] ExecStatus fs_sync_parent(Arena* scratch, ByteSlice target_path) {
    assert(scratch != nullptr);
    ByteSlice parent = slice_empty();
    ByteSlice base = slice_empty();
    split_parent_and_base(target_path, &parent, &base);
    static_cast(void, base);
    const char* dir_cstr = nullptr;
    ExecStatus st = arena_push_cstr(scratch, parent, &dir_cstr);
    if (st != STATUS_OK) {
        return st;
    }
    i32 dir_fd = static_cast(i32, open(dir_cstr, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir_fd < 0) {
        return STATUS_ERR_IO;
    }
    ExecStatus res = STATUS_OK;
    while (fsync(static_cast(int, dir_fd)) != 0) {
        if (errno == EINTR) {
            continue;
        }
        res = STATUS_ERR_IO;
        break;
    }
    close(static_cast(int, dir_fd));
    return res;
}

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
) {
    assert(file_stat != nullptr);
    assert(out_owner_ok != nullptr);
    *out_owner_ok = true;
    if (fchown(
            static_cast(int, descriptor), static_cast(uid_t, file_stat->uid),
            static_cast(gid_t, file_stat->gid)
        )
        != 0) {
        if (errno == EPERM || errno == EACCES) {
            *out_owner_ok = false;
            return STATUS_OK;
        }
        return STATUS_ERR_IO;
    }
    if (fchmod(static_cast(int, descriptor), static_cast(mode_t, file_stat->mode & 07777U)) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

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
) {
    assert(scratch != nullptr);
    const char* src_c = nullptr;
    const char* dst_c = nullptr;
    ExecStatus st = arena_push_cstr(scratch, source_path, &src_c);
    if (st != STATUS_OK) {
        return st;
    }
    st = arena_push_cstr(scratch, dest_path, &dst_c);
    if (st != STATUS_OK) {
        return st;
    }
    if (rename(src_c, dst_c) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * remove a directory entry pointing to a file or symlink.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path path to unlink
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing, or
 * STATUS_ERR_IO on other unlink failures
 */
[[nodiscard]] ExecStatus fs_unlink(Arena* scratch, ByteSlice path) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    if (unlink(cpath) != 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * close a file descriptor when nonnegative.
 *
 * @param descriptor file descriptor to close, or negative for a no-op
 */
void fs_close(i32 descriptor) {
    if (descriptor >= 0) {
        close(static_cast(int, descriptor));
    }
}

/**
 * read the current monotonic clock timestamp in nanoseconds.
 *
 * @return elapsed monotonic nanoseconds, or zero if clock_gettime fails
 */
[[nodiscard]] u64 fs_monotonic_ns(void) {
    struct timespec ts = { 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast(u64, ts.tv_sec) * 1000000000ULL + static_cast(u64, ts.tv_nsec);
}

/**
 * create a unique temporary directory under /tmp for testing.
 *
 * @param scratch non-null arena parameter retained for signature consistency
 * @param out_dir_path non-null buffer receiving the created directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO when mkdtemp fails
 */
[[nodiscard]] ExecStatus fs_temp_dir(Arena* scratch, ByteBuffer* out_dir_path) {
    assert(scratch != nullptr);
    assert(out_dir_path != nullptr);
    static_cast(void, scratch);
    const char* tmpl = "/tmp/novus-test-XXXXXX";
    byte_buffer_clear(out_dir_path);
    u64 tmpl_len = static_cast(u64, strlen(tmpl));
    ExecStatus st = byte_buffer_append(
        out_dir_path, slice_from_parts(reinterpret_cast(const u8*, tmpl), tmpl_len + 1ULL)
    );
    if (st != STATUS_OK) {
        return st;
    }
    if (mkdtemp(reinterpret_cast(char*, byte_buffer_mutable_data(out_dir_path))) == nullptr) {
        byte_buffer_clear(out_dir_path);
        return STATUS_ERR_IO;
    }
    return byte_buffer_resize(out_dir_path, tmpl_len);
}

/**
 * remove an empty directory.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path path to the empty directory to remove
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on rmdir failure
 */
[[nodiscard]] ExecStatus fs_remove_dir(Arena* scratch, ByteSlice dir_path) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, dir_path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    if (rmdir(cpath) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * create a symbolic link at link_path pointing to target.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param target link destination text
 * @param link_path path of the symbolic link to create
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on symlink failure
 */
[[nodiscard]] ExecStatus fs_create_symlink(Arena* scratch, ByteSlice target, ByteSlice link_path) {
    assert(scratch != nullptr);
    const char* target_c = nullptr;
    const char* link_c = nullptr;
    ExecStatus st = arena_push_cstr(scratch, target, &target_c);
    if (st != STATUS_OK) {
        return st;
    }
    st = arena_push_cstr(scratch, link_path, &link_c);
    if (st != STATUS_OK) {
        return st;
    }
    if (symlink(target_c, link_c) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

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
) {
    assert(scratch != nullptr);
    const char* ex_c = nullptr;
    const char* ln_c = nullptr;
    ExecStatus st = arena_push_cstr(scratch, existing_path, &ex_c);
    if (st != STATUS_OK) {
        return st;
    }
    st = arena_push_cstr(scratch, link_path, &ln_c);
    if (st != STATUS_OK) {
        return st;
    }
    if (link(ex_c, ln_c) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * update permission bits of path masked to 07777.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path target filesystem path
 * @param mode permission bits to apply
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on chmod failure
 */
[[nodiscard]] ExecStatus fs_chmod_path(Arena* scratch, ByteSlice path, u32 mode) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    if (chmod(cpath, static_cast(mode_t, mode & 07777U)) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * report whether the process effective user id is root.
 *
 * @return true when geteuid returns zero
 */
[[nodiscard]] bool fs_is_root(void) {
    return geteuid() == 0;
}

/**
 * read up to max_bytes from an open file descriptor into out_data.
 *
 * @param descriptor open readable file descriptor.
 * @param max_bytes maximum number of bytes to append into out_data.
 * @param out_data non-null destination buffer receiving the bytes read.
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM, or STATUS_ERR_IO.
 */
[[nodiscard]] static ExecStatus read_fd_bounded(
    i32 descriptor,
    u64 max_bytes,
    ByteBuffer* out_data
) {
    u8 buf[8192];
    u64 total = 0U;
    while (total < max_bytes) {
        u64 chunk = min_u64(max_bytes - total, static_cast(u64, sizeof(buf)));
        i64 got =
            static_cast(i64, read(static_cast(int, descriptor), buf, static_cast(usize, chunk)));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (got == 0) {
            break;
        }
        TRY(byte_buffer_append(out_data, slice_from_parts(buf, static_cast(u64, got))));
        total += static_cast(u64, got);
    }
    return STATUS_OK;
}

/**
 * open a regular file, verify its type, and read up to max_bytes into out_data.
 *
 * the open never blocks, so a pipe with no writer is rejected by the type check instead of
 * stalling the caller.
 *
 * @param scratch non-null arena used for temporary path null-termination.
 * @param path non-empty path to the regular file.
 * @param max_bytes maximum number of bytes to read, or UINT64_MAX for the entire file.
 * @param out_data non-null buffer cleared and populated with file contents.
 * @return execution status; STATUS_OK on success or a path, metadata, allocation, or I/O error.
 */
[[nodiscard]] static ExecStatus read_file_impl(
    Arena* scratch,
    ByteSlice path,
    u64 max_bytes,
    ByteBuffer* out_data
) {
    assert(scratch != nullptr);
    assert(out_data != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    ArenaMark mark = arena_mark(scratch);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        arena_rewind(scratch, mark);
        return st;
    }
    i32 fd = static_cast(i32, open(cpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    arena_rewind(scratch, mark);
    if (fd < 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    struct stat sb = { 0 };
    if (fstat(static_cast(int, fd), &sb) != 0) {
        fs_close(fd);
        return STATUS_ERR_IO;
    }
    if (!S_ISREG(sb.st_mode)) {
        fs_close(fd);
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out_data);
    if (sb.st_size > 0) {
        u64 hint = min_u64(static_cast(u64, sb.st_size), max_bytes);
        st = byte_buffer_reserve(out_data, hint);
        if (st != STATUS_OK) {
            fs_close(fd);
            return st;
        }
    }
    st = read_fd_bounded(fd, max_bytes, out_data);
    fs_close(fd);
    return st;
}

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
[[nodiscard]] ExecStatus fs_read_file(Arena* scratch, ByteSlice path, ByteBuffer* out_data) {
    return read_file_impl(scratch, path, UINT64_MAX, out_data);
}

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
) {
    return read_file_impl(scratch, path, max_bytes, out_data);
}

/**
 * compute the default rc configuration file path from XDG_CONFIG_HOME or HOME.
 *
 * @param out_path non-null buffer receiving the resolved path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_rc_path(ByteBuffer* out_path) {
    assert(out_path != nullptr);
    byte_buffer_clear(out_path);
    const char* xdg = getenv("XDG_CONFIG_HOME");
    if (xdg != nullptr && xdg[0] != '\0') {
        return join_dir_base_buf(out_path, slice_from_cstr(xdg), slice_from_cstr("novus/rc"));
    }
    const char* home = getenv("HOME");
    if (home == nullptr || home[0] == '\0') {
        return STATUS_ERR_NOT_FOUND;
    }
    return join_dir_base_buf(out_path, slice_from_cstr(home), slice_from_cstr(".config/novus/rc"));
}

/**
 * compute the default languages.toml path from XDG_CONFIG_HOME or HOME.
 *
 * @param out_path non-null buffer receiving the resolved path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_languages_path(ByteBuffer* out_path) {
    assert(out_path != nullptr);
    byte_buffer_clear(out_path);
    const char* xdg = getenv("XDG_CONFIG_HOME");
    if (xdg != nullptr && xdg[0] != '\0') {
        return join_dir_base_buf(
            out_path, slice_from_cstr(xdg), slice_from_cstr("novus/languages.toml")
        );
    }
    const char* home = getenv("HOME");
    if (home == nullptr || home[0] == '\0') {
        return STATUS_ERR_NOT_FOUND;
    }
    return join_dir_base_buf(
        out_path, slice_from_cstr(home), slice_from_cstr(".config/novus/languages.toml")
    );
}

/**
 * compute the configuration directory with a trailing slash from XDG_CONFIG_HOME or HOME.
 *
 * @param out_dir non-null buffer receiving the config directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when neither environment
 * variable is set, or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus fs_config_dir(ByteBuffer* out_dir) {
    assert(out_dir != nullptr);
    ExecStatus st = fs_rc_path(out_dir);
    if (st != STATUS_OK) {
        return st;
    }
    u64 len = byte_buffer_length(out_dir);
    assert(len >= 2);
    return byte_buffer_resize(out_dir, len - 2);
}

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
[[nodiscard]] ExecStatus fs_expand_home(ByteSlice path, ByteBuffer* out_path) {
    assert(out_path != nullptr);
    byte_buffer_clear(out_path);
    bool tilde = path.len > 0 && path.ptr[0] == '~' && (path.len == 1 || path.ptr[1] == '/');
    if (!tilde) {
        return byte_buffer_append(out_path, path);
    }
    const char* home = getenv("HOME");
    if (home == nullptr || home[0] == '\0') {
        return STATUS_ERR_NOT_FOUND;
    }
    ExecStatus st = byte_buffer_append(out_path, slice_from_cstr(home));
    if (st != STATUS_OK) {
        return st;
    }
    return byte_buffer_append(out_path, slice_drop(path, 1U));
}

/**
 * compare two directory entries lexicographically by their packed name bytes.
 *
 * @param names contiguous buffer holding packed entry names
 * @param left first directory entry record
 * @param right second directory entry record
 * @return negative if left precedes right, zero if equal, positive otherwise
 */
static i32 cmp_dir_entry(const u8* names, FsDirEntry left, FsDirEntry right) {
    u32 min_len = min_u32(left.name_len, right.name_len);
    for (u32 i = 0; i < min_len; i += 1U) {
        u8 ca = names[left.name_off + i];
        u8 cb = names[right.name_off + i];
        if (ca != cb) {
            if (ca < cb) {
                return -1;
            }
            return 1;
        }
    }
    if (left.name_len == right.name_len) {
        return 0;
    }
    if (left.name_len < right.name_len) {
        return -1;
    }
    return 1;
}

/**
 * restore the max-heap property rooted at start within entries[0..end).
 *
 * @param names contiguous buffer holding packed entry names
 * @param entries mutable array of directory entries
 * @param start root index to sift down
 * @param end exclusive upper index bound of the heap
 */
static void sift_down_dir_entry(const u8* names, FsDirEntry* entries, u64 start, u64 end) {
    u64 root = start;
    while (root * 2U + 1U < end) {
        u64 child = root * 2U + 1U;
        if (child + 1U < end && cmp_dir_entry(names, entries[child], entries[child + 1U]) < 0) {
            child += 1U;
        }
        if (cmp_dir_entry(names, entries[root], entries[child]) >= 0) {
            return;
        }
        FsDirEntry tmp = entries[root];
        entries[root] = entries[child];
        entries[child] = tmp;
        root = child;
    }
}

/**
 * sort directory entries in place in lexicographical name order using heapsort.
 *
 * @param names contiguous buffer holding packed entry names
 * @param entries mutable array of directory entries
 * @param count number of entries to sort
 */
static void sort_dir_entries(const u8* names, FsDirEntry* entries, u64 count) {
    if (count < 2U) {
        return;
    }
    for (u64 start = count / 2U; start > 0; start -= 1U) {
        sift_down_dir_entry(names, entries, start - 1U, count);
    }
    for (u64 end = count; end > 1U; end -= 1U) {
        FsDirEntry tmp = entries[0];
        entries[0] = entries[end - 1U];
        entries[end - 1U] = tmp;
        sift_down_dir_entry(names, entries, 0, end - 1U);
    }
}

/**
 * open a directory stream for dir_path using a temporary null-terminated copy.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path non-empty directory path slice
 * @param out_dir non-null output receiving the opened DIR handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_NOT_FOUND when missing,
 * STATUS_ERR_INVALID when not a directory, or STATUS_ERR_IO on other failures
 */
static ExecStatus open_dir_stream(Arena* scratch, ByteSlice dir_path, DIR** out_dir) {
    ArenaMark mark = arena_mark(scratch);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, dir_path, &cpath);
    if (st != STATUS_OK) {
        arena_rewind(scratch, mark);
        return st;
    }
    DIR* dir = opendir(cpath);
    arena_rewind(scratch, mark);
    if (dir == nullptr) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        if (errno == ENOTDIR) {
            return STATUS_ERR_INVALID;
        }
        return STATUS_ERR_IO;
    }
    *out_dir = dir;
    return STATUS_OK;
}

/**
 * report whether a directory entry resolves to a directory, falling back to fstatat when needed.
 *
 * @param stream non-null open directory stream
 * @param ent non-null entry returned by readdir
 * @return true when the entry is a directory or a symlink targeting a directory
 */
static bool entry_is_dir(DIR* stream, const struct dirent* ent) {
#ifdef DT_DIR
    if (ent->d_type == DT_DIR) {
        return true;
    }
    if (ent->d_type != DT_UNKNOWN && ent->d_type != DT_LNK) {
        return false;
    }
#endif
    struct stat sb = { 0 };
    return fstatat(dirfd(stream), ent->d_name, &sb, 0) == 0 && S_ISDIR(sb.st_mode);
}

/**
 * pack one directory entry name and metadata record into the output buffers.
 *
 * @param stream non-null open directory stream
 * @param ent non-null entry returned by readdir
 * @param out_names non-null buffer accumulating entry names
 * @param out_entries non-null buffer accumulating FsDirEntry records
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
static ExecStatus append_dir_entry(
    DIR* stream,
    const struct dirent* ent,
    ByteBuffer* out_names,
    ByteBuffer* out_entries
) {
    u64 name_len = static_cast(u64, strlen(ent->d_name));
    u64 cur_len = byte_buffer_length(out_names);
    if (name_len > UINT32_MAX || cur_len > static_cast(u64, UINT32_MAX) - name_len) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 name_off = u32_from_u64(cur_len);
    ExecStatus st = byte_buffer_append(
        out_names, slice_from_parts(reinterpret_cast(const u8*, ent->d_name), name_len)
    );
    if (st != STATUS_OK) {
        return st;
    }
    FsDirEntry rec = {
        .name_off = name_off,
        .name_len = u32_from_u64(name_len),
        .is_dir = entry_is_dir(stream, ent),
    };
    return byte_buffer_append(
        out_entries, slice_from_parts(reinterpret_cast(const u8*, &rec), sizeof(rec))
    );
}

/**
 * list up to max_entries entries of dir_path, sorted lexicographically by name.
 *
 * the limit applies to the entries read from the opened directory. names are packed and both
 * outputs are cleared on error, as with the unbounded listing.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path non-empty directory path to enumerate
 * @param max_entries largest accepted number of entries
 * @param out_names non-null buffer receiving packed entry name bytes
 * @param out_entries non-null buffer receiving sorted FsDirEntry records
 * @return the statuses of the unbounded listing, or STATUS_ERR_OVERFLOW past the limit
 */
[[nodiscard]] ExecStatus fs_list_bounded(
    Arena* scratch,
    ByteSlice dir_path,
    u32 max_entries,
    ByteBuffer* out_names,
    ByteBuffer* out_entries
) {
    assert(scratch != nullptr);
    assert(out_names != nullptr);
    assert(out_entries != nullptr);
    byte_buffer_clear(out_names);
    byte_buffer_clear(out_entries);
    if (dir_path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    DIR* dir = nullptr;
    ExecStatus st = open_dir_stream(scratch, dir_path, &dir);
    if (st != STATUS_OK) {
        return st;
    }
    u32 seen = 0U;
    while (st == STATUS_OK) {
        errno = 0;
        struct dirent* ent = readdir(dir);
        if (ent == nullptr) {
            if (errno != 0) {
                st = STATUS_ERR_IO;
            }
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (seen == max_entries) {
            st = STATUS_ERR_OVERFLOW;
            break;
        }
        seen += 1U;
        st = append_dir_entry(dir, ent, out_names, out_entries);
    }
    closedir(dir);
    if (st != STATUS_OK) {
        byte_buffer_clear(out_names);
        byte_buffer_clear(out_entries);
        return st;
    }
    u64 count = byte_buffer_length(out_entries) / static_cast(u64, sizeof(FsDirEntry));
    FsDirEntry* entry_ptr = reinterpret_cast(
        FsDirEntry*, reinterpret_cast(void*, byte_buffer_mutable_data(out_entries))
    );
    sort_dir_entries(byte_buffer_data(out_names), entry_ptr, count);
    return STATUS_OK;
}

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
) {
    return fs_list_bounded(scratch, dir_path, UINT32_MAX, out_names, out_entries);
}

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
[[nodiscard]] ExecStatus fs_path_kind(Arena* scratch, ByteSlice path, FsKind* out_kind) {
    assert(scratch != nullptr);
    assert(out_kind != nullptr);
    *out_kind = FS_KIND_NONE;
    ArenaMark mark = arena_mark(scratch);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        arena_rewind(scratch, mark);
        return st;
    }
    struct stat sb = { 0 };
    i32 rc = static_cast(i32, lstat(cpath, &sb));
    i32 err = errno;
    arena_rewind(scratch, mark);
    if (rc != 0) {
        if (err == ENOENT || err == ENOTDIR) {
            return STATUS_OK;
        }
        return STATUS_ERR_IO;
    }
    if (S_ISREG(sb.st_mode)) {
        *out_kind = FS_KIND_FILE;
    } else if (S_ISDIR(sb.st_mode)) {
        *out_kind = FS_KIND_DIR;
    } else if (S_ISLNK(sb.st_mode)) {
        *out_kind = FS_KIND_SYMLINK;
    } else {
        *out_kind = FS_KIND_OTHER;
    }
    return STATUS_OK;
}

/**
 * retrieve the current working directory with symlinks resolved and no trailing slash except root.
 *
 * @param out_path non-null buffer receiving the working directory path
 * @return execution status; STATUS_OK on success, STATUS_ERR_OOM on buffer growth failure, or
 * STATUS_ERR_IO when getcwd fails
 */
[[nodiscard]] ExecStatus fs_getcwd(ByteBuffer* out_path) {
    assert(out_path != nullptr);
    char cwd[FS_PATH_BUF_CAP] = { 0 };
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
        return STATUS_ERR_IO;
    }
    byte_buffer_clear(out_path);
    u64 len = static_cast(u64, strlen(cwd));
    while (len > 1U && cwd[len - 1U] == '/') {
        len -= 1U;
    }
    return byte_buffer_append(out_path, slice_from_parts(reinterpret_cast(const u8*, cwd), len));
}

/**
 * map errno codes from exclusive file or directory creation to execution statuses.
 *
 * @param error_code POSIX errno value
 * @return execution status; STATUS_ERR_CONFLICT for EEXIST, STATUS_ERR_NOT_FOUND for ENOENT or
 * ENOTDIR, or STATUS_ERR_IO otherwise
 */
static ExecStatus create_status(i32 error_code) {
    switch (error_code) {
    case EEXIST:
        return STATUS_ERR_CONFLICT;
    case ENOENT:
    case ENOTDIR:
        return STATUS_ERR_NOT_FOUND;
    default:
        return STATUS_ERR_IO;
    }
}

/**
 * create a directory at path with the requested permission mode.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path directory path to create
 * @param mode permission bits passed to mkdir
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when the path exists,
 * STATUS_ERR_NOT_FOUND when a parent directory is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_mkdir(Arena* scratch, ByteSlice path, u32 mode) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    if (mkdir(cpath, static_cast(mode_t, mode)) != 0) {
        return create_status(static_cast(i32, errno));
    }
    return STATUS_OK;
}

/**
 * create a new empty regular file exclusively at path with the requested permission mode.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param path file path to create
 * @param mode permission bits passed to open
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when the path exists,
 * STATUS_ERR_NOT_FOUND when a parent directory is missing, or STATUS_ERR_IO on other failures
 */
[[nodiscard]] ExecStatus fs_create_file(Arena* scratch, ByteSlice path, u32 mode) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    i32 fd = static_cast(
        i32, open(cpath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, static_cast(mode_t, mode))
    );
    if (fd < 0) {
        return create_status(static_cast(i32, errno));
    }
    fs_close(fd);
    return STATUS_OK;
}

/**
 * move source_path to dest_path without replacing an existing destination entry.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not already exist
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT when dest_path is occupied,
 * STATUS_ERR_NOT_FOUND when source_path is missing, or STATUS_ERR_IO when safe publication fails
 */
[[nodiscard]] ExecStatus fs_rename(Arena* scratch, ByteSlice source_path, ByteSlice dest_path) {
    return fs_rename_hook(scratch, source_path, dest_path, nullptr, nullptr);
}

/**
 * preserve case-only moves when both names resolve to the same directory entry.
 *
 * @param source null-terminated source name
 * @param destination null-terminated destination name
 * @return success when the rename completed, conflict when names differ, or I/O failure
 */
static ExecStatus rename_same_entry(const char* source, const char* destination) {
    const unsigned char* left = reinterpret_cast(const unsigned char*, source);
    const unsigned char* right = reinterpret_cast(const unsigned char*, destination);
    while (*left != 0 && *right != 0) {
        u8 a = *left++;
        u8 b = *right++;
        if (a >= 'A' && a <= 'Z') {
            a += 'a' - 'A';
        }
        if (b >= 'A' && b <= 'Z') {
            b += 'a' - 'A';
        }
        if (a != b) {
            return STATUS_ERR_CONFLICT;
        }
    }
    if (*left != *right) {
        return STATUS_ERR_CONFLICT;
    }
    struct stat source_stat = { 0 };
    struct stat destination_stat = { 0 };
    if (lstat(source, &source_stat) != 0 || lstat(destination, &destination_stat) != 0) {
        return STATUS_ERR_CONFLICT;
    }
    if (source_stat.st_dev != destination_stat.st_dev) {
        return STATUS_ERR_CONFLICT;
    }
    if (source_stat.st_ino != destination_stat.st_ino) {
        return STATUS_ERR_CONFLICT;
    }
    if (source_stat.st_nlink > 1 && !S_ISDIR(source_stat.st_mode)) {
        return STATUS_ERR_CONFLICT;
    }
    if (rename(source, destination) == 0) {
        return STATUS_OK;
    }
    return STATUS_ERR_IO;
}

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
) {
    assert(scratch != nullptr);
    const char* src_c = nullptr;
    const char* dst_c = nullptr;
    TRY(arena_push_cstr(scratch, source_path, &src_c));
    TRY(arena_push_cstr(scratch, dest_path, &dst_c));
    struct stat destination_stat = { 0 };
    if (lstat(dst_c, &destination_stat) == 0) {
        return rename_same_entry(src_c, dst_c);
    }
    if (errno != ENOENT) {
        return STATUS_ERR_IO;
    }
    if (hook != nullptr) {
        hook(context);
    }
#if defined(__linux__) && defined(SYS_renameat2)
    if (syscall(SYS_renameat2, AT_FDCWD, src_c, AT_FDCWD, dst_c, 1U) == 0) {
        return STATUS_OK;
    }
    if (errno == EEXIST || errno == ENOTEMPTY) {
        return STATUS_ERR_CONFLICT;
    }
    bool unsupported = errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP;
    if (!unsupported) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
#endif
    if (rename(src_c, dst_c) == 0) {
        return STATUS_OK;
    }
    if (errno == ENOENT) {
        return STATUS_ERR_NOT_FOUND;
    }
    return STATUS_ERR_IO;
}

/**
 * publish source_path only when dest_path has no directory entry.
 *
 * uses atomic no-replace rename where available and an exclusive hard-link fallback for files.
 * this is for publishing Novus temporary files, not moving user files.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param source_path existing source path
 * @param dest_path destination path that must not exist
 * @return execution status; STATUS_OK on publication, STATUS_ERR_CONFLICT when occupied, or
 * STATUS_ERR_NOT_FOUND when a source or parent is missing, STATUS_ERR_UNSUPPORTED when no safe
 * operation is available, or STATUS_ERR_IO on failure
 */
[[nodiscard]] ExecStatus fs_publish_noreplace(
    Arena* scratch,
    ByteSlice source_path,
    ByteSlice dest_path
) {
    return fs_publish_hook(scratch, source_path, dest_path, nullptr, nullptr);
}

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
) {
    assert(scratch != nullptr);
    const char* src_c = nullptr;
    const char* dst_c = nullptr;
    ExecStatus st = arena_push_cstr(scratch, source_path, &src_c);
    if (st != STATUS_OK) {
        return st;
    }
    st = arena_push_cstr(scratch, dest_path, &dst_c);
    if (st != STATUS_OK) {
        return st;
    }
    if (hook != nullptr) {
        hook(context);
    }
#if defined(__linux__) && defined(SYS_renameat2)
    if (syscall(SYS_renameat2, AT_FDCWD, src_c, AT_FDCWD, dst_c, 1U) == 0) {
        return STATUS_OK;
    }
    if (errno == EEXIST || errno == ENOTEMPTY) {
        return STATUS_ERR_CONFLICT;
    }
    bool unsupported = errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP;
    if (!unsupported) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
#endif
    struct stat source_stat = { 0 };
    if (lstat(src_c, &source_stat) != 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    if (S_ISREG(source_stat.st_mode) || S_ISLNK(source_stat.st_mode)) {
        if (linkat(AT_FDCWD, src_c, AT_FDCWD, dst_c, 0) != 0) {
            if (errno == EEXIST) {
                return STATUS_ERR_CONFLICT;
            }
            if (errno == ENOENT) {
                return STATUS_ERR_NOT_FOUND;
            }
            bool link_unsupported = errno == EOPNOTSUPP || errno == ENOSYS || errno == EPERM;
            if (link_unsupported) {
                return STATUS_ERR_UNSUPPORTED;
            }
            return STATUS_ERR_IO;
        }
        return STATUS_OK;
    }
    return STATUS_ERR_UNSUPPORTED;
}

/**
 * remove an empty directory at dir_path.
 *
 * @param scratch non-null arena used for temporary path null-termination
 * @param dir_path path to the empty directory to remove
 * @return execution status; STATUS_OK on success, or STATUS_ERR_IO on rmdir failure
 */
[[nodiscard]] ExecStatus fs_rmdir(Arena* scratch, ByteSlice dir_path) {
    return fs_remove_dir(scratch, dir_path);
}
