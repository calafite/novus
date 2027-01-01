/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2027-01-01
 */
#include "git/gitdiff.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

static constexpr u64 GIT_HUNK_NUM_MAX = UINT32_MAX;

typedef struct {
    u64 offset;
    u64 len;
} GitHunkSpan;

struct GitHunkList {
    Allocator allocator;
    GitHunk* items;
    GitHunkSpan* spans;
    u8* text_buf;
    u64 text_cap;
    u64 text_len;
    u32 count;
    u32 capacity;
};

typedef struct {
    ByteSlice text;
    u64 offset;
} DiffCursor;

/**
 * test whether a byte is an ASCII decimal digit.
 *
 * @param byte input byte to classify
 * @return true when byte lies between '0' and '9' inclusive
 */
static bool is_digit(u8 byte) {
    return byte >= '0' && byte <= '9';
}

/**
 * test whether a line belongs inside a unified diff hunk body.
 *
 * @param line single diff line without its trailing newline
 * @return true for added, removed, context, or no-newline marker lines
 */
static bool is_hunk_body_line(ByteSlice line) {
    if (line.len == 0) {
        return false;
    }
    u8 lead = line.ptr[0];
    if (lead == '+' || lead == '-') {
        return true;
    }
    return lead == ' ' || lead == '\\';
}

/**
 * consume one expected byte at the cursor position when present.
 *
 * @param cursor mutable diff scanner cursor
 * @param expected byte value required at the current offset
 * @return true when the expected byte was matched and consumed
 */
static bool eat_byte(DiffCursor* cursor, u8 expected) {
    if (cursor->offset < cursor->text.len && cursor->text.ptr[cursor->offset] == expected) {
        cursor->offset += 1U;
        return true;
    }
    return false;
}

/**
 * read an unsigned 32-bit decimal integer starting at the cursor position.
 *
 * rejects missing digits and values exceeding UINT32_MAX to prevent wraparound.
 *
 * @param cursor mutable diff scanner cursor
 * @param out_value non-null output receiving the parsed value
 * @return true when at least one digit was read and the value fits in 32 bits
 */
static bool read_number(DiffCursor* cursor, u32* out_value) {
    u64 value = 0;
    u64 digits = 0;
    while (cursor->offset < cursor->text.len && is_digit(cursor->text.ptr[cursor->offset])) {
        value = value * 10U + static_cast(u64, cursor->text.ptr[cursor->offset] - '0');
        if (value > GIT_HUNK_NUM_MAX) {
            return false;
        }
        cursor->offset += 1U;
        digits += 1U;
    }
    *out_value = static_cast(u32, value);
    return digits > 0;
}

/**
 * read a hunk start line and optional comma-separated line count.
 *
 * defaults the count to one when the comma section is omitted.
 *
 * @param cursor mutable diff scanner cursor
 * @param out_start non-null output receiving the parsed start line
 * @param out_count non-null output receiving the parsed line count
 * @return true when the range syntax is valid
 */
static bool read_range(DiffCursor* cursor, u32* out_start, u32* out_count) {
    if (!read_number(cursor, out_start)) {
        return false;
    }
    *out_count = 1;
    if (eat_byte(cursor, ',')) {
        return read_number(cursor, out_count);
    }
    return true;
}

/**
 * parse one unified diff range header line into a hunk value.
 *
 * classifies empty old ranges as added, empty new ranges as removed with start clamped to at
 * least one, and non-empty pairs as modified. rejects no-op headers and zero start lines.
 *
 * @param line single diff line without its trailing newline
 * @param out_hunk non-null output receiving the parsed hunk
 * @return true when line is a valid non-empty hunk header
 */
static bool parse_header(ByteSlice line, GitHunk* out_hunk) {
    DiffCursor cursor = { .text = line, .offset = 0 };
    u32 old_start = 0;
    u32 old_count = 0;
    u32 new_start = 0;
    u32 new_count = 0;
    bool ok = eat_byte(&cursor, '@') && eat_byte(&cursor, '@') && eat_byte(&cursor, ' ');
    ok = ok && eat_byte(&cursor, '-') && read_range(&cursor, &old_start, &old_count);
    ok = ok && eat_byte(&cursor, ' ') && eat_byte(&cursor, '+');
    ok = ok && read_range(&cursor, &new_start, &new_count) && eat_byte(&cursor, ' ');
    ok = ok && eat_byte(&cursor, '@') && eat_byte(&cursor, '@');
    bool empty_pair = old_count == 0 && new_count == 0;
    if (!ok || empty_pair) {
        return false;
    }
    if (old_count == 0) {
        *out_hunk = (GitHunk){
            .start_line = new_start,
            .line_count = new_count,
            .old_start = old_start,
            .old_count = old_count,
            .new_start = new_start,
            .new_count = new_count,
            .kind = GIT_HUNK_ADDED,
        };
    } else if (new_count == 0) {
        u32 clamped_start = new_start;
        if (clamped_start == 0) {
            clamped_start = 1U;
        }
        *out_hunk = (GitHunk){
            .start_line = clamped_start,
            .line_count = 0,
            .old_start = old_start,
            .old_count = old_count,
            .new_start = new_start,
            .new_count = new_count,
            .kind = GIT_HUNK_REMOVED,
        };
    } else {
        *out_hunk = (GitHunk){
            .start_line = new_start,
            .line_count = new_count,
            .old_start = old_start,
            .old_count = old_count,
            .new_start = new_start,
            .new_count = new_count,
            .kind = GIT_HUNK_MODIFIED,
        };
    }
    return out_hunk->start_line > 0;
}

/**
 * advance cursor by one line, returning both the bare line and the line with its terminator.
 *
 * @param cursor mutable diff scanner cursor
 * @param out_bare output receiving the line without its trailing newline
 * @param out_full output receiving the line including its trailing newline if present
 */
static void next_line(DiffCursor* cursor, ByteSlice* out_bare, ByteSlice* out_full) {
    u64 start = cursor->offset;
    u64 end = start;
    while (end < cursor->text.len && cursor->text.ptr[end] != '\n') {
        end += 1U;
    }
    u64 full_end = end;
    if (end < cursor->text.len) {
        full_end = end + 1U;
    }
    cursor->offset = full_end;
    *out_bare = slice_sub(cursor->text, start, end);
    *out_full = slice_sub(cursor->text, start, full_end);
}

/**
 * check whether a file path is non-empty and free of CR, LF, and NUL bytes.
 *
 * @param path candidate relative path slice
 * @return true when path is safe to embed in unified patch headers
 */
static bool is_valid_rel_path(ByteSlice path) {
    if (path.len == 0 || path.ptr == nullptr) {
        return false;
    }
    for (u64 idx = 0; idx < path.len; idx += 1U) {
        u8 ch = path.ptr[idx];
        if (ch == '\n' || ch == '\r') {
            return false;
        }
        if (ch == '\0') {
            return false;
        }
    }
    return true;
}

/**
 * count valid candidate hunk headers and compute capped raw diff text bytes.
 *
 * @param text byte slice containing raw unified diff output
 * @param out_count non-null output receiving capped hunk capacity
 * @param out_bytes non-null output receiving capped raw diff text byte size
 */
static void measure_diff(ByteSlice text, u64* out_count, u64* out_bytes) {
    DiffCursor cursor = { .text = text, .offset = 0 };
    u64 count = 0;
    u64 bytes = 0;
    bool in_hunk = false;
    while (cursor.offset < text.len) {
        ByteSlice bare = slice_empty();
        ByteSlice full = slice_empty();
        next_line(&cursor, &bare, &full);
        if (slice_starts_with(bare, slice_from_cstr("@@ -"))) {
            count += 1U;
            in_hunk = true;
            if (bytes < GIT_HUNK_TEXT_CAP) {
                u64 room = GIT_HUNK_TEXT_CAP - bytes;
                bytes += min_u64(full.len, room);
            }
            continue;
        }
        if (in_hunk && is_hunk_body_line(bare)) {
            if (bytes < GIT_HUNK_TEXT_CAP) {
                u64 room = GIT_HUNK_TEXT_CAP - bytes;
                bytes += min_u64(full.len, room);
            }
        } else {
            in_hunk = false;
        }
    }
    if (count > GIT_HUNK_MAX) {
        count = GIT_HUNK_MAX;
    }
    *out_count = count;
    *out_bytes = bytes;
}

/**
 * allocate parallel hunk, span, and raw text arrays for a hunk list.
 *
 * @param list list handle being initialized with non-zero room
 * @param room hunk array capacity bounded by GIT_HUNK_MAX
 * @param text_cap raw diff text buffer size bounded by GIT_HUNK_TEXT_CAP
 * @return execution status; STATUS_OK on success, overflow, or OOM
 */
static ExecStatus alloc_list_storage(GitHunkList* list, u64 room, u64 text_cap) {
    u64 hunk_size = static_cast(u64, sizeof(GitHunk));
    u64 span_size = static_cast(u64, sizeof(GitHunkSpan));
    if (room > UINT64_MAX / hunk_size || room > UINT64_MAX / span_size) {
        return STATUS_ERR_OVERFLOW;
    }
    void* raw_items = nullptr;
    TRY(allocator_alloc(
        list->allocator, room * hunk_size, static_cast(u64, alignof(GitHunk)), &raw_items
    ));
    list->items = static_cast(GitHunk*, raw_items);
    list->capacity = static_cast(u32, room);

    void* raw_spans = nullptr;
    TRY(allocator_alloc_zero(
        list->allocator, room * span_size, static_cast(u64, alignof(GitHunkSpan)), &raw_spans
    ));
    list->spans = static_cast(GitHunkSpan*, raw_spans);

    if (text_cap == 0) {
        return STATUS_OK;
    }
    void* raw_text = nullptr;
    TRY(allocator_alloc(list->allocator, text_cap, 1U, &raw_text));
    list->text_buf = static_cast(u8*, raw_text);
    list->text_cap = text_cap;
    return STATUS_OK;
}

/**
 * append a line slice to list->text_buf when remaining capacity permits.
 *
 * @param list destination hunk list owning text_buf
 * @param line raw bytes to append
 * @return true when all bytes fit and were appended
 */
static bool append_hunk_bytes(GitHunkList* list, ByteSlice line) {
    if (list->text_buf == nullptr || line.len > list->text_cap - list->text_len) {
        return false;
    }
    if (line.len > 0) {
        core_memcpy(list->text_buf + list->text_len, line.ptr, line.len);
        list->text_len += line.len;
    }
    return true;
}

/**
 * finalize an active hunk body span, rolling back partial bytes if it overflowed the text cap.
 *
 * @param list hunk list being populated
 * @param index zero-based index of the active hunk
 * @param start_off starting byte offset in list->text_buf
 * @param overflowed true when at least one line of the hunk did not fit
 */
static void finalize_hunk_span(GitHunkList* list, u32 index, u64 start_off, bool overflowed) {
    if (overflowed) {
        list->text_len = start_off;
        list->spans[index] = (GitHunkSpan){ .offset = 0, .len = 0 };
        return;
    }
    list->spans[index] = (GitHunkSpan){
        .offset = start_off,
        .len = list->text_len - start_off,
    };
}

/**
 * populate sorted hunks and their complete raw unified diff spans into list.
 *
 * @param list allocated hunk list with pre-sized storage
 * @param text raw unified diff text slice
 */
static void populate_hunks(GitHunkList* list, ByteSlice text) {
    DiffCursor cursor = { .text = text, .offset = 0 };
    bool have_active = false;
    bool overflowed = false;
    u32 active_idx = 0;
    u64 active_start = 0;
    u8 last_side = 0U;
    while (cursor.offset < text.len) {
        ByteSlice bare = slice_empty();
        ByteSlice full = slice_empty();
        next_line(&cursor, &bare, &full);
        if (slice_starts_with(bare, slice_from_cstr("@@ -"))) {
            if (have_active) {
                finalize_hunk_span(list, active_idx, active_start, overflowed);
                have_active = false;
            }
            last_side = 0U;
            if (list->count >= list->capacity) {
                break;
            }
            GitHunk hunk = { 0 };
            if (!parse_header(bare, &hunk)) {
                continue;
            }
            if (list->count > 0 && hunk.start_line < list->items[list->count - 1U].start_line) {
                continue;
            }
            active_idx = list->count;
            list->items[active_idx] = hunk;
            list->count += 1U;
            active_start = list->text_len;
            overflowed = !append_hunk_bytes(list, full);
            have_active = true;
            continue;
        }
        if (have_active && is_hunk_body_line(bare)) {
            if (bare.ptr[0] == '-' || bare.ptr[0] == '+') {
                last_side = bare.ptr[0];
            } else if (bare.ptr[0] == '\\') {
                if (last_side == '-') {
                    list->items[active_idx].old_no_nl = true;
                } else if (last_side == '+') {
                    list->items[active_idx].new_no_nl = true;
                }
            }
            if (!overflowed && !append_hunk_bytes(list, full)) {
                overflowed = true;
            }
        } else if (have_active) {
            finalize_hunk_span(list, active_idx, active_start, overflowed);
            have_active = false;
            last_side = 0U;
        }
    }
    if (have_active) {
        finalize_hunk_span(list, active_idx, active_start, overflowed);
    }
}

/**
 * parse zero-context unified diff output into a sorted opaque hunk list.
 *
 * retains complete raw diff bodies up to GIT_HUNK_TEXT_CAP bytes while keeping parsed ranges
 * sorted by ascending start line and capped at GIT_HUNK_MAX. leaves out_list null on error.
 *
 * @param allocator valid allocator owning both the list handle and its backing storage
 * @param text byte slice containing the raw diff output
 * @param out_list non-null output receiving the allocated hunk list handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid arguments,
 * STATUS_ERR_OVERFLOW if allocation size overflows, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus git_diff_parse(
    Allocator allocator,
    ByteSlice text,
    GitHunkList** out_list
) {
    if (out_list == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_list = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    if (text.len > 0 && text.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    void* raw_list = nullptr;
    TRY(allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(GitHunkList)), static_cast(u64, alignof(GitHunkList)),
        &raw_list
    ));
    GitHunkList* list = static_cast(GitHunkList*, raw_list);
    list->allocator = allocator;
    u64 room = 0;
    u64 text_cap = 0;
    measure_diff(text, &room, &text_cap);
    if (room == 0) {
        *out_list = list;
        return STATUS_OK;
    }
    ExecStatus status = alloc_list_storage(list, room, text_cap);
    if (status != STATUS_OK) {
        git_hunk_list_destroy(list);
        return status;
    }
    populate_hunks(list, text);
    *out_list = list;
    return STATUS_OK;
}

/**
 * release a hunk list handle and its backing storage.
 *
 * safely ignores a null list pointer.
 *
 * @param list handle to destroy, or null for a no-op
 */
void git_hunk_list_destroy(GitHunkList* list) {
    if (list == nullptr) {
        return;
    }
    Allocator allocator = list->allocator;
    u64 items_bytes = static_cast(u64, list->capacity) * static_cast(u64, sizeof(GitHunk));
    u64 spans_bytes = static_cast(u64, list->capacity) * static_cast(u64, sizeof(GitHunkSpan));
    allocator_free(allocator, list->text_buf, list->text_cap);
    allocator_free(allocator, list->spans, spans_bytes);
    allocator_free(allocator, list->items, items_bytes);
    allocator_free(allocator, list, static_cast(u64, sizeof(GitHunkList)));
}

/**
 * return the number of changed regions stored in a hunk list.
 *
 * @param list hunk list handle, or null
 * @return region count, or zero when list is null
 */
[[nodiscard]] u32 git_hunk_list_count(const GitHunkList* list) {
    if (list == nullptr) {
        return 0;
    }
    return list->count;
}

/**
 * return a value copy of the changed region at the given zero-based index.
 *
 * requires list to be non-null and index to be strictly less than git_hunk_list_count(list).
 *
 * @param list non-null hunk list handle
 * @param index zero-based region index
 * @return value copy of the hunk at index
 */
[[nodiscard]] GitHunk git_hunk_list_at(const GitHunkList* list, u32 index) {
    assert(list != nullptr);
    assert(index < list->count);
    return list->items[index];
}

/**
 * scan forward for the first region that starts after the given one-based line.
 *
 * @param list hunk list handle, or null
 * @param line one-based reference line number
 * @return zero-based index of the next region, or the list count when none exists
 */
[[nodiscard]] u32 git_hunk_next(const GitHunkList* list, u32 line) {
    if (list == nullptr) {
        return 0;
    }
    for (u32 index = 0; index < list->count; index += 1U) {
        if (list->items[index].start_line > line) {
            return index;
        }
    }
    return list->count;
}

/**
 * scan backward for the last region that starts before the given one-based line.
 *
 * @param list hunk list handle, or null
 * @param line one-based reference line number
 * @return zero-based index of the previous region, or the list count when none exists
 */
[[nodiscard]] u32 git_hunk_prev(const GitHunkList* list, u32 line) {
    if (list == nullptr) {
        return 0;
    }
    for (u32 index = list->count; index > 0; index -= 1U) {
        if (list->items[index - 1U].start_line < line) {
            return index - 1U;
        }
    }
    return list->count;
}

/**
 * return the raw unified diff text of the hunk at index, including its header line.
 *
 * @param list hunk list handle, or null
 * @param index zero-based region index
 * @return borrowed byte slice viewing the hunk's raw diff text, or empty if absent
 */
[[nodiscard]] ByteSlice git_hunk_patch(const GitHunkList* list, u32 index) {
    if (list == nullptr || index >= list->count) {
        return slice_empty();
    }
    GitHunkSpan span = list->spans[index];
    if (span.len == 0 || list->text_buf == nullptr) {
        return slice_empty();
    }
    return slice_from_parts(list->text_buf + span.offset, span.len);
}

/**
 * return the index of the hunk covering the given one-based line.
 *
 * @param list hunk list handle, or null
 * @param line one-based cursor line number
 * @return zero-based hunk index, or the list count when none covers line
 */
[[nodiscard]] u32 git_hunk_at_line(const GitHunkList* list, u32 line) {
    if (list == nullptr) {
        return 0;
    }
    for (u32 index = 0; index < list->count; index += 1U) {
        GitHunk hunk = list->items[index];
        if (hunk.line_count == 0) {
            if (line == hunk.start_line) {
                return index;
            }
            continue;
        }
        u64 end_line = static_cast(u64, hunk.start_line) + static_cast(u64, hunk.line_count);
        if (static_cast(u64, line) >= hunk.start_line && static_cast(u64, line) < end_line) {
            return index;
        }
    }
    return list->count;
}

/**
 * format a single-hunk unified patch into out_patch using a staging buffer.
 *
 * @param stage empty temporary buffer owned by caller's allocator
 * @param rel_path validated repository-relative file path
 * @param patch raw hunk diff bytes starting at the range header
 * @param out_patch destination buffer updated on success
 * @return execution status; STATUS_OK on success, overflow, or OOM
 */
static ExecStatus format_apply_patch(
    ByteBuffer* stage,
    ByteSlice rel_path,
    ByteSlice patch,
    ByteBuffer* out_patch
) {
    TRY(byte_buffer_append(stage, SLICE_LIT("diff --git a/")));
    TRY(byte_buffer_append(stage, rel_path));
    TRY(byte_buffer_append(stage, SLICE_LIT(" b/")));
    TRY(byte_buffer_append(stage, rel_path));
    TRY(byte_buffer_append(stage, SLICE_LIT("\n--- a/")));
    TRY(byte_buffer_append(stage, rel_path));
    TRY(byte_buffer_append(stage, SLICE_LIT("\n+++ b/")));
    TRY(byte_buffer_append(stage, rel_path));
    TRY(byte_buffer_append(stage, SLICE_LIT("\n")));
    TRY(byte_buffer_append(stage, patch));
    if (patch.ptr[patch.len - 1U] != '\n') {
        TRY(byte_buffer_append(stage, SLICE_LIT("\n")));
    }
    byte_buffer_clear(out_patch);
    return byte_buffer_append(out_patch, byte_buffer_slice(stage));
}

/**
 * build a single-hunk unified patch suitable for git apply --cached --unidiff-zero -.
 *
 * @param allocator valid allocator used for staging the formatted patch
 * @param rel_path repository-relative file path
 * @param list non-null hunk list owning the target hunk
 * @param index zero-based hunk index strictly below git_hunk_list_count(list)
 * @param out_patch non-null destination byte buffer overwritten on success
 * @return execution status; STATUS_OK on success, invalid, overflow, or OOM
 */
[[nodiscard]] ExecStatus git_hunk_apply_patch(
    Allocator allocator,
    ByteSlice rel_path,
    const GitHunkList* list,
    u32 index,
    ByteBuffer* out_patch
) {
    if (!allocator_is_valid(allocator) || list == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (out_patch == nullptr || !is_valid_rel_path(rel_path)) {
        return STATUS_ERR_INVALID;
    }
    if (index >= list->count) {
        return STATUS_ERR_INVALID;
    }
    ByteSlice patch = git_hunk_patch(list, index);
    if (patch.len == 0) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* stage = nullptr;
    TRY(byte_buffer_create(allocator, 0, &stage));
    ExecStatus status = format_apply_patch(stage, rel_path, patch, out_patch);
    byte_buffer_destroy(stage);
    return status;
}

/**
 * drop the carriage return that ends the collected text, if there is one.
 *
 * @param text non-null collected lines without a final LF
 * @return success, or a buffer resize error
 */
static ExecStatus drop_final_cr(ByteBuffer* text) {
    const u64 len = byte_buffer_length(text);
    if (len == 0 || byte_buffer_data(text)[len - 1U] != '\r') {
        return STATUS_OK;
    }
    return byte_buffer_resize(text, len - 1U);
}

/**
 * extract the original removed lines of a hunk joined with LF for in-buffer revert.
 *
 * @param list non-null hunk list owning the target hunk
 * @param index zero-based hunk index strictly below git_hunk_list_count(list)
 * @param form bytes to leave out: the CR of each CRLF line end, and the byte order mark of the file
 * @param out_text non-null destination byte buffer overwritten on success
 * @return execution status; STATUS_OK on success, invalid, overflow, or OOM
 */
[[nodiscard]] ExecStatus git_hunk_old_text(
    const GitHunkList* list,
    u32 index,
    GitTextForm form,
    ByteBuffer* out_text
) {
    if (list == nullptr || out_text == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (index >= list->count) {
        return STATUS_ERR_INVALID;
    }
    ByteSlice patch = git_hunk_patch(list, index);
    if (patch.len == 0) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* stage = nullptr;
    TRY(byte_buffer_create(list->allocator, 0, &stage));
    DiffCursor cursor = { .text = patch, .offset = 0 };
    ByteSlice bare = slice_empty();
    ByteSlice full = slice_empty();
    next_line(&cursor, &bare, &full);
    ExecStatus status = STATUS_OK;
    bool wrote_any = false;
    while (status == STATUS_OK && cursor.offset < patch.len) {
        next_line(&cursor, &bare, &full);
        if (bare.len == 0 || bare.ptr[0] != '-') {
            continue;
        }
        if (wrote_any && form.crlf) {
            status = drop_final_cr(stage);
        }
        if (status == STATUS_OK && wrote_any) {
            status = byte_buffer_append(stage, SLICE_LIT("\n"));
        }
        if (status == STATUS_OK) {
            status = byte_buffer_append(stage, slice_drop(bare, 1U));
            wrote_any = true;
        }
    }
    const GitHunk hunk = git_hunk_list_at(list, index);
    const bool ends_crlf = form.crlf && !hunk.old_no_nl;
    if (status == STATUS_OK && ends_crlf) {
        status = drop_final_cr(stage);
    }
    if (status == STATUS_OK) {
        ByteSlice text = byte_buffer_slice(stage);
        const ByteSlice mark = SLICE_LIT("\xEF\xBB\xBF");
        const bool at_top = form.bom && hunk.old_start == 1U;
        if (at_top && slice_eq(slice_take(text, mark.len), mark)) {
            text = slice_drop(text, mark.len);
        }
        byte_buffer_clear(out_text);
        status = byte_buffer_append(out_text, text);
    }
    byte_buffer_destroy(stage);
    return status;
}
