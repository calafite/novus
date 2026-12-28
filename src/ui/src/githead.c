/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "ui/githead.h"

#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"

#include <assert.h>
#include <sys/stat.h>

static constexpr u32 GIT_OBJECT_ID_MIN = 40U;
static constexpr u32 GIT_OBJECT_ID_MAX = 64U;
static constexpr u64 GIT_HEAD_FILE_MAX = 4096U;

/**
 * tests whether a byte is an ASCII hexadecimal digit.
 *
 * @param byte character value to classify.
 * @return true when byte lies in 0-9, a-f, or A-F.
 */
[[nodiscard]] static bool is_hex(u8 byte) {
    bool is_digit = byte >= '0' && byte <= '9';
    bool is_lower = byte >= 'a' && byte <= 'f';
    bool is_upper = byte >= 'A' && byte <= 'F';
    return is_digit || is_lower || is_upper;
}

/**
 * tests whether a byte is an ASCII space or horizontal tab.
 *
 * @param byte character value to classify.
 * @return true when byte is a space or tab.
 */
[[nodiscard]] static bool is_space_or_tab(u8 byte) {
    return byte == ' ' || byte == '\t';
}

/**
 * tests whether a byte is ASCII trailing line whitespace.
 *
 * @param byte character value to classify.
 * @return true when byte is space, tab, CR, or LF.
 */
[[nodiscard]] static bool is_trim_tail(u8 byte) {
    if (is_space_or_tab(byte)) {
        return true;
    }
    return byte == '\n' || byte == '\r';
}

/**
 * trims leading spaces/tabs and trailing spaces, tabs, CR, and LF bytes.
 *
 * @param text input slice to trim.
 * @return trimmed sub-slice.
 */
[[nodiscard]] static ByteSlice trim_whitespace(ByteSlice text) {
    u64 start = 0U;
    u64 end = text.len;
    while (start < end && is_space_or_tab(text.ptr[start])) {
        start += 1U;
    }
    while (end > start && is_trim_tail(text.ptr[end - 1U])) {
        end -= 1U;
    }
    return slice_sub(text, start, end);
}

/**
 * constructs a GitHead value copying at most GIT_NAME_CAP bytes from name.
 *
 * @param kind resolved HEAD category.
 * @param name branch name or detached identifier slice.
 * @return populated GitHead record.
 */
[[nodiscard]] static GitHead make_head(GitHeadKind kind, ByteSlice name) {
    GitHead head = { .kind = kind };
    u64 take = min_u64(name.len, GIT_NAME_CAP);
    core_memcpy(head.name, name.ptr, take);
    head.name_len = narrow_u8(take);
    return head;
}

/**
 * parses the raw contents of a repository HEAD file.
 *
 * @param text byte slice containing the HEAD file text.
 * @return parsed HEAD record, or GIT_HEAD_NONE when invalid.
 */
[[nodiscard]] GitHead git_head_parse(ByteSlice text) {
    ByteSlice line = trim_whitespace(text);
    u64 line_end = line.len;
    static_cast(void, slice_find_byte(line, '\n', &line_end));
    line = trim_whitespace(slice_take(line, line_end));
    ByteSlice ref_prefix = SLICE_LIT("ref:");
    if (slice_starts_with(line, ref_prefix)) {
        ByteSlice ref = trim_whitespace(slice_drop(line, ref_prefix.len));
        ByteSlice heads = SLICE_LIT("refs/heads/");
        if (slice_starts_with(ref, heads)) {
            ref = slice_drop(ref, heads.len);
        }
        if (ref.len == 0U) {
            return (GitHead){ .kind = GIT_HEAD_NONE };
        }
        return make_head(GIT_HEAD_BRANCH, ref);
    }
    if (line.len < GIT_OBJECT_ID_MIN || line.len > GIT_OBJECT_ID_MAX) {
        return (GitHead){ .kind = GIT_HEAD_NONE };
    }
    for (u64 index = 0U; index < line.len; index += 1U) {
        if (!is_hex(line.ptr[index])) {
            return (GitHead){ .kind = GIT_HEAD_NONE };
        }
    }
    return make_head(GIT_HEAD_DETACHED, slice_take(line, GIT_DETACHED_ABBREV));
}

/**
 * returns a read-only slice over the branch name or detached identifier in head.
 *
 * @param head non-null HEAD record to inspect.
 * @return byte slice viewing the stored name.
 */
[[nodiscard]] ByteSlice git_head_name(const GitHead* head) {
    return slice_from_parts(head->name, head->name_len);
}

/**
 * returns the parent directory slice of a slash-separated path.
 *
 * @param path input filesystem path.
 * @return parent directory slice.
 */
[[nodiscard]] static ByteSlice parent_dir(ByteSlice path) {
    u64 end = path.len;
    while (end > 1U && path.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    while (end > 0U && path.ptr[end - 1U] != '/') {
        end -= 1U;
    }
    while (end > 1U && path.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    return slice_take(path, end);
}

/**
 * joins a directory path and child component into a reusable byte buffer.
 *
 * @param target destination buffer cleared before writing.
 * @param folder parent directory path.
 * @param name child file or directory name.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus join_path(ByteBuffer* target, ByteSlice folder, ByteSlice name) {
    byte_buffer_clear(target);
    TRY(byte_buffer_append(target, folder));
    bool needs_slash = folder.len == 0U || folder.ptr[folder.len - 1U] != '/';
    if (needs_slash) {
        TRY(byte_buffer_append(target, SLICE_LIT("/")));
    }
    return byte_buffer_append(target, name);
}

/**
 * reads and parses the HEAD file inside a resolved git metadata directory.
 *
 * @param allocator valid allocator owning temporary buffers.
 * @param scratch temporary arena for filesystem calls.
 * @param git_dir resolved path to the git metadata directory.
 * @param out_head non-null output receiving the parsed HEAD record.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus read_head_file(
    Allocator allocator,
    Arena* scratch,
    ByteSlice git_dir,
    GitHead* out_head
) {
    ByteBuffer* path = nullptr;
    ByteBuffer* data = nullptr;
    ExecStatus status = byte_buffer_create(allocator, 0, &path);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &data);
    }
    if (status == STATUS_OK) {
        status = join_path(path, git_dir, SLICE_LIT("HEAD"));
    }
    if (status == STATUS_OK) {
        status = fs_read_file(scratch, byte_buffer_slice(path), data);
    }
    if (status == STATUS_OK && byte_buffer_length(data) <= GIT_HEAD_FILE_MAX) {
        *out_head = git_head_parse(byte_buffer_slice(data));
    } else if (status != STATUS_ERR_OOM) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(data);
    byte_buffer_destroy(path);
    return status;
}

/**
 * follows a gitdir indirection file and parses the referenced HEAD file.
 *
 * @param allocator valid allocator owning temporary buffers.
 * @param scratch temporary arena for filesystem calls.
 * @param marker path to the .git indirection file.
 * @param container directory containing the .git file.
 * @param out_head non-null output receiving the parsed HEAD record.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus follow_gitdir(
    Allocator allocator,
    Arena* scratch,
    ByteSlice marker,
    ByteSlice container,
    GitHead* out_head
) {
    ByteBuffer* data = nullptr;
    ByteBuffer* target = nullptr;
    ExecStatus status = byte_buffer_create(allocator, 0, &data);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &target);
    }
    if (status == STATUS_OK) {
        status = fs_read_file(scratch, marker, data);
    }
    if (status == STATUS_OK && byte_buffer_length(data) <= GIT_HEAD_FILE_MAX) {
        ByteSlice text = trim_whitespace(byte_buffer_slice(data));
        ByteSlice prefix = SLICE_LIT("gitdir:");
        if (slice_starts_with(text, prefix)) {
            ByteSlice target_dir = trim_whitespace(slice_drop(text, prefix.len));
            if (target_dir.len > 0U && target_dir.ptr[0] == '/') {
                status = byte_buffer_append(target, target_dir);
            } else if (target_dir.len > 0U) {
                status = join_path(target, container, target_dir);
            }
            if (status == STATUS_OK && byte_buffer_length(target) > 0U) {
                status = read_head_file(allocator, scratch, byte_buffer_slice(target), out_head);
            }
        }
    } else if (status != STATUS_ERR_OOM) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(target);
    byte_buffer_destroy(data);
    return status;
}

/**
 * walks up from a file path to the nearest repository marker and parses its HEAD.
 *
 * @param allocator valid allocator owning temporary buffers.
 * @param scratch temporary arena used for filesystem resolution.
 * @param file_path path of the file whose repository is queried.
 * @param out_head non-null output receiving the resolved HEAD record.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus git_head_read(
    Allocator allocator,
    Arena* scratch,
    ByteSlice file_path,
    GitHead* out_head
) {
    assert(allocator_is_valid(allocator));
    assert(scratch != nullptr);
    assert(out_head != nullptr);
    *out_head = (GitHead){ .kind = GIT_HEAD_NONE };
    if (file_path.len == 0U) {
        return STATUS_OK;
    }
    ByteBuffer* real = nullptr;
    ByteBuffer* candidate = nullptr;
    ExecStatus status = byte_buffer_create(allocator, 0, &real);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &candidate);
    }
    if (status != STATUS_OK) {
        goto cleanup;
    }
    status = fs_resolve_path(scratch, file_path, real);
    if (status != STATUS_OK) {
        if (status != STATUS_ERR_OOM) {
            status = STATUS_OK;
        }
        goto cleanup;
    }
    ByteSlice real_slice = byte_buffer_slice(real);
    ByteSlice folder = parent_dir(real_slice);
    for (u64 guard = 0U; guard <= real_slice.len; guard += 1U) {
        TRY_CLEANUP(join_path(candidate, folder, SLICE_LIT(".git")));
        ByteSlice marker = byte_buffer_slice(candidate);
        FileStat info = { 0 };
        if (fs_stat_path(scratch, marker, &info) == STATUS_OK) {
            if (S_ISDIR(static_cast(mode_t, info.mode))) {
                status = read_head_file(allocator, scratch, marker, out_head);
            } else {
                status = follow_gitdir(allocator, scratch, marker, folder, out_head);
            }
            goto cleanup;
        }
        ByteSlice upper = parent_dir(folder);
        if (upper.len == folder.len) {
            break;
        }
        folder = upper;
    }

cleanup:
    byte_buffer_destroy(candidate);
    byte_buffer_destroy(real);
    return status;
}
