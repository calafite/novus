/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-10
 */
#include "syntax/lex_markdown.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/lex_c.h"
#include "syntax/lex_diff.h"
#include "syntax/lex_generic.h"
#include "syntax/lex_json.h"
#include "syntax/lex_shell.h"
#include "syntax/lex_toml.h"
#include "syntax/lex_util.h"
#include "syntax/state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t MD_HEADER_LEN = 5;
constexpr uint32_t MD_INNER_MAX = STATE_RECORD_MAX - MD_HEADER_LEN;
constexpr uint32_t MD_FENCE_MIN = 3;
constexpr uint32_t MD_LANG_MAX = 16;
constexpr uint32_t MD_HEADING_MAX = 6;
constexpr uint32_t MD_SCAN_MAX = 2048;

typedef enum : uint8_t {
    MD_MODE_TEXT = 0,
    MD_MODE_FENCE,
    MD_MODE_COMMENT,
} MdMode;

constexpr uint8_t MD_MODE_LAST = MD_MODE_COMMENT;

typedef struct {
    MdMode mode;
    uint8_t fence_char;
    uint8_t fence_len;
    LexerKind lang;
    uint8_t inner_len;
    uint8_t inner[MD_INNER_MAX];
} MdState;

typedef struct {
    StateTable* table;
    ByteSlice line;
    uint32_t n;
    LexOut* out;
    MdState st;
} MdCtx;

static MdState decode_state(const StateTable* table, LineState in) {
    MdState st = { .mode = MD_MODE_TEXT, .lang = LEXER_PLAIN };
    ByteSlice rec = state_table_get(table, in);
    if (rec.len < MD_HEADER_LEN || rec.ptr[0] > MD_MODE_LAST) {
        return st;
    }
    if (rec.ptr[0] == MD_MODE_COMMENT) {
        st.mode = MD_MODE_COMMENT;
        return st;
    }
    bool valid = (rec.ptr[2] == '`' || rec.ptr[2] == '~') && rec.ptr[3] >= MD_FENCE_MIN
                 && rec.ptr[4] <= LEXER_KIND_LAST && rec.ptr[4] != LEXER_MARKDOWN;
    if (!valid) {
        return st;
    }
    st.mode = MD_MODE_FENCE;
    st.fence_char = rec.ptr[2];
    st.fence_len = rec.ptr[3];
    st.lang = (LexerKind)rec.ptr[4];
    st.inner_len = u8_from_u64(rec.len - MD_HEADER_LEN);
    core_memcpy(st.inner, rec.ptr + MD_HEADER_LEN, st.inner_len);
    return st;
}

static ExecStatus intern_state(StateTable* table, const MdState* st, LineState* out) {
    *out = LINE_STATE_DEFAULT;
    if (st->mode == MD_MODE_TEXT) {
        return STATUS_OK;
    }
    uint8_t rec[STATE_RECORD_MAX] = { 0 };
    uint64_t len = MD_HEADER_LEN;
    rec[0] = st->mode;
    if (st->mode == MD_MODE_FENCE) {
        rec[2] = st->fence_char;
        rec[3] = st->fence_len;
        rec[4] = st->lang;
        core_memcpy(rec + len, st->inner, st->inner_len);
        len += st->inner_len;
    }
    return lex_intern_record(table, rec, len, out);
}

static ExecStatus lex_embedded(
    LexerKind kind,
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    out->state = LINE_STATE_DEFAULT;
    switch (kind) {
    case LEXER_PLAIN:
    case LEXER_MARKDOWN:
        return STATUS_OK;
    case LEXER_C:
        return lex_c_line(table, in, line, out);
    case LEXER_SHELL:
        return lex_shell_line(table, in, line, out);
    case LEXER_DIFF:
        return lex_diff_line(table, in, line, out);
    case LEXER_JSON:
        return lex_json_line(table, in, line, out);
    case LEXER_TOML:
        return lex_toml_line(table, in, line, out);
    case LEXER_PYTHON:
    case LEXER_RUST:
    case LEXER_GO:
    case LEXER_JAVASCRIPT:
    case LEXER_TYPESCRIPT:
    case LEXER_YAML:
    case LEXER_LUA:
    case LEXER_MAKEFILE:
    case LEXER_SQL:
        return lex_generic_line(kind, table, in, line, out);
    }
    return STATUS_OK;
}

static uint32_t run_length(ByteSlice line, uint32_t n, uint32_t from, uint8_t c) {
    uint32_t j = from;
    while (j < n && line.ptr[j] == c) {
        j += 1U;
    }
    return j - from;
}

static bool only_blanks_from(ByteSlice line, uint32_t n, uint32_t from) {
    return lex_skip_blanks(line, from, n) >= n;
}

static LexerKind lang_from_info(ByteSlice line, uint32_t from, uint32_t n) {
    uint32_t i = lex_skip_blanks(line, from, n);
    while (i < n && (line.ptr[i] == '{' || line.ptr[i] == '.')) {
        i += 1U;
    }
    uint8_t name[MD_LANG_MAX];
    uint32_t len = 0;
    while (i < n && !lex_is_blank(line.ptr[i]) && line.ptr[i] != '}' && line.ptr[i] != ',') {
        if (len == MD_LANG_MAX) {
            return LEXER_PLAIN;
        }
        uint8_t c = line.ptr[i];
        name[len] = (c >= 'A' && c <= 'Z') ? u8_from_u32((uint32_t)c + 32U) : c;
        len += 1U;
        i += 1U;
    }
    LexerKind kind = LEXER_PLAIN;
    if (!lexer_from_name(slice_from_parts(name, len), &kind) || kind == LEXER_MARKDOWN) {
        return LEXER_PLAIN;
    }
    return kind;
}

static bool has_all_of(ByteSlice line, uint32_t n, uint32_t from, uint8_t c) {
    uint32_t i = from;
    while (i < n && line.ptr[i] == c) {
        i += 1U;
    }
    return i > from && only_blanks_from(line, n, i);
}

static bool is_thematic_break(ByteSlice line, uint32_t n, uint32_t from) {
    uint8_t c = line.ptr[from];
    if (c != '-' && c != '*' && c != '_') {
        return false;
    }
    uint32_t count = 0;
    for (uint32_t i = from; i < n; i += 1U) {
        if (line.ptr[i] == c) {
            count += 1U;
        } else if (!lex_is_blank(line.ptr[i])) {
            return false;
        }
    }
    return count >= 3U;
}

static ExecStatus lex_fence_line(MdCtx* cx) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t p = lex_skip_blanks(line, 0, n);
    uint32_t run = run_length(line, n, p, cx->st.fence_char);
    if (run >= cx->st.fence_len && only_blanks_from(line, n, p + run)) {
        lex_out_push(cx->out, p, p + run, TOKEN_OPERATOR);
        cx->st.mode = MD_MODE_TEXT;
        return STATUS_OK;
    }
    if (cx->st.lang == LEXER_PLAIN) {
        if (p < n) {
            lex_out_push(cx->out, p, n, TOKEN_CODE);
        }
        return STATUS_OK;
    }
    LineState inner = LINE_STATE_DEFAULT;
    ExecStatus status = lex_intern_record(cx->table, cx->st.inner, cx->st.inner_len, &inner);
    if (status != STATUS_OK) {
        return status;
    }
    status = lex_embedded(cx->st.lang, cx->table, inner, line, cx->out);
    if (status != STATUS_OK) {
        return status;
    }
    ByteSlice next = state_table_get(cx->table, cx->out->state);
    if (next.len > MD_INNER_MAX) {
        cx->st.inner_len = 0;
    } else {
        cx->st.inner_len = u8_from_u64(next.len);
        core_memcpy(cx->st.inner, next.ptr, next.len);
    }
    return STATUS_OK;
}

static bool open_fence(MdCtx* cx, uint32_t p) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint8_t c = line.ptr[p];
    uint32_t run = run_length(line, n, p, c);
    if (run < MD_FENCE_MIN) {
        return false;
    }
    uint32_t info = p + run;
    if (c == '`') {
        for (uint32_t i = info; i < n; i += 1U) {
            if (line.ptr[i] == '`') {
                return false;
            }
        }
    }
    lex_out_push(cx->out, p, info, TOKEN_OPERATOR);
    uint32_t info_start = lex_skip_blanks(line, info, n);
    if (info_start < n) {
        lex_out_push(cx->out, info_start, n, TOKEN_CONSTANT);
    }
    cx->st.mode = MD_MODE_FENCE;
    cx->st.fence_char = c;
    cx->st.fence_len = u8_from_u32(min_u32(run, UINT8_MAX));
    cx->st.lang = lang_from_info(line, info, n);
    cx->st.inner_len = 0;
    return true;
}

static uint32_t find_close(ByteSlice line, uint32_t n, uint32_t from, uint8_t open, uint8_t close) {
    uint32_t depth = 1;
    uint32_t j = from;
    while (j < n) {
        uint8_t c = line.ptr[j];
        if (c == '\\') {
            j += 2U;
            continue;
        }
        if (c == open) {
            depth += 1U;
        } else if (c == close) {
            depth -= 1U;
            if (depth == 0) {
                return j;
            }
        }
        j += 1U;
    }
    return n;
}

static uint32_t lex_link(MdCtx* cx, uint32_t start, uint32_t open, bool at_line_start) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t limit = min_u32(n, start + MD_SCAN_MAX);
    uint32_t close = find_close(line, limit, open + 1U, '[', ']');
    if (close >= limit) {
        return 0;
    }
    uint32_t after = close + 1U;
    if (after < n && (line.ptr[after] == '(' || line.ptr[after] == '[')) {
        uint8_t opener = line.ptr[after];
        uint32_t reach = min_u32(n, after + MD_SCAN_MAX);
        uint32_t end = find_close(line, reach, after + 1U, opener, opener == '(' ? ')' : ']');
        if (end >= reach) {
            return 0;
        }
        lex_out_push(cx->out, start, after, TOKEN_LINK);
        lex_out_push(cx->out, after, end + 1U, TOKEN_STRING);
        return end + 1U;
    }
    if (at_line_start && after < n && line.ptr[after] == ':') {
        lex_out_push(cx->out, start, after, TOKEN_LINK);
        uint32_t dest = lex_skip_blanks(line, after + 1U, n);
        if (dest < n) {
            lex_out_push(cx->out, dest, n, TOKEN_STRING);
        }
        return n;
    }
    return 0;
}

static uint32_t lex_autolink(MdCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t j = i + 1U;
    bool has_scheme = false;
    bool has_at = false;
    while (j < n && !lex_is_blank(line.ptr[j]) && line.ptr[j] != '<' && line.ptr[j] != '>') {
        has_scheme = has_scheme || (line.ptr[j] == ':' && j > i + 1U);
        has_at = has_at || line.ptr[j] == '@';
        j += 1U;
    }
    if (j >= n || line.ptr[j] != '>' || j == i + 1U || (!has_scheme && !has_at)) {
        return 0;
    }
    lex_out_push(cx->out, i, j + 1U, TOKEN_LINK);
    return j + 1U;
}

static uint32_t lex_code_span(MdCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t k = run_length(line, n, i, '`');
    uint32_t limit = min_u32(n, i + MD_SCAN_MAX);
    uint32_t j = i + k;
    while (j < limit) {
        if (line.ptr[j] != '`') {
            j += 1U;
            continue;
        }
        uint32_t m = run_length(line, n, j, '`');
        if (m == k) {
            lex_out_push(cx->out, i, j + k, TOKEN_CODE);
            return j + k;
        }
        j += m;
    }
    return i + k;
}

static uint32_t lex_emphasis(MdCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint8_t c = line.ptr[i];
    uint32_t k = run_length(line, n, i, c);
    uint32_t content = i + k;
    bool intraword = c == '_' && i > 0 && lex_is_alnum(line.ptr[i - 1U]);
    if (k > 3U || content >= n || lex_is_blank(line.ptr[content]) || intraword) {
        return i + k;
    }
    uint32_t limit = min_u32(n, i + MD_SCAN_MAX);
    uint32_t j = content;
    while (j < limit) {
        if (line.ptr[j] == '\\') {
            j += 2U;
            continue;
        }
        if (line.ptr[j] != c) {
            j += 1U;
            continue;
        }
        uint32_t m = run_length(line, n, j, c);
        bool word_after = c == '_' && j + m < n && lex_is_alnum(line.ptr[j + m]);
        if (m == k && j > content && !lex_is_blank(line.ptr[j - 1U]) && !word_after) {
            lex_out_push(cx->out, i, j + k, k == 1U ? TOKEN_EMPHASIS : TOKEN_STRONG);
            return j + k;
        }
        j += m;
    }
    return i + k;
}

static uint32_t lex_html_comment(MdCtx* cx, uint32_t start, uint32_t from) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    for (uint32_t j = from; j + 2U < n; j += 1U) {
        if (line.ptr[j] == '-' && line.ptr[j + 1U] == '-' && line.ptr[j + 2U] == '>') {
            lex_out_push(cx->out, start, j + 3U, TOKEN_COMMENT);
            cx->st.mode = MD_MODE_TEXT;
            return j + 3U;
        }
    }
    if (start < n) {
        lex_out_push(cx->out, start, n, TOKEN_COMMENT);
    }
    cx->st.mode = MD_MODE_COMMENT;
    return n;
}

static bool starts_html_comment(ByteSlice line, uint32_t n, uint32_t i) {
    return i + 3U < n && line.ptr[i + 1U] == '!' && line.ptr[i + 2U] == '-'
           && line.ptr[i + 3U] == '-';
}

static void lex_inline(MdCtx* cx, uint32_t from, bool at_line_start) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t i = from;
    while (i < n) {
        uint8_t c = line.ptr[i];
        uint32_t next = 0;
        switch (c) {
        case '\\':
            next = i + 2U;
            break;
        case '`':
            next = lex_code_span(cx, i);
            break;
        case '*':
        case '_':
            next = lex_emphasis(cx, i);
            break;
        case '[':
            next = lex_link(cx, i, i, at_line_start && i == from);
            break;
        case '!':
            if (i + 1U < n && line.ptr[i + 1U] == '[') {
                next = lex_link(cx, i, i + 1U, false);
            }
            break;
        case '<':
            if (starts_html_comment(line, n, i)) {
                next = lex_html_comment(cx, i, i + 4U);
            } else {
                next = lex_autolink(cx, i);
            }
            break;
        default:
            break;
        }
        i = next > i ? next : i + 1U;
    }
}

static uint32_t list_marker_end(ByteSlice line, uint32_t n, uint32_t i) {
    uint8_t c = line.ptr[i];
    if ((c == '-' || c == '*' || c == '+') && (i + 1U == n || lex_is_blank(line.ptr[i + 1U]))) {
        return i + 1U;
    }
    uint32_t j = i;
    while (j < n && j - i < 9U && lex_is_digit(line.ptr[j])) {
        j += 1U;
    }
    if (j > i && j < n && (line.ptr[j] == '.' || line.ptr[j] == ')')
        && (j + 1U == n || lex_is_blank(line.ptr[j + 1U]))) {
        return j + 1U;
    }
    return i;
}

static void lex_text_line(MdCtx* cx) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t i = lex_skip_blanks(line, 0, n);
    if (i >= n) {
        return;
    }
    uint8_t c = line.ptr[i];
    if (c == '#') {
        uint32_t run = run_length(line, n, i, '#');
        if (run <= MD_HEADING_MAX && (i + run == n || lex_is_blank(line.ptr[i + run]))) {
            lex_out_push(cx->out, i, n, TOKEN_HEADING);
            return;
        }
    }
    if ((c == '`' || c == '~') && open_fence(cx, i)) {
        return;
    }
    if (is_thematic_break(line, n, i)) {
        lex_out_push(cx->out, i, n, TOKEN_OPERATOR);
        return;
    }
    if (c == '=' && has_all_of(line, n, i, '=')) {
        lex_out_push(cx->out, i, n, TOKEN_HEADING);
        return;
    }
    while (i < n && line.ptr[i] == '>') {
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        i = lex_skip_blanks(line, i + 1U, n);
    }
    uint32_t marker = i < n ? list_marker_end(line, n, i) : i;
    if (marker > i) {
        lex_out_push(cx->out, i, marker, TOKEN_OPERATOR);
        i = lex_skip_blanks(line, marker, n);
    }
    lex_inline(cx, i, marker == i);
}

[[nodiscard]] ExecStatus lex_markdown_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    MdCtx cx = {
        .table = table,
        .line = line,
        .n = lex_content_len(line),
        .out = out,
        .st = decode_state(table, in),
    };
    ExecStatus status = STATUS_OK;
    switch (cx.st.mode) {
    case MD_MODE_TEXT:
        lex_text_line(&cx);
        break;
    case MD_MODE_FENCE:
        status = lex_fence_line(&cx);
        break;
    case MD_MODE_COMMENT: {
        uint32_t end = lex_html_comment(&cx, 0, 0);
        if (cx.st.mode == MD_MODE_TEXT) {
            lex_inline(&cx, end, false);
        }
        break;
    }
    }
    if (status != STATUS_OK) {
        return status;
    }
    return intern_state(table, &cx.st, &out->state);
}
