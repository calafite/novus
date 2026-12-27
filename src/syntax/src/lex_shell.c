/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#include "lex_shell.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "lex_util.h"
#include "state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t HEREDOC_TERM_MAX = 32;
constexpr uint32_t SH_HEADER_LEN = 2;
constexpr uint32_t SH_NONE = UINT32_MAX;

typedef enum : uint8_t {
    SH_MODE_CODE = 0,
    SH_MODE_SQUOTE,
    SH_MODE_DQUOTE,
    SH_MODE_HEREDOC,
} ShMode;

constexpr uint8_t SH_MODE_LAST = SH_MODE_HEREDOC;
constexpr uint8_t SH_FLAG_STRIP_TABS = 1U << 0;
constexpr uint8_t SH_FLAG_RAW = 1U << 1;

typedef struct {
    ShMode mode;
    uint8_t flags;
    uint8_t term_len;
    uint8_t term[HEREDOC_TERM_MAX];
} ShState;

typedef struct {
    ByteSlice line;
    uint32_t n;
    LexOut* out;
    ShState st;
    ShState pending;
    bool has_pending;
    bool cmd_pos;
    bool fn_name;
    bool decl;
    bool backtick;
    uint8_t in_wait;
    uint32_t arith;
    uint32_t assign_end;
} ShCtx;

typedef struct {
    uint8_t text[HEREDOC_TERM_MAX];
    uint32_t len;
    uint32_t end;
    bool quoted;
    bool too_long;
} Delim;

static const char* const KEYWORDS[] = {
    "!",     "case",   "coproc", "do",   "done",   "elif", "else", "esac", "fi", "for",
    "function", "if",  "select", "then", "time",   "until", "while", "{",    "}",
};

static const char* const BUILTINS[] = {
    ".",       ":",      "[",       "[[",      "alias",  "bg",       "bind",     "break",
    "builtin", "caller", "cd",      "command", "compgen", "complete", "continue", "declare",
    "dirs",    "disown", "echo",    "enable",  "eval",   "exec",     "exit",     "export",
    "false",   "fc",     "fg",      "getopts", "hash",   "help",     "history",  "jobs",
    "kill",    "let",    "local",   "logout",  "popd",   "printf",   "pushd",    "pwd",
    "read",    "readarray", "readonly", "return", "set", "shift",    "shopt",    "source",
    "suspend", "test",   "times",   "trap",    "true",   "type",     "typeset",  "ulimit",
    "umask",   "unalias", "unset",  "wait",
};

static const char* const DECLARATIONS[] = {
    "declare", "export", "local", "readonly", "typeset",
};

static const char* const INTERPRETERS[] = {
    "ash", "bash", "dash", "ksh", "mksh", "pdksh", "sh", "zsh",
};

constexpr uint32_t KEYWORD_COUNT = (uint32_t)(sizeof(KEYWORDS) / sizeof(KEYWORDS[0]));
constexpr uint32_t BUILTIN_COUNT = (uint32_t)(sizeof(BUILTINS) / sizeof(BUILTINS[0]));
constexpr uint32_t DECLARATION_COUNT = (uint32_t)(sizeof(DECLARATIONS) / sizeof(DECLARATIONS[0]));
constexpr uint32_t INTERPRETER_COUNT = (uint32_t)(sizeof(INTERPRETERS) / sizeof(INTERPRETERS[0]));

static bool in_table(const char* const* table, uint32_t count, ByteSlice word) {
    for (uint32_t i = 0; i < count; i += 1U) {
        if (slice_eq(word, slice_from_cstr(table[i]))) {
            return true;
        }
    }
    return false;
}

static bool is_meta(uint8_t c) {
    switch (c) {
    case ';':
    case '&':
    case '|':
    case '<':
    case '>':
    case '(':
    case ')':
        return true;
    default:
        return false;
    }
}

static bool is_word_stop(uint8_t c) {
    return lex_is_blank(c) || is_meta(c) || c == '\'' || c == '"' || c == '`' || c == '$';
}

static bool is_name_start(uint8_t c) {
    return lex_is_alpha(c) || c == '_';
}

static bool is_name_char(uint8_t c) {
    return is_name_start(c) || lex_is_digit(c);
}

static bool is_special_param(uint8_t c) {
    switch (c) {
    case '@':
    case '*':
    case '#':
    case '?':
    case '$':
    case '!':
    case '-':
        return true;
    default:
        return false;
    }
}

static ShState decode_state(const StateTable* table, LineState in) {
    ShState st = { .mode = SH_MODE_CODE };
    ByteSlice rec = state_table_get(table, in);
    if (rec.len < SH_HEADER_LEN || rec.ptr[0] > SH_MODE_LAST) {
        return st;
    }
    st.mode = (ShMode)rec.ptr[0];
    st.flags = rec.ptr[1];
    if (st.mode != SH_MODE_HEREDOC) {
        return st;
    }
    ByteSlice payload = slice_drop(rec, SH_HEADER_LEN);
    if (payload.len == 0 || payload.len > HEREDOC_TERM_MAX) {
        st.mode = SH_MODE_CODE;
        return st;
    }
    st.term_len = u8_from_u64(payload.len);
    core_memcpy(st.term, payload.ptr, payload.len);
    return st;
}

static ExecStatus intern_state(StateTable* table, const ShState* st, LineState* out) {
    *out = LINE_STATE_DEFAULT;
    if (st->mode == SH_MODE_CODE) {
        return STATUS_OK;
    }
    uint8_t rec[SH_HEADER_LEN + HEREDOC_TERM_MAX];
    rec[0] = st->mode;
    rec[1] = 0;
    uint64_t len = SH_HEADER_LEN;
    if (st->mode == SH_MODE_HEREDOC) {
        rec[1] = st->flags;
        core_memcpy(rec + len, st->term, st->term_len);
        len += st->term_len;
    }
    return lex_intern_record(table, rec, len, out);
}

static uint32_t close_depth(
    ByteSlice line,
    uint32_t n,
    uint32_t from,
    uint8_t open,
    uint8_t close
) {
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
                return j + 1U;
            }
        }
        j += 1U;
    }
    return n;
}

static uint32_t expansion_end(ByteSlice line, uint32_t n, uint32_t i) {
    if (i + 1U >= n) {
        return i;
    }
    uint8_t c = line.ptr[i + 1U];
    if (c == '{') {
        return close_depth(line, n, i + 2U, '{', '}');
    }
    if (c == '(') {
        return close_depth(line, n, i + 2U, '(', ')');
    }
    if (is_name_start(c)) {
        uint32_t j = i + 2U;
        while (j < n && is_name_char(line.ptr[j])) {
            j += 1U;
        }
        return j;
    }
    if (lex_is_digit(c) || is_special_param(c)) {
        return i + 2U;
    }
    return i;
}

static uint32_t backtick_end(ByteSlice line, uint32_t n, uint32_t i) {
    uint32_t j = i + 1U;
    while (j < n) {
        if (line.ptr[j] == '\\') {
            j += 2U;
            continue;
        }
        if (line.ptr[j] == '`') {
            return j + 1U;
        }
        j += 1U;
    }
    return n;
}

static bool at_word_start(ByteSlice line, uint32_t i) {
    if (i == 0) {
        return true;
    }
    uint8_t prev = line.ptr[i - 1U];
    return lex_is_blank(prev) || is_meta(prev);
}

static void note_word(ShCtx* cx) {
    cx->cmd_pos = false;
    if (cx->in_wait == 1U) {
        cx->in_wait = 2U;
    } else if (cx->in_wait == 2U) {
        cx->in_wait = 0;
    }
}

static void note_separator(ShCtx* cx) {
    cx->cmd_pos = true;
    cx->in_wait = 0;
    cx->decl = false;
    cx->fn_name = false;
}

static bool lex_quoted_body(
    ShCtx* cx,
    uint32_t seg_start,
    uint32_t from,
    uint8_t quote,
    uint32_t* end
) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t seg = seg_start;
    uint32_t i = from;
    while (i < n) {
        uint8_t c = line.ptr[i];
        if (c == '\\') {
            i += 2U;
            continue;
        }
        if (quote != 0 && c == quote) {
            lex_out_push(cx->out, seg, i + 1U, TOKEN_STRING);
            *end = i + 1U;
            return true;
        }
        uint32_t expansion_to = i;
        if (c == '$') {
            expansion_to = expansion_end(line, n, i);
        } else if (c == '`') {
            expansion_to = backtick_end(line, n, i);
        }
        if (expansion_to > i) {
            if (seg < i) {
                lex_out_push(cx->out, seg, i, TOKEN_STRING);
            }
            lex_out_push(cx->out, i, expansion_to, TOKEN_VARIABLE);
            seg = expansion_to;
            i = expansion_to;
            continue;
        }
        i += 1U;
    }
    if (seg < n) {
        lex_out_push(cx->out, seg, n, TOKEN_STRING);
    }
    *end = n;
    return false;
}

static uint32_t lex_squote(ShCtx* cx, uint32_t start, uint32_t from) {
    for (uint32_t j = from; j < cx->n; j += 1U) {
        if (cx->line.ptr[j] == '\'') {
            lex_out_push(cx->out, start, j + 1U, TOKEN_STRING);
            cx->st.mode = SH_MODE_CODE;
            note_word(cx);
            return j + 1U;
        }
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, TOKEN_STRING);
    }
    cx->st.mode = SH_MODE_SQUOTE;
    return cx->n;
}

static uint32_t lex_dquote(ShCtx* cx, uint32_t start, uint32_t from) {
    uint32_t end = cx->n;
    bool closed = lex_quoted_body(cx, start, from, '"', &end);
    cx->st.mode = closed ? SH_MODE_CODE : SH_MODE_DQUOTE;
    if (closed) {
        note_word(cx);
    }
    return end;
}

static uint32_t lex_dollar(ShCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    if (i + 2U < n && line.ptr[i + 1U] == '(' && line.ptr[i + 2U] == '(') {
        lex_out_push(cx->out, i, i + 3U, TOKEN_OPERATOR);
        cx->arith += 2U;
        cx->cmd_pos = false;
        return i + 3U;
    }
    if (i + 1U < n && line.ptr[i + 1U] == '(') {
        lex_out_push(cx->out, i, i + 2U, TOKEN_OPERATOR);
        if (cx->arith > 0) {
            cx->arith += 1U;
        }
        note_separator(cx);
        return i + 2U;
    }
    uint32_t end = expansion_end(line, n, i);
    if (end > i) {
        lex_out_push(cx->out, i, end, TOKEN_VARIABLE);
        note_word(cx);
        return end;
    }
    note_word(cx);
    return i + 1U;
}

static Delim parse_delim(ByteSlice line, uint32_t n, uint32_t from) {
    Delim d = { .end = from };
    uint32_t i = from;
    while (i < n) {
        uint8_t c = line.ptr[i];
        if (lex_is_blank(c) || is_meta(c)) {
            break;
        }
        uint8_t literal = c;
        if (c == '\'' || c == '"') {
            d.quoted = true;
            i += 1U;
            while (i < n && line.ptr[i] != c) {
                uint8_t inner = line.ptr[i];
                if (c == '"' && inner == '\\' && i + 1U < n) {
                    i += 1U;
                    inner = line.ptr[i];
                }
                if (d.len < HEREDOC_TERM_MAX) {
                    d.text[d.len] = inner;
                    d.len += 1U;
                } else {
                    d.too_long = true;
                }
                i += 1U;
            }
            i = i < n ? i + 1U : i;
            continue;
        }
        if (c == '\\') {
            d.quoted = true;
            i += 1U;
            if (i >= n) {
                break;
            }
            literal = line.ptr[i];
        }
        if (d.len < HEREDOC_TERM_MAX) {
            d.text[d.len] = literal;
            d.len += 1U;
        } else {
            d.too_long = true;
        }
        i += 1U;
    }
    d.end = i;
    return d;
}

static uint32_t lex_heredoc_open(ShCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t op_end = i + 2U;
    bool strip = false;
    if (op_end < n && line.ptr[op_end] == '-') {
        strip = true;
        op_end += 1U;
    }
    lex_out_push(cx->out, i, op_end, TOKEN_OPERATOR);
    uint32_t word_start = lex_skip_blanks(line, op_end, n);
    Delim d = parse_delim(line, n, word_start);
    if (d.end == word_start) {
        return op_end;
    }
    lex_out_push(cx->out, word_start, d.end, TOKEN_CONSTANT);
    if (!cx->has_pending && d.len > 0 && !d.too_long) {
        cx->has_pending = true;
        cx->pending = (ShState){ .mode = SH_MODE_HEREDOC, .term_len = u8_from_u32(d.len) };
        cx->pending.flags = u8_from_u32(
            (strip ? SH_FLAG_STRIP_TABS : 0U) | (d.quoted ? SH_FLAG_RAW : 0U)
        );
        core_memcpy(cx->pending.term, d.text, d.len);
    }
    return d.end;
}

static uint32_t lex_operator(ShCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint8_t c = line.ptr[i];
    uint8_t next = i + 1U < n ? line.ptr[i + 1U] : 0;
    switch (c) {
    case '<':
        if (next == '<') {
            if (i + 2U < n && line.ptr[i + 2U] == '<') {
                lex_out_push(cx->out, i, i + 3U, TOKEN_OPERATOR);
                return i + 3U;
            }
            if (cx->arith == 0) {
                return lex_heredoc_open(cx, i);
            }
            lex_out_push(cx->out, i, i + 2U, TOKEN_OPERATOR);
            return i + 2U;
        }
        if (next == '(') {
            lex_out_push(cx->out, i, i + 2U, TOKEN_OPERATOR);
            note_separator(cx);
            return i + 2U;
        }
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        return i + 1U;
    case '>':
        if (next == '(') {
            lex_out_push(cx->out, i, i + 2U, TOKEN_OPERATOR);
            note_separator(cx);
            return i + 2U;
        }
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        return i + 1U;
    case '(':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        if (cx->arith > 0) {
            cx->arith += 1U;
        } else if (next == '(' && cx->cmd_pos) {
            lex_out_push(cx->out, i + 1U, i + 2U, TOKEN_OPERATOR);
            cx->arith = 2U;
            cx->cmd_pos = false;
            return i + 2U;
        }
        note_separator(cx);
        return i + 1U;
    case ')':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        if (cx->arith > 0) {
            cx->arith -= 1U;
        }
        note_separator(cx);
        return i + 1U;
    case '&':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        if (i > 0 && (line.ptr[i - 1U] == '>' || line.ptr[i - 1U] == '<')) {
            return i + 1U;
        }
        note_separator(cx);
        return i + 1U;
    default:
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        note_separator(cx);
        return i + 1U;
    }
}

static uint32_t scan_word(ByteSlice line, uint32_t n, uint32_t i) {
    uint32_t j = i;
    while (j < n && !is_word_stop(line.ptr[j])) {
        if (line.ptr[j] == '\\') {
            j = min_u32(j + 2U, n);
        } else {
            j += 1U;
        }
    }
    return j;
}

static bool is_number_word(ByteSlice word) {
    if (word.len == 0) {
        return false;
    }
    if (word.len > 2U && word.ptr[0] == '0' && (word.ptr[1] == 'x' || word.ptr[1] == 'X')) {
        for (uint64_t k = 2; k < word.len; k += 1U) {
            if (!lex_is_hex_digit(word.ptr[k])) {
                return false;
            }
        }
        return true;
    }
    for (uint64_t k = 0; k < word.len; k += 1U) {
        if (!lex_is_digit(word.ptr[k])) {
            return false;
        }
    }
    return true;
}

static bool is_all_digits(ByteSlice word) {
    for (uint64_t k = 0; k < word.len; k += 1U) {
        if (!lex_is_digit(word.ptr[k])) {
            return false;
        }
    }
    return word.len > 0;
}

static bool is_function_definition(ShCtx* cx, uint32_t after_word) {
    uint32_t k = lex_skip_blanks(cx->line, after_word, cx->n);
    if (k >= cx->n || cx->line.ptr[k] != '(') {
        return false;
    }
    k = lex_skip_blanks(cx->line, k + 1U, cx->n);
    return k < cx->n && cx->line.ptr[k] == ')';
}

static uint32_t assignment_eq(ByteSlice line, uint32_t i, uint32_t j) {
    if (!is_name_start(line.ptr[i])) {
        return 0;
    }
    uint32_t k = i + 1U;
    while (k < j && is_name_char(line.ptr[k])) {
        k += 1U;
    }
    if (k < j && line.ptr[k] == '+') {
        k += 1U;
    }
    if (k < j && line.ptr[k] == '=') {
        return k;
    }
    return 0;
}

static uint32_t lex_assignment(ShCtx* cx, uint32_t i, uint32_t eq) {
    uint32_t var_end = cx->line.ptr[eq - 1U] == '+' ? eq - 1U : eq;
    lex_out_push(cx->out, i, var_end, TOKEN_VARIABLE);
    lex_out_push(cx->out, var_end, eq + 1U, TOKEN_OPERATOR);
    cx->assign_end = eq + 1U;
    return eq + 1U;
}

static uint32_t lex_keyword_or_builtin(ShCtx* cx, uint32_t i, uint32_t j, ByteSlice word) {
    if (cx->in_wait == 2U && slice_eq(word, slice_from_cstr("in"))) {
        lex_out_push(cx->out, i, j, TOKEN_KEYWORD);
        cx->in_wait = 0;
        cx->cmd_pos = false;
        return j;
    }
    if (cx->cmd_pos && in_table(KEYWORDS, KEYWORD_COUNT, word)) {
        lex_out_push(cx->out, i, j, TOKEN_KEYWORD);
        bool opens_name = slice_eq(word, slice_from_cstr("for"))
            || slice_eq(word, slice_from_cstr("select"))
            || slice_eq(word, slice_from_cstr("case"));
        bool closes = slice_eq(word, slice_from_cstr("fi"))
            || slice_eq(word, slice_from_cstr("esac"))
            || slice_eq(word, slice_from_cstr("done")) || slice_eq(word, slice_from_cstr("}"));
        cx->in_wait = opens_name ? 1U : 0;
        cx->fn_name = slice_eq(word, slice_from_cstr("function"));
        cx->cmd_pos = !(opens_name || closes || cx->fn_name);
        return j;
    }
    return 0;
}

static uint32_t lex_word(ShCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t j = scan_word(line, cx->n, i);
    ByteSlice word = slice_sub(line, i, j);
    bool value_of_assignment = i == cx->assign_end;
    if (!value_of_assignment && (cx->cmd_pos || cx->decl)) {
        uint32_t eq = assignment_eq(line, i, j);
        if (eq > 0) {
            return lex_assignment(cx, i, eq);
        }
    }
    if (cx->fn_name) {
        lex_out_push(cx->out, i, j, TOKEN_FUNCTION);
        cx->fn_name = false;
        cx->cmd_pos = true;
        return j;
    }
    if (value_of_assignment) {
        if (is_number_word(word)) {
            lex_out_push(cx->out, i, j, TOKEN_NUMBER);
        }
        return j;
    }
    if (is_all_digits(word) && j < cx->n && (line.ptr[j] == '<' || line.ptr[j] == '>')) {
        lex_out_push(cx->out, i, j, TOKEN_OPERATOR);
        return j;
    }
    uint32_t keyword_end = lex_keyword_or_builtin(cx, i, j, word);
    if (keyword_end != 0) {
        return keyword_end;
    }
    if (cx->cmd_pos && is_function_definition(cx, j)) {
        lex_out_push(cx->out, i, j, TOKEN_FUNCTION);
        cx->cmd_pos = false;
        return j;
    }
    if (cx->cmd_pos && in_table(BUILTINS, BUILTIN_COUNT, word)) {
        lex_out_push(cx->out, i, j, TOKEN_FUNCTION);
        cx->decl = in_table(DECLARATIONS, DECLARATION_COUNT, word);
        note_word(cx);
        return j;
    }
    if (slice_eq(word, slice_from_cstr("]")) || slice_eq(word, slice_from_cstr("]]"))) {
        lex_out_push(cx->out, i, j, TOKEN_FUNCTION);
    } else if (is_number_word(word)) {
        lex_out_push(cx->out, i, j, TOKEN_NUMBER);
    }
    note_word(cx);
    return j;
}

static uint32_t lex_code_token(ShCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint8_t c = line.ptr[i];
    bool after_assignment = i == cx->assign_end;
    uint32_t next = i + 1U;
    if (lex_is_blank(c)) {
        return next;
    }
    if (c == '#' && at_word_start(line, i)) {
        lex_out_push(cx->out, i, cx->n, TOKEN_COMMENT);
        return cx->n;
    }
    if (c == '\'') {
        next = lex_squote(cx, i, i + 1U);
    } else if (c == '"') {
        next = lex_dquote(cx, i, i + 1U);
    } else if (c == '$') {
        next = lex_dollar(cx, i);
    } else if (c == '`') {
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        cx->backtick = !cx->backtick;
        if (cx->backtick) {
            note_separator(cx);
        } else {
            note_word(cx);
        }
    } else if (is_meta(c)) {
        next = lex_operator(cx, i);
    } else {
        next = lex_word(cx, i);
    }
    if (after_assignment && next > i) {
        cx->cmd_pos = true;
    }
    return next;
}

static void lex_heredoc_line(ShCtx* cx) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t i = 0;
    if ((cx->st.flags & SH_FLAG_STRIP_TABS) != 0) {
        while (i < n && line.ptr[i] == '\t') {
            i += 1U;
        }
    }
    ByteSlice term = slice_from_parts(cx->st.term, cx->st.term_len);
    if (slice_eq(slice_sub(line, i, n), term)) {
        lex_out_push(cx->out, i, n, TOKEN_CONSTANT);
        cx->st.mode = SH_MODE_CODE;
        return;
    }
    if (n == 0) {
        return;
    }
    if ((cx->st.flags & SH_FLAG_RAW) != 0) {
        lex_out_push(cx->out, 0, n, TOKEN_STRING);
        return;
    }
    uint32_t end = n;
    (void)lex_quoted_body(cx, 0, 0, 0, &end);
}

[[nodiscard]] ExecStatus lex_shell_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    ShCtx cx = {
        .line = line,
        .n = lex_content_len(line),
        .out = out,
        .st = decode_state(table, in),
        .cmd_pos = true,
        .assign_end = SH_NONE,
    };
    if (cx.st.mode == SH_MODE_HEREDOC) {
        lex_heredoc_line(&cx);
    } else {
        uint32_t i = 0;
        while (i < cx.n) {
            switch (cx.st.mode) {
            case SH_MODE_CODE:
                i = lex_code_token(&cx, i);
                break;
            case SH_MODE_SQUOTE:
                i = lex_squote(&cx, i, i);
                break;
            case SH_MODE_DQUOTE:
                i = lex_dquote(&cx, i, i);
                break;
            case SH_MODE_HEREDOC:
                i = cx.n;
                break;
            }
        }
        if (cx.st.mode == SH_MODE_CODE && cx.has_pending) {
            cx.st = cx.pending;
        }
    }
    return intern_state(table, &cx.st, &out->state);
}

static ByteSlice word_at(ByteSlice text, uint64_t* pos) {
    uint64_t i = *pos;
    while (i < text.len && (text.ptr[i] == ' ' || text.ptr[i] == '\t')) {
        i += 1U;
    }
    uint64_t start = i;
    while (i < text.len && text.ptr[i] != ' ' && text.ptr[i] != '\t' && text.ptr[i] != '\r') {
        i += 1U;
    }
    *pos = i;
    return slice_sub(text, start, i);
}

static ByteSlice base_name(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    return slice_drop(path, base);
}

bool lex_shell_is_interpreter(ByteSlice name) {
    return in_table(INTERPRETERS, INTERPRETER_COUNT, name);
}

ByteSlice lex_shell_interpreter(ByteSlice first_line) {
    if (first_line.len < 3U || first_line.ptr[0] != '#' || first_line.ptr[1] != '!') {
        return slice_empty();
    }
    uint64_t pos = 2;
    ByteSlice prog = base_name(word_at(first_line, &pos));
    if (!slice_eq(prog, slice_from_cstr("env"))) {
        return prog;
    }
    for (;;) {
        ByteSlice arg = word_at(first_line, &pos);
        if (arg.len == 0) {
            return slice_empty();
        }
        bool is_option = arg.ptr[0] == '-';
        bool is_assignment = false;
        for (uint64_t i = 0; i < arg.len; i += 1U) {
            if (arg.ptr[i] == '=') {
                is_assignment = i > 0;
                break;
            }
        }
        if (!is_option && !is_assignment) {
            return base_name(arg);
        }
    }
}
