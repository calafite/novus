/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-10
 */
#include "git/gitdiff.h"

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t GIT_HUNK_NUM_MAX = UINT32_MAX;

typedef struct {
    ByteSlice text;
    uint64_t pos;
} Cursor;

/* tells whether a byte is a decimal digit. */
static bool is_digit(uint8_t ch) {
    return ch >= '0' && ch <= '9';
}

/* consumes one expected byte at the cursor and tells whether it was there. */
static bool eat(Cursor* cur, uint8_t ch) {
    if (cur->pos < cur->text.len && cur->text.ptr[cur->pos] == ch) {
        cur->pos += 1U;
        return true;
    }
    return false;
}

/*
 * reads a decimal number at the cursor. fails when there is no digit or when the value does
 * not fit in 32 bits, so absurd numbers in broken input never wrap around.
 */
static bool read_number(Cursor* cur, uint32_t* out) {
    uint64_t value = 0;
    uint64_t digits = 0;
    while (cur->pos < cur->text.len && is_digit(cur->text.ptr[cur->pos])) {
        value = value * 10U + (uint64_t)(cur->text.ptr[cur->pos] - '0');
        if (value > GIT_HUNK_NUM_MAX) {
            return false;
        }
        cur->pos += 1U;
        digits += 1U;
    }
    *out = (uint32_t)value;
    return digits > 0;
}

/* reads a start line with an optional comma and count. a missing count means one line. */
static bool read_range(Cursor* cur, uint32_t* start, uint32_t* count) {
    if (!read_number(cur, start)) {
        return false;
    }
    *count = 1;
    if (eat(cur, ',')) {
        return read_number(cur, count);
    }
    return true;
}

/*
 * parses one range header line into a region. an empty old side means lines were added, an
 * empty new side means lines were removed, anything else is a modification. a header that
 * changes nothing on both sides is rejected. returns false for any line that is not a
 * well-formed header.
 */
static bool parse_header(ByteSlice line, GitHunk* out) {
    Cursor cur = { .text = line, .pos = 0 };
    uint32_t old_start = 0;
    uint32_t old_count = 0;
    uint32_t new_start = 0;
    uint32_t new_count = 0;
    bool ok = eat(&cur, '@') && eat(&cur, '@') && eat(&cur, ' ') && eat(&cur, '-')
              && read_range(&cur, &old_start, &old_count) && eat(&cur, ' ') && eat(&cur, '+')
              && read_range(&cur, &new_start, &new_count) && eat(&cur, ' ') && eat(&cur, '@')
              && eat(&cur, '@');
    if (!ok || (old_count == 0 && new_count == 0)) {
        return false;
    }
    if (old_count == 0) {
        *out = (GitHunk){ new_start, new_count, GIT_HUNK_ADDED };
    } else if (new_count == 0) {
        *out = (GitHunk){ new_start == 0 ? 1U : new_start, 0, GIT_HUNK_REMOVED };
    } else {
        *out = (GitHunk){ new_start, new_count, GIT_HUNK_MODIFIED };
    }
    return out->start_line > 0;
}

/* returns the next line without its terminator and moves the cursor past it. */
static ByteSlice next_line(Cursor* cur) {
    uint64_t start = cur->pos;
    uint64_t end = start;
    while (end < cur->text.len && cur->text.ptr[end] != '\n') {
        end += 1U;
    }
    cur->pos = end < cur->text.len ? end + 1U : end;
    return slice_sub(cur->text, start, end);
}

/* counts the lines that look like range headers, to size the result in one allocation. */
static uint64_t count_headers(ByteSlice text) {
    Cursor cur = { .text = text, .pos = 0 };
    uint64_t total = 0;
    while (cur.pos < text.len) {
        ByteSlice line = next_line(&cur);
        if (slice_starts_with(line, slice_from_cstr("@@ -"))) {
            total += 1U;
        }
    }
    return total;
}

/*
 * walks the text once to size the result and once to fill it. the output is sorted because a
 * region that starts before its predecessor is dropped. runs in linear time and never reads
 * outside the input.
 */
[[nodiscard]] ExecStatus git_diff_parse(Arena* arena, ByteSlice text, GitHunkList* out) {
    assert(arena != nullptr);
    assert(out != nullptr);
    *out = (GitHunkList){ 0 };
    uint64_t room = count_headers(text);
    if (room == 0) {
        return STATUS_OK;
    }
    if (room > GIT_HUNK_MAX) {
        room = GIT_HUNK_MAX;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(arena, room * (uint64_t)sizeof(GitHunk), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    GitHunk* items = raw;
    uint32_t count = 0;
    Cursor cur = { .text = text, .pos = 0 };
    while (cur.pos < text.len && count < room) {
        ByteSlice line = next_line(&cur);
        GitHunk hunk = { 0 };
        if (!parse_header(line, &hunk)) {
            continue;
        }
        if (count > 0 && hunk.start_line < items[count - 1U].start_line) {
            continue;
        }
        items[count] = hunk;
        count += 1U;
    }
    out->items = items;
    out->count = count;
    return STATUS_OK;
}

/* scans forward for the first region that starts after the given line. */
uint32_t git_hunk_next(const GitHunkList* list, uint32_t line) {
    assert(list != nullptr);
    for (uint32_t i = 0; i < list->count; i += 1U) {
        if (list->items[i].start_line > line) {
            return i;
        }
    }
    return list->count;
}

/* scans backward for the last region that starts before the given line. */
uint32_t git_hunk_prev(const GitHunkList* list, uint32_t line) {
    assert(list != nullptr);
    for (uint32_t i = list->count; i > 0; i -= 1U) {
        if (list->items[i - 1U].start_line < line) {
            return i - 1U;
        }
    }
    return list->count;
}
