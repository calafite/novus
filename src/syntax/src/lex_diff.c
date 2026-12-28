/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-28
 */
#include "lex_diff.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_util.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u8 DIFF_MODE_HUNK = 1;
static constexpr u32 DIFF_RECORD_LEN = 9;
static constexpr u32 DIFF_COUNT_MAX = 1000000000;

typedef struct {
    bool in_hunk;
    u32 old_left;
    u32 new_left;
} DiffState;

typedef struct {
    bool ok;
    u32 old_count;
    u32 new_count;
    u32 end;
} HunkHeader;

static const char* const HEADER_PREFIXES[] = {
    "diff ",
    "index ",
    "new file mode",
    "deleted file mode",
    "old mode",
    "new mode",
    "similarity index",
    "dissimilarity index",
    "rename from",
    "rename to",
    "copy from",
    "copy to",
    "Binary files",
    "GIT binary patch",
    "commit ",
    "Author:",
    "Date:",
    "From ",
    "Only in ",
};

static constexpr u32 HEADER_PREFIX_COUNT =
    static_cast(u32, sizeof(HEADER_PREFIXES) / sizeof(HEADER_PREFIXES[0]));

/**
 * read a little-endian 32-bit unsigned integer from a state record at offset.
 *
 * @param record encoded state record byte slice
 * @param offset starting byte offset inside record
 * @return decoded 32-bit unsigned value
 */
[[nodiscard]] static u32 read_u32_le(ByteSlice record, u64 offset) {
    return static_cast(u32, record.ptr[offset]) | (static_cast(u32, record.ptr[offset + 1U]) << 8)
           | (static_cast(u32, record.ptr[offset + 2U]) << 16)
           | (static_cast(u32, record.ptr[offset + 3U]) << 24);
}

/**
 * write a 32-bit unsigned integer in little-endian byte order into target.
 *
 * @param target writable buffer of at least four bytes
 * @param value integer value to encode
 */
static void write_u32_le(u8* target, u32 value) {
    target[0] = narrow_u8(value & 0xFFU);
    target[1] = narrow_u8((value >> 8) & 0xFFU);
    target[2] = narrow_u8((value >> 16) & 0xFFU);
    target[3] = narrow_u8((value >> 24) & 0xFFU);
}

/**
 * decode a diff line state handle into remaining old and new hunk line counts.
 *
 * @param table non-null state table owning the interned record
 * @param incoming line state handle to decode
 * @return decoded diff state, defaulting to outside any hunk
 */
[[nodiscard]] static DiffState decode_state(const StateTable* table, LineState incoming) {
    DiffState state = { 0 };
    ByteSlice record = state_table_get(table, incoming);
    if (record.len != DIFF_RECORD_LEN || record.ptr[0] != DIFF_MODE_HUNK) {
        return state;
    }
    state.old_left = read_u32_le(record, 1);
    state.new_left = read_u32_le(record, 5);
    state.in_hunk = state.old_left > 0 || state.new_left > 0;
    return state;
}

/**
 * intern the outgoing diff hunk state into table.
 *
 * @param table non-null state table
 * @param state diff state to encode
 * @param out non-null output receiving the interned line state handle
 * @return execution status from state interning
 */
[[nodiscard]] static ExecStatus intern_state(
    StateTable* table,
    const DiffState* state,
    LineState* out
) {
    *out = LINE_STATE_DEFAULT;
    if (!state->in_hunk) {
        return STATUS_OK;
    }
    if (state->old_left == 0 && state->new_left == 0) {
        return STATUS_OK;
    }
    u8 record[DIFF_RECORD_LEN];
    record[0] = DIFF_MODE_HUNK;
    write_u32_le(record + 1, state->old_left);
    write_u32_le(record + 5, state->new_left);
    return lex_intern_record(table, record, DIFF_RECORD_LEN, out);
}

/**
 * test whether the content prefix of line begins with prefix.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param prefix null-terminated prefix literal
 * @return true when line starts with prefix
 */
[[nodiscard]] static bool has_prefix(ByteSlice line, u32 count, const char* prefix) {
    return slice_starts_with(slice_take(line, count), slice_from_cstr(prefix));
}

/**
 * test whether line matches a unified diff file or commit metadata header.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @return true when line should be styled as TOKEN_DIFF_HEADER
 */
[[nodiscard]] static bool is_header_line(ByteSlice line, u32 count) {
    if (has_prefix(line, count, "--- ") || has_prefix(line, count, "+++ ")) {
        return true;
    }
    const bool short_marker = has_prefix(line, count, "---") || has_prefix(line, count, "+++");
    if (count == 3U && short_marker) {
        return true;
    }
    for (u32 index = 0; index < HEADER_PREFIX_COUNT; index += 1U) {
        if (has_prefix(line, count, HEADER_PREFIXES[index])) {
            return true;
        }
    }
    return false;
}

/**
 * parse a clamped decimal integer count starting at *offset.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset in-out byte offset advanced past parsed digits
 * @param ok non-null flag set true when at least one digit was parsed
 * @return parsed value clamped to DIFF_COUNT_MAX
 */
[[nodiscard]] static u32 parse_count(ByteSlice line, u32 count, u32* offset, bool* ok) {
    u32 cursor = *offset;
    u32 value = 0;
    u32 digits = 0;
    while (cursor < count && lex_is_digit(line.ptr[cursor])) {
        value = min_u32(value * 10U + static_cast(u32, line.ptr[cursor] - '0'), DIFF_COUNT_MAX);
        cursor += 1U;
        digits += 1U;
    }
    *ok = digits > 0;
    *offset = cursor;
    return value;
}

/**
 * parse a unified diff hunk range and return its line count.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset in-out byte offset advanced past the range
 * @param ok non-null flag indicating valid range syntax
 * @return parsed line count, defaulting to 1 when the comma count is omitted
 */
[[nodiscard]] static u32 parse_range(ByteSlice line, u32 count, u32* offset, bool* ok) {
    static_cast(void, parse_count(line, count, offset, ok));
    if (!*ok) {
        return 0;
    }
    if (*offset < count && line.ptr[*offset] == ',') {
        *offset += 1U;
        return parse_count(line, count, offset, ok);
    }
    return 1U;
}

/**
 * parse a unified diff @@ -old +new @@ hunk header line.
 *
 * @param line line byte slice starting with "@@"
 * @param count content length excluding trailing CR
 * @return parsed header metadata with ok set when syntax matches
 */
[[nodiscard]] static HunkHeader parse_hunk_header(ByteSlice line, u32 count) {
    HunkHeader header = { 0 };
    u32 cursor = lex_skip_blanks(line, 2U, count);
    bool ok = cursor < count && line.ptr[cursor] == '-';
    if (!ok) {
        return header;
    }
    cursor += 1U;
    header.old_count = parse_range(line, count, &cursor, &ok);
    cursor = lex_skip_blanks(line, cursor, count);
    if (!ok || cursor >= count) {
        return header;
    }
    if (line.ptr[cursor] != '+') {
        return header;
    }
    cursor += 1U;
    header.new_count = parse_range(line, count, &cursor, &ok);
    cursor = lex_skip_blanks(line, cursor, count);
    if (!ok || cursor + 1U >= count) {
        return header;
    }
    if (line.ptr[cursor] != '@' || line.ptr[cursor + 1U] != '@') {
        return header;
    }
    header.ok = true;
    header.end = cursor + 2U;
    return header;
}

/**
 * find the exclusive end offset of a combined diff "@@@ ... @@@" header.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @return end offset after closing "@@@", or count when unclosed
 */
[[nodiscard]] static u32 combined_header_end(ByteSlice line, u32 count) {
    for (u32 cursor = 3U; cursor + 2U < count; cursor += 1U) {
        const bool pair = line.ptr[cursor] == '@' && line.ptr[cursor + 1U] == '@';
        if (pair && line.ptr[cursor + 2U] == '@') {
            return cursor + 3U;
        }
    }
    return count;
}

/**
 * style a unified or combined diff hunk header and update remaining line counters.
 *
 * @param state mutable diff hunk state
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param out non-null output receiving token spans
 */
static void lex_hunk_header(DiffState* state, ByteSlice line, u32 count, LexOut* out) {
    if (count >= 3U && line.ptr[2] == '@') {
        u32 end = combined_header_end(line, count);
        lex_out_push(out, 0, end, TOKEN_DIFF_HUNK);
        u32 rest = lex_skip_blanks(line, end, count);
        if (rest < count) {
            lex_out_push(out, rest, count, TOKEN_FUNCTION);
        }
        return;
    }
    HunkHeader header = parse_hunk_header(line, count);
    u32 end = count;
    if (header.ok) {
        end = header.end;
    }
    lex_out_push(out, 0, end, TOKEN_DIFF_HUNK);
    u32 rest = lex_skip_blanks(line, end, count);
    if (rest < count) {
        lex_out_push(out, rest, count, TOKEN_FUNCTION);
    }
    if (header.ok) {
        state->in_hunk = header.old_count > 0 || header.new_count > 0;
        state->old_left = header.old_count;
        state->new_left = header.new_count;
    }
}

/**
 * decrement a remaining hunk line counter when nonzero.
 *
 * @param left non-null counter to decrement
 */
static void count_down(u32* left) {
    if (*left > 0) {
        *left -= 1U;
    }
}

/**
 * style one line inside an open hunk when its leading sigil matches hunk content.
 *
 * @param state mutable diff hunk state
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param out non-null output receiving token spans
 * @return true when the line was consumed as hunk content
 */
[[nodiscard]] static bool lex_in_hunk(DiffState* state, ByteSlice line, u32 count, LexOut* out) {
    u8 sigil = ' ';
    if (count > 0) {
        sigil = line.ptr[0];
    }
    switch (sigil) {
    case ' ':
        count_down(&state->old_left);
        count_down(&state->new_left);
        return true;
    case '+':
        count_down(&state->new_left);
        lex_out_push(out, 0, count, TOKEN_DIFF_ADD);
        return true;
    case '-':
        count_down(&state->old_left);
        lex_out_push(out, 0, count, TOKEN_DIFF_DEL);
        return true;
    case '\\':
        lex_out_push(out, 0, count, TOKEN_COMMENT);
        return true;
    default:
        return false;
    }
}

/**
 * lex one line of unified diff output using state records tracking remaining hunk counts.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_diff_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    DiffState state = decode_state(table, incoming);
    u32 count = lex_content_len(line);
    bool handled = state.in_hunk && lex_in_hunk(&state, line, count, out);
    if (!handled) {
        state.in_hunk = false;
        if (count == 0) {
            return intern_state(table, &state, &out->state);
        }
        u8 lead = line.ptr[0];
        const bool at_pair = count >= 2U && line.ptr[1] == '@';
        if (lead == '@' && at_pair) {
            lex_hunk_header(&state, line, count, out);
        } else if (is_header_line(line, count)) {
            lex_out_push(out, 0, count, TOKEN_DIFF_HEADER);
        } else if (lead == '+') {
            lex_out_push(out, 0, count, TOKEN_DIFF_ADD);
        } else if (lead == '-') {
            lex_out_push(out, 0, count, TOKEN_DIFF_DEL);
        } else if (lead == '\\') {
            lex_out_push(out, 0, count, TOKEN_COMMENT);
        }
    }
    state.in_hunk = state.in_hunk && (state.old_left > 0 || state.new_left > 0);
    return intern_state(table, &state, &out->state);
}
