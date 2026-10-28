#include "core/fs.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__linux__) || defined(__APPLE__)
#include <sys/xattr.h>
#endif
#include <time.h>
#include <unistd.h>

#ifdef PATH_MAX
constexpr uint64_t FS_PATH_BUF_CAP = (uint64_t)PATH_MAX;
#else
constexpr uint64_t FS_PATH_BUF_CAP = 4096;
#endif

constexpr uint32_t FS_MAX_SYMLINK_HOPS = 32;

static bool path_has_xattr(const char* cpath) {
#if defined(__linux__)
    int64_t n = (int64_t)listxattr(cpath, nullptr, 0);
    return n > 0;
#elif defined(__APPLE__)
    int64_t n = (int64_t)listxattr(cpath, nullptr, 0, 0);
    return n > 0;
#else
    (void)cpath;
    return false;
#endif
}

static void split_parent_and_base(
    ByteSlice path,
    ByteSlice* out_parent,
    ByteSlice* out_base
) {
    uint64_t last_slash = UINT64_MAX;
    for (uint64_t i = path.len; i > 0; i -= 1) {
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

static ExecStatus set_heap_cstr(HeapBuf* out, const char* cstr) {
    uint64_t len = (uint64_t)strlen(cstr);
    out->len = 0;
    return heap_buf_append(out, cstr, len);
}

static ExecStatus join_dir_and_base(
    HeapBuf* out,
    ByteSlice dir,
    ByteSlice base
) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, dir.ptr, dir.len);
    if (st != STATUS_OK) {
        return st;
    }
    if (dir.len > 0 && dir.ptr[dir.len - 1] != '/') {
        uint8_t slash = '/';
        st = heap_buf_append(out, &slash, 1);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return heap_buf_append(out, base.ptr, base.len);
}

[[nodiscard]] ExecStatus fs_stat_path(Arena* scratch, ByteSlice path, FileStat* out_stat) {
    assert(scratch != nullptr);
    assert(out_stat != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    struct stat sb = { 0 };
    if (stat(cpath, &sb) != 0) {
        if (errno == ENOENT) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    *out_stat = (FileStat){
        .dev = (uint64_t)sb.st_dev,
        .ino = (uint64_t)sb.st_ino,
        .size = sb.st_size >= 0 ? (uint64_t)sb.st_size : 0,
#if defined(__APPLE__)
        .mtime_sec = (int64_t)sb.st_mtimespec.tv_sec,
        .mtime_nsec = (int64_t)sb.st_mtimespec.tv_nsec,
#else
        .mtime_sec = (int64_t)sb.st_mtim.tv_sec,
        .mtime_nsec = (int64_t)sb.st_mtim.tv_nsec,
#endif
        .nlink = (uint64_t)sb.st_nlink,
        .mode = (uint32_t)sb.st_mode,
        .uid = (uint32_t)sb.st_uid,
        .gid = (uint32_t)sb.st_gid,
        .is_reg = S_ISREG(sb.st_mode),
        .has_xattr = S_ISREG(sb.st_mode) ? path_has_xattr(cpath) : false,
    };
    return STATUS_OK;
}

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

static ExecStatus push_component(HeapBuf* out, ByteSlice comp) {
    if (comp.len == 0 || (comp.len == 1 && comp.ptr[0] == '.')) {
        return STATUS_OK;
    }
    if (comp.len == 2 && comp.ptr[0] == '.' && comp.ptr[1] == '.') {
        while (out->len > 1 && out->data[out->len - 1] != '/') {
            out->len -= 1;
        }
        if (out->len > 1) {
            out->len -= 1;
        }
        return STATUS_OK;
    }
    if (out->len == 0 || out->data[out->len - 1] != '/') {
        uint8_t slash = '/';
        ExecStatus st = heap_buf_append(out, &slash, 1);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return heap_buf_append(out, comp.ptr, comp.len);
}

[[nodiscard]] ExecStatus fs_resolve_target_path(
    Arena* scratch,
    ByteSlice path,
    HeapBuf* out_real_path
) {
    assert(scratch != nullptr);
    assert(out_real_path != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }

    HeapBuf rem = { 0 };
    HeapBuf next_rem = { 0 };
    heap_buf_init(&rem);
    heap_buf_init(&next_rem);
    out_real_path->len = 0;

    ExecStatus st = STATUS_OK;
    if (path.ptr[0] == '/') {
        uint8_t slash = '/';
        st = heap_buf_append(out_real_path, &slash, 1);
        if (st == STATUS_OK) {
            st = heap_buf_append(&rem, path.ptr + 1, path.len - 1);
        }
    } else {
        char cwd[FS_PATH_BUF_CAP] = { 0 };
        if (getcwd(cwd, sizeof(cwd)) == nullptr) {
            st = STATUS_ERR_IO;
        } else {
            st = set_heap_cstr(out_real_path, cwd);
            if (st == STATUS_OK) {
                st = heap_buf_append(&rem, path.ptr, path.len);
            }
        }
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }

    uint64_t pos = 0;
    uint32_t hops = 0;
    while (pos < rem.len) {
        while (pos < rem.len && rem.data[pos] == '/') {
            pos += 1;
        }
        if (pos >= rem.len) {
            break;
        }
        uint64_t end = pos;
        while (end < rem.len && rem.data[end] != '/') {
            end += 1;
        }
        ByteSlice comp = slice_from_parts(rem.data + pos, end - pos);
        pos = end;

        uint64_t saved_len = out_real_path->len;
        st = push_component(out_real_path, comp);
        if (st != STATUS_OK) {
            goto cleanup;
        }
        if (out_real_path->len == saved_len) {
            continue;
        }

        ArenaMark mark = arena_mark(scratch);
        const char* cur_c = nullptr;
        st = arena_push_cstr(
            scratch,
            slice_from_parts(out_real_path->data, out_real_path->len),
            &cur_c
        );
        if (st != STATUS_OK) {
            arena_rewind(scratch, mark);
            goto cleanup;
        }
        struct stat lsb = { 0 };
        if (lstat(cur_c, &lsb) == 0) {
            if (S_ISLNK(lsb.st_mode)) {
                if (hops >= FS_MAX_SYMLINK_HOPS) {
                    arena_rewind(scratch, mark);
                    st = STATUS_ERR_IO;
                    goto cleanup;
                }
                char link_buf[FS_PATH_BUF_CAP] = { 0 };
                int64_t rlen = (int64_t)readlink(cur_c, link_buf, sizeof(link_buf) - 1);
                arena_rewind(scratch, mark);
                if (rlen <= 0) {
                    st = STATUS_ERR_IO;
                    goto cleanup;
                }
                hops += 1;
                next_rem.len = 0;
                st = heap_buf_append(&next_rem, link_buf, (uint64_t)rlen);
                if (st == STATUS_OK && pos < rem.len) {
                    uint8_t slash = '/';
                    st = heap_buf_append(&next_rem, &slash, 1);
                    if (st == STATUS_OK) {
                        st = heap_buf_append(&next_rem, rem.data + pos, rem.len - pos);
                    }
                }
                if (st != STATUS_OK) {
                    goto cleanup;
                }
                if (link_buf[0] == '/') {
                    out_real_path->len = 1;
                    out_real_path->data[0] = '/';
                } else {
                    out_real_path->len = saved_len;
                }
                HeapBuf tmp = rem;
                rem = next_rem;
                next_rem = tmp;
                pos = 0;
            } else {
                arena_rewind(scratch, mark);
            }
        } else {
            int32_t saved_err = (int32_t)errno;
            arena_rewind(scratch, mark);
            if (saved_err == ENOENT) {
                if (pos < rem.len) {
                    bool only_trailing_slashes = true;
                    for (uint64_t j = pos; j < rem.len; j += 1) {
                        if (rem.data[j] != '/') {
                            only_trailing_slashes = false;
                            break;
                        }
                    }
                    if (!only_trailing_slashes) {
                        st = STATUS_ERR_NOT_FOUND;
                        goto cleanup;
                    }
                }
                break;
            }
            st = STATUS_ERR_IO;
            goto cleanup;
        }
    }
    st = STATUS_OK;

cleanup:
    heap_buf_destroy(&next_rem);
    heap_buf_destroy(&rem);
    return st;
}

[[nodiscard]] ExecStatus fs_open_read(Arena* scratch, ByteSlice path, int32_t* out_fd) {
    assert(scratch != nullptr);
    assert(out_fd != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    int32_t fd = (int32_t)open(cpath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? STATUS_ERR_NOT_FOUND : STATUS_ERR_IO;
    }
    *out_fd = fd;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_open_write_inplace(
    Arena* scratch,
    ByteSlice path,
    uint32_t create_mode,
    int32_t* out_fd
) {
    assert(scratch != nullptr);
    assert(out_fd != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    int32_t fd = (int32_t)open(
        cpath,
        O_WRONLY | O_CREAT | O_CLOEXEC,
        (mode_t)(create_mode & 07777U)
    );
    if (fd < 0) {
        return STATUS_ERR_IO;
    }
    *out_fd = fd;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_create_temp_sibling(
    Arena* scratch,
    ByteSlice target_path,
    HeapBuf* out_tmp_path,
    int32_t* out_fd,
    bool* out_perm_denied
) {
    assert(scratch != nullptr);
    (void)scratch;
    assert(out_tmp_path != nullptr);
    assert(out_fd != nullptr);
    if (out_perm_denied != nullptr) {
        *out_perm_denied = false;
    }
    ByteSlice parent = slice_empty();
    ByteSlice base = slice_empty();
    split_parent_and_base(target_path, &parent, &base);
    (void)base;
    ExecStatus st = join_dir_and_base(out_tmp_path, parent, slice_from_cstr(".novus-tmp-XXXXXX"));
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t nul = 0;
    st = heap_buf_append(out_tmp_path, &nul, 1);
    if (st != STATUS_OK) {
        return st;
    }
    int32_t fd = (int32_t)mkstemp((char*)out_tmp_path->data);
    if (fd < 0) {
        if (out_perm_denied != nullptr) {
            *out_perm_denied = errno == EACCES || errno == EPERM || errno == EROFS;
        }
        out_tmp_path->len = 0;
        return STATUS_ERR_IO;
    }
    (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC);
    out_tmp_path->len -= 1;
    *out_fd = fd;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_write_all(int32_t fd, ByteSlice data) {
    if (data.len == 0) {
        return STATUS_OK;
    }
    assert(data.ptr != nullptr);
    uint64_t written = 0;
    while (written < data.len) {
        uint64_t rem = min_u64(data.len - written, (uint64_t)SIZE_MAX);
        int64_t n = (int64_t)write((int)fd, data.ptr + written, (size_t)rem);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            return STATUS_ERR_IO;
        }
        written += (uint64_t)n;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_truncate(int32_t fd, uint64_t size) {
    if (size > (uint64_t)INT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    while (ftruncate((int)fd, (off_t)size) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_sync_fd(int32_t fd) {
    while (fsync((int)fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_sync_parent_dir(Arena* scratch, ByteSlice target_path) {
    assert(scratch != nullptr);
    ByteSlice parent = slice_empty();
    ByteSlice base = slice_empty();
    split_parent_and_base(target_path, &parent, &base);
    (void)base;
    const char* dir_cstr = nullptr;
    ExecStatus st = arena_push_cstr(scratch, parent, &dir_cstr);
    if (st != STATUS_OK) {
        return st;
    }
    int32_t dir_fd = (int32_t)open(dir_cstr, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        return STATUS_ERR_IO;
    }
    ExecStatus res = STATUS_OK;
    while (fsync((int)dir_fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EINVAL || errno == EBADF || errno == EROFS) {
            break;
        }
        res = STATUS_ERR_IO;
        break;
    }
    close((int)dir_fd);
    return res;
}

[[nodiscard]] ExecStatus fs_copy_metadata(
    int32_t fd,
    const FileStat* st,
    bool* out_owner_ok
) {
    assert(st != nullptr);
    assert(out_owner_ok != nullptr);
    *out_owner_ok = true;
    if (fchmod((int)fd, (mode_t)(st->mode & 07777U)) != 0) {
        return STATUS_ERR_IO;
    }
    if (fchown((int)fd, (uid_t)st->uid, (gid_t)st->gid) != 0) {
        if (errno == EPERM || errno == EACCES) {
            *out_owner_ok = false;
            return STATUS_OK;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_rename_replace(
    Arena* scratch,
    ByteSlice src_path,
    ByteSlice dst_path
) {
    assert(scratch != nullptr);
    const char* src_c = nullptr;
    const char* dst_c = nullptr;
    ExecStatus st = arena_push_cstr(scratch, src_path, &src_c);
    if (st != STATUS_OK) {
        return st;
    }
    st = arena_push_cstr(scratch, dst_path, &dst_c);
    if (st != STATUS_OK) {
        return st;
    }
    if (rename(src_c, dst_c) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus fs_unlink(Arena* scratch, ByteSlice path) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    if (unlink(cpath) != 0) {
        return errno == ENOENT ? STATUS_ERR_NOT_FOUND : STATUS_ERR_IO;
    }
    return STATUS_OK;
}

void fs_close(int32_t fd) {
    if (fd >= 0) {
        close((int)fd);
    }
}

uint64_t fs_monotonic_ns(void) {
    struct timespec ts = { 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

[[nodiscard]] ExecStatus fs_create_temp_dir(Arena* scratch, HeapBuf* out_dir_path) {
    assert(scratch != nullptr);
    assert(out_dir_path != nullptr);
    (void)scratch;
    const char* tmpl = "/tmp/novus-test-XXXXXX";
    out_dir_path->len = 0;
    ExecStatus st = heap_buf_append(out_dir_path, tmpl, (uint64_t)strlen(tmpl) + 1ULL);
    if (st != STATUS_OK) {
        return st;
    }
    if (mkdtemp((char*)out_dir_path->data) == nullptr) {
        out_dir_path->len = 0;
        return STATUS_ERR_IO;
    }
    out_dir_path->len -= 1ULL;
    return STATUS_OK;
}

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

[[nodiscard]] ExecStatus fs_create_symlink(
    Arena* scratch,
    ByteSlice target,
    ByteSlice link_path
) {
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

[[nodiscard]] ExecStatus fs_chmod_path(Arena* scratch, ByteSlice path, uint32_t mode) {
    assert(scratch != nullptr);
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    if (chmod(cpath, (mode_t)(mode & 07777U)) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

bool fs_is_euid_root(void) {
    return geteuid() == 0;
}
