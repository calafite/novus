/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#include "lex_diff.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "lex_util.h"
#include "state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint8_t DIFF_MODE_HUNK = 1;
constexpr uint32_t DIFF_RECORD_LEN = 9;
constexpr uint32_t DIFF_COUNT_MAX = 1000000000;

typedef struct {
    bool in_hunk;
    uint32_t old_left;
    uint32_t new_left;
} DiffState;

typedef struct {
    bool ok;
    uint32_t old_count;
    uint32_t new_count;
    uint32_t end;
} HunkHeader;

static const char* const HEADER_PREFIXES[] = {
    "diff ",         "index ",         "new file mode",  "deleted file mode",
    "old mode",      "new mode",       "similarity index", "dissimilarity index",
    "rename from",   "rename to",      "copy from",      "copy to",
    "Binary files",  "GIT binary patch", "commit ",      "Author:",
    "Date:",         "From ",          "Only in ",
};

constexpr uint32_t HEADER_PREFIX_COUNT =
    (uint32_t)(sizeof(HEADER_PREFIXES) / sizeof(HEADER_PREFIXES[0]));

static uint32_t read_u32_le(ByteSlice rec, uint64_t at) {
    return (uint32_t)rec.ptr[at] | ((uint32_t)rec.ptr[at + 1U] << 8)
        | ((uint32_t)rec.ptr[at + 2U] << 16) | ((uint32_t)rec.ptr[at + 3U] << 24);
}

static void write_u32_le(uint8_t* dst, uint32_t value) {
    dst[0] = u8_from_u32(value & 0xFFU);
    dst[1] = u8_from_u32((value >> 8) & 0xFFU);
    dst[2] = u8_from_u32((value >> 16) & 0xFFU);
    dst[3] = u8_from_u32((value >> 24) & 0xFFU);
}

static DiffState decode_state(const StateTable* table, LineState in) {
    DiffState st = { 0 };
    ByteSlice rec = state_table_get(table, in);
    if (rec.len != DIFF_RECORD_LEN || rec.ptr[0] != DIFF_MODE_HUNK) {
        return st;
    }
    st.old_left = read_u32_le(rec, 1);
    st.new_left = read_u32_le(rec, 5);
    st.in_hunk = st.old_left > 0 || st.new_left > 0;
    return st;
}

static ExecStatus intern_state(StateTable* table, const DiffState* st, LineState* out) {
    *out = LINE_STATE_DEFAULT;
    if (!st->in_hunk || (st->old_left == 0 && st->new_left == 0)) {
        return STATUS_OK;
    }
    uint8_t rec[DIFF_RECORD_LEN];
    rec[0] = DIFF_MODE_HUNK;
    write_u32_le(rec + 1, st->old_left);
    write_u32_le(rec + 5, st->new_left);
    return lex_intern_record(table, rec, DIFF_RECORD_LEN, out);
}

static bool has_prefix(ByteSlice line, uint32_t n, const char* prefix) {
    return slice_starts_with(slice_take(line, n), slice_from_cstr(prefix));
}

static bool is_header_line(ByteSlice line, uint32_t n) {
    if (has_prefix(line, n, "--- ") || has_prefix(line, n, "+++ ")) {
        return true;
    }
    if (n == 3U && (has_prefix(line, n, "---") || has_prefix(line, n, "+++"))) {
        return true;
    }
    for (uint32_t i = 0; i < HEADER_PREFIX_COUNT; i += 1U) {
        if (has_prefix(line, n, HEADER_PREFIXES[i])) {
            return true;
        }
    }
    return false;
}

static uint32_t parse_count(ByteSlice line, uint32_t n, uint32_t* pos, bool* ok) {
    uint32_t i = *pos;
    uint32_t value = 0;
    uint32_t digits = 0;
    while (i < n && lex_is_digit(line.ptr[i])) {
        value = min_u32(value * 10U + (uint32_t)(line.ptr[i] - '0'), DIFF_COUNT_MAX);
        i += 1U;
        digits += 1U;
    }
    *ok = digits > 0;
    *pos = i;
    return value;
}

static uint32_t parse_range(ByteSlice line, uint32_t n, uint32_t* pos, bool* ok) {
    (void)parse_count(line, n, pos, ok);
    if (!*ok) {
        return 0;
    }
    if (*pos < n && line.ptr[*pos] == ',') {
        *pos += 1U;
        return parse_count(line, n, pos, ok);
    }
    return 1U;
}

static HunkHeader parse_hunk_header(ByteSlice line, uint32_t n) {
    HunkHeader h = { 0 };
    uint32_t i = 2;
    i = lex_skip_blanks(line, i, n);
    bool ok = i < n && line.ptr[i] == '-';
    if (!ok) {
        return h;
    }
    i += 1U;
    h.old_count = parse_range(line, n, &i, &ok);
    i = lex_skip_blanks(line, i, n);
    if (!ok || i >= n || line.ptr[i] != '+') {
        return h;
    }
    i += 1U;
    h.new_count = parse_range(line, n, &i, &ok);
    i = lex_skip_blanks(line, i, n);
    if (!ok || i + 1U >= n || line.ptr[i] != '@' || line.ptr[i + 1U] != '@') {
        return h;
    }
    h.ok = true;
    h.end = i + 2U;
    return h;
}

static uint32_t combined_header_end(ByteSlice line, uint32_t n) {
    for (uint32_t i = 3; i + 2U < n; i += 1U) {
        if (line.ptr[i] == '@' && line.ptr[i + 1U] == '@' && line.ptr[i + 2U] == '@') {
            return i + 3U;
        }
    }
    return n;
}

static void lex_hunk_header(DiffState* st, ByteSlice line, uint32_t n, LexOut* out) {
    if (n >= 3U && line.ptr[2] == '@') {
        uint32_t end = combined_header_end(line, n);
        lex_out_push(out, 0, end, TOKEN_DIFF_HUNK);
        uint32_t rest = lex_skip_blanks(line, end, n);
        if (rest < n) {
            lex_out_push(out, rest, n, TOKEN_FUNCTION);
        }
        return;
    }
    HunkHeader h = parse_hunk_header(line, n);
    uint32_t end = h.ok ? h.end : n;
    lex_out_push(out, 0, end, TOKEN_DIFF_HUNK);
    uint32_t rest = lex_skip_blanks(line, end, n);
    if (rest < n) {
        lex_out_push(out, rest, n, TOKEN_FUNCTION);
    }
    if (h.ok) {
        st->in_hunk = h.old_count > 0 || h.new_count > 0;
        st->old_left = h.old_count;
        st->new_left = h.new_count;
    }
}

static void count_down(uint32_t* left) {
    if (*left > 0) {
        *left -= 1U;
    }
}

static bool lex_in_hunk(DiffState* st, ByteSlice line, uint32_t n, LexOut* out) {
    uint8_t c = n > 0 ? line.ptr[0] : (uint8_t)' ';
    switch (c) {
    case ' ':
        count_down(&st->old_left);
        count_down(&st->new_left);
        return true;
    case '+':
        count_down(&st->new_left);
        lex_out_push(out, 0, n, TOKEN_DIFF_ADD);
        return true;
    case '-':
        count_down(&st->old_left);
        lex_out_push(out, 0, n, TOKEN_DIFF_DEL);
        return true;
    case '\\':
        lex_out_push(out, 0, n, TOKEN_COMMENT);
        return true;
    default:
        return false;
    }
}

[[nodiscard]] ExecStatus lex_diff_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    DiffState st = decode_state(table, in);
    uint32_t n = lex_content_len(line);
    bool handled = st.in_hunk && lex_in_hunk(&st, line, n, out);
    if (!handled) {
        st.in_hunk = false;
        if (n == 0) {
            return intern_state(table, &st, &out->state);
        }
        uint8_t c = line.ptr[0];
        if (c == '@' && n >= 2U && line.ptr[1] == '@') {
            lex_hunk_header(&st, line, n, out);
        } else if (is_header_line(line, n)) {
            lex_out_push(out, 0, n, TOKEN_DIFF_HEADER);
        } else if (c == '+') {
            lex_out_push(out, 0, n, TOKEN_DIFF_ADD);
        } else if (c == '-') {
            lex_out_push(out, 0, n, TOKEN_DIFF_DEL);
        } else if (c == '\\') {
            lex_out_push(out, 0, n, TOKEN_COMMENT);
        }
    }
    st.in_hunk = st.in_hunk && (st.old_left > 0 || st.new_left > 0);
    return intern_state(table, &st, &out->state);
}
