/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-28
 */
#include "git/gitdiff.h"

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

static constexpr u64 GIT_HUNK_NUM_MAX = UINT32_MAX;

struct GitHunkList {
    Allocator allocator;
    GitHunk* items;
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
    bool ok = eat_byte(&cursor, '@') && eat_byte(&cursor, '@') && eat_byte(&cursor, ' ')
              && eat_byte(&cursor, '-') && read_range(&cursor, &old_start, &old_count)
              && eat_byte(&cursor, ' ') && eat_byte(&cursor, '+')
              && read_range(&cursor, &new_start, &new_count) && eat_byte(&cursor, ' ')
              && eat_byte(&cursor, '@') && eat_byte(&cursor, '@');
    bool empty_pair = old_count == 0 && new_count == 0;
    if (!ok || empty_pair) {
        return false;
    }
    if (old_count == 0) {
        *out_hunk = (GitHunk){ new_start, new_count, GIT_HUNK_ADDED };
    } else if (new_count == 0) {
        u32 clamped_start = new_start;
        if (clamped_start == 0) {
            clamped_start = 1U;
        }
        *out_hunk = (GitHunk){ clamped_start, 0, GIT_HUNK_REMOVED };
    } else {
        *out_hunk = (GitHunk){ new_start, new_count, GIT_HUNK_MODIFIED };
    }
    return out_hunk->start_line > 0;
}

/**
 * return the next line without its newline terminator and advance the cursor past it.
 *
 * @param cursor mutable diff scanner cursor
 * @return slice covering the next line body
 */
static ByteSlice next_line(DiffCursor* cursor) {
    u64 start = cursor->offset;
    u64 end = start;
    while (end < cursor->text.len && cursor->text.ptr[end] != '\n') {
        end += 1U;
    }
    cursor->offset = end;
    if (end < cursor->text.len) {
        cursor->offset = end + 1U;
    }
    return slice_sub(cursor->text, start, end);
}

/**
 * count lines matching the range header prefix to size the hunk array in one allocation.
 *
 * @param text byte slice containing the raw diff output
 * @return number of candidate range header lines
 */
static u64 count_headers(ByteSlice text) {
    DiffCursor cursor = { .text = text, .offset = 0 };
    u64 total = 0;
    while (cursor.offset < text.len) {
        ByteSlice line = next_line(&cursor);
        if (slice_starts_with(line, slice_from_cstr("@@ -"))) {
            total += 1U;
        }
    }
    return total;
}

/**
 * parse zero-context unified diff output into a sorted opaque hunk list.
 *
 * performs two linear passes over text: one to bound the allocation and one to populate sorted
 * hunks. drops malformed headers and out-of-order entries and caps storage at GIT_HUNK_MAX.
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
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(GitHunkList)), static_cast(u64, alignof(GitHunkList)),
        &raw_list
    );
    if (status != STATUS_OK) {
        return status;
    }
    GitHunkList* list = static_cast(GitHunkList*, raw_list);
    list->allocator = allocator;
    u64 room = count_headers(text);
    if (room == 0) {
        *out_list = list;
        return STATUS_OK;
    }
    if (room > GIT_HUNK_MAX) {
        room = GIT_HUNK_MAX;
    }
    u64 hunk_size = static_cast(u64, sizeof(GitHunk));
    if (room > UINT64_MAX / hunk_size) {
        allocator_free(allocator, list, static_cast(u64, sizeof(GitHunkList)));
        return STATUS_ERR_OVERFLOW;
    }
    void* raw_items = nullptr;
    status = allocator_alloc(
        allocator, room * hunk_size, static_cast(u64, alignof(GitHunk)), &raw_items
    );
    if (status != STATUS_OK) {
        allocator_free(allocator, list, static_cast(u64, sizeof(GitHunkList)));
        return status;
    }
    GitHunk* items = static_cast(GitHunk*, raw_items);
    u32 count = 0;
    DiffCursor cursor = { .text = text, .offset = 0 };
    while (cursor.offset < text.len && static_cast(u64, count) < room) {
        ByteSlice line = next_line(&cursor);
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
    list->items = items;
    list->count = count;
    list->capacity = static_cast(u32, room);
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
