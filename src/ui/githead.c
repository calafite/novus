#include "ui/githead.h"

#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>
#include <sys/stat.h>

constexpr uint32_t GIT_OBJECT_ID_MIN = 40;
constexpr uint32_t GIT_OBJECT_ID_MAX = 64;
constexpr uint64_t GIT_HEAD_FILE_MAX = 4096;

static bool is_hex(uint8_t ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

static ByteSlice trim(ByteSlice text) {
    uint64_t start = 0;
    uint64_t end = text.len;
    while (start < end && (text.ptr[start] == ' ' || text.ptr[start] == '\t')) {
        start += 1U;
    }
    while (end > start
           && (text.ptr[end - 1U] == '\n' || text.ptr[end - 1U] == '\r'
               || text.ptr[end - 1U] == ' ' || text.ptr[end - 1U] == '\t')) {
        end -= 1U;
    }
    return slice_sub(text, start, end);
}

static GitHead make_head(GitHeadKind kind, ByteSlice name) {
    GitHead head = { .kind = kind };
    uint64_t take = min_u64(name.len, GIT_NAME_CAP);
    core_memcpy(head.name, name.ptr, take);
    head.name_len = u8_from_u64(take);
    return head;
}

GitHead git_head_parse(ByteSlice text) {
    ByteSlice line = trim(text);
    uint64_t eol = line.len;
    (void)slice_find_byte(line, '\n', &eol);
    line = trim(slice_take(line, eol));
    ByteSlice ref_prefix = slice_from_cstr("ref:");
    if (slice_starts_with(line, ref_prefix)) {
        ByteSlice ref = trim(slice_drop(line, ref_prefix.len));
        ByteSlice heads = slice_from_cstr("refs/heads/");
        if (slice_starts_with(ref, heads)) {
            ref = slice_drop(ref, heads.len);
        }
        if (ref.len == 0) {
            return (GitHead){ .kind = GIT_HEAD_NONE };
        }
        return make_head(GIT_HEAD_BRANCH, ref);
    }
    if (line.len < GIT_OBJECT_ID_MIN || line.len > GIT_OBJECT_ID_MAX) {
        return (GitHead){ .kind = GIT_HEAD_NONE };
    }
    for (uint64_t i = 0; i < line.len; i += 1U) {
        if (!is_hex(line.ptr[i])) {
            return (GitHead){ .kind = GIT_HEAD_NONE };
        }
    }
    return make_head(GIT_HEAD_DETACHED, slice_take(line, GIT_DETACHED_ABBREV));
}

ByteSlice git_head_name(const GitHead* head) {
    return slice_from_parts(head->name, head->name_len);
}

static ByteSlice parent_dir(ByteSlice path) {
    uint64_t end = path.len;
    while (end > 1U && path.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    while (end > 0 && path.ptr[end - 1U] != '/') {
        end -= 1U;
    }
    while (end > 1U && path.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    return slice_take(path, end);
}

static ExecStatus join_path(HeapBuf* out, ByteSlice dir, ByteSlice name) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, dir.ptr, dir.len);
    bool needs_slash = dir.len == 0 || dir.ptr[dir.len - 1U] != '/';
    if (st == STATUS_OK && needs_slash) {
        st = heap_buf_append(out, "/", 1);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, name.ptr, name.len);
    }
    return st;
}

static ExecStatus read_head_file(Arena* scratch, ByteSlice git_dir, GitHead* out) {
    HeapBuf path = { 0 };
    HeapBuf data = { 0 };
    heap_buf_init(&path);
    heap_buf_init(&data);
    ExecStatus st = join_path(&path, git_dir, slice_from_cstr("HEAD"));
    if (st == STATUS_OK) {
        st = fs_read_file(scratch, slice_from_parts(path.data, path.len), &data);
    }
    if (st == STATUS_OK && data.len <= GIT_HEAD_FILE_MAX) {
        *out = git_head_parse(slice_from_parts(data.data, data.len));
    } else if (st != STATUS_ERR_OOM) {
        st = STATUS_OK;
    }
    heap_buf_destroy(&data);
    heap_buf_destroy(&path);
    return st;
}

static ExecStatus follow_gitdir_file(
    Arena* scratch,
    ByteSlice dot_git,
    ByteSlice container,
    GitHead* out
) {
    HeapBuf data = { 0 };
    HeapBuf target = { 0 };
    heap_buf_init(&data);
    heap_buf_init(&target);
    ExecStatus st = fs_read_file(scratch, dot_git, &data);
    if (st == STATUS_OK && data.len <= GIT_HEAD_FILE_MAX) {
        ByteSlice text = trim(slice_from_parts(data.data, data.len));
        ByteSlice prefix = slice_from_cstr("gitdir:");
        if (slice_starts_with(text, prefix)) {
            ByteSlice dir = trim(slice_drop(text, prefix.len));
            if (dir.len > 0 && dir.ptr[0] == '/') {
                st = heap_buf_append(&target, dir.ptr, dir.len);
            } else if (dir.len > 0) {
                st = join_path(&target, container, dir);
            }
            if (st == STATUS_OK && target.len > 0) {
                st = read_head_file(scratch, slice_from_parts(target.data, target.len), out);
            }
        }
    } else if (st != STATUS_ERR_OOM) {
        st = STATUS_OK;
    }
    heap_buf_destroy(&target);
    heap_buf_destroy(&data);
    return st;
}

[[nodiscard]] ExecStatus git_head_read(Arena* scratch, ByteSlice file_path, GitHead* out) {
    assert(scratch != nullptr);
    assert(out != nullptr);
    *out = (GitHead){ .kind = GIT_HEAD_NONE };
    if (file_path.len == 0) {
        return STATUS_OK;
    }
    HeapBuf real = { 0 };
    HeapBuf candidate = { 0 };
    heap_buf_init(&real);
    heap_buf_init(&candidate);
    ExecStatus st = fs_resolve_target_path(scratch, file_path, &real);
    if (st != STATUS_OK) {
        st = st == STATUS_ERR_OOM ? st : STATUS_OK;
        goto cleanup;
    }
    ByteSlice dir = parent_dir(slice_from_parts(real.data, real.len));
    for (uint64_t guard = 0; guard <= real.len; guard += 1U) {
        st = join_path(&candidate, dir, slice_from_cstr(".git"));
        if (st != STATUS_OK) {
            goto cleanup;
        }
        ByteSlice dot_git = slice_from_parts(candidate.data, candidate.len);
        FileStat info = { 0 };
        if (fs_stat_path(scratch, dot_git, &info) == STATUS_OK) {
            if (S_ISDIR((mode_t)info.mode)) {
                st = read_head_file(scratch, dot_git, out);
            } else {
                st = follow_gitdir_file(scratch, dot_git, dir, out);
            }
            goto cleanup;
        }
        ByteSlice up = parent_dir(dir);
        if (up.len == dir.len) {
            break;
        }
        dir = up;
    }

cleanup:
    heap_buf_destroy(&candidate);
    heap_buf_destroy(&real);
    return st;
}
