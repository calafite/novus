/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#include "lex_c.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t RAW_DELIM_MAX = 16;
constexpr uint32_t STATE_HEADER_LEN = 2;

typedef enum : uint8_t {
    C_MODE_CODE = 0,
    C_MODE_BLOCK,
    C_MODE_STRING,
    C_MODE_RAW,
    C_MODE_LINE_COMMENT,
} CMode;

constexpr uint8_t C_MODE_LAST = C_MODE_LINE_COMMENT;

typedef struct {
    CMode mode;
    bool directive;
    uint8_t quote;
    uint8_t delim_len;
    uint8_t delim[RAW_DELIM_MAX];
} CState;

typedef struct {
    const char* text;
    uint8_t len;
    TokenKind kind;
} WordEntry;

static const WordEntry WORDS[] = {
    { "NULL", 4, TOKEN_CONSTANT },
    { "_Alignas", 8, TOKEN_KEYWORD },
    { "_Alignof", 8, TOKEN_KEYWORD },
    { "_Atomic", 7, TOKEN_KEYWORD },
    { "_BitInt", 7, TOKEN_TYPE },
    { "_Bool", 5, TOKEN_TYPE },
    { "_Complex", 8, TOKEN_TYPE },
    { "_Decimal128", 11, TOKEN_TYPE },
    { "_Decimal32", 10, TOKEN_TYPE },
    { "_Decimal64", 10, TOKEN_TYPE },
    { "_Generic", 8, TOKEN_KEYWORD },
    { "_Imaginary", 10, TOKEN_TYPE },
    { "_Noreturn", 9, TOKEN_KEYWORD },
    { "_Static_assert", 14, TOKEN_KEYWORD },
    { "_Thread_local", 13, TOKEN_KEYWORD },
    { "__asm__", 7, TOKEN_KEYWORD },
    { "__attribute__", 13, TOKEN_KEYWORD },
    { "__declspec", 10, TOKEN_KEYWORD },
    { "__extension__", 13, TOKEN_KEYWORD },
    { "__inline", 8, TOKEN_KEYWORD },
    { "__inline__", 10, TOKEN_KEYWORD },
    { "__int128", 8, TOKEN_TYPE },
    { "__restrict", 10, TOKEN_KEYWORD },
    { "__restrict__", 12, TOKEN_KEYWORD },
    { "__typeof__", 10, TOKEN_KEYWORD },
    { "alignas", 7, TOKEN_KEYWORD },
    { "alignof", 7, TOKEN_KEYWORD },
    { "asm", 3, TOKEN_KEYWORD },
    { "auto", 4, TOKEN_KEYWORD },
    { "bool", 4, TOKEN_TYPE },
    { "break", 5, TOKEN_KEYWORD },
    { "case", 4, TOKEN_KEYWORD },
    { "catch", 5, TOKEN_KEYWORD },
    { "char", 4, TOKEN_TYPE },
    { "char16_t", 8, TOKEN_TYPE },
    { "char32_t", 8, TOKEN_TYPE },
    { "char8_t", 7, TOKEN_TYPE },
    { "class", 5, TOKEN_KEYWORD },
    { "co_await", 8, TOKEN_KEYWORD },
    { "co_return", 9, TOKEN_KEYWORD },
    { "co_yield", 8, TOKEN_KEYWORD },
    { "concept", 7, TOKEN_KEYWORD },
    { "const", 5, TOKEN_KEYWORD },
    { "const_cast", 10, TOKEN_KEYWORD },
    { "consteval", 9, TOKEN_KEYWORD },
    { "constexpr", 9, TOKEN_KEYWORD },
    { "constinit", 9, TOKEN_KEYWORD },
    { "continue", 8, TOKEN_KEYWORD },
    { "decltype", 8, TOKEN_KEYWORD },
    { "default", 7, TOKEN_KEYWORD },
    { "defined", 7, TOKEN_KEYWORD },
    { "delete", 6, TOKEN_KEYWORD },
    { "do", 2, TOKEN_KEYWORD },
    { "double", 6, TOKEN_TYPE },
    { "dynamic_cast", 12, TOKEN_KEYWORD },
    { "else", 4, TOKEN_KEYWORD },
    { "enum", 4, TOKEN_KEYWORD },
    { "explicit", 8, TOKEN_KEYWORD },
    { "extern", 6, TOKEN_KEYWORD },
    { "false", 5, TOKEN_CONSTANT },
    { "float", 5, TOKEN_TYPE },
    { "for", 3, TOKEN_KEYWORD },
    { "friend", 6, TOKEN_KEYWORD },
    { "goto", 4, TOKEN_KEYWORD },
    { "if", 2, TOKEN_KEYWORD },
    { "inline", 6, TOKEN_KEYWORD },
    { "int", 3, TOKEN_TYPE },
    { "long", 4, TOKEN_TYPE },
    { "mutable", 7, TOKEN_KEYWORD },
    { "namespace", 9, TOKEN_KEYWORD },
    { "new", 3, TOKEN_KEYWORD },
    { "noexcept", 8, TOKEN_KEYWORD },
    { "nullptr", 7, TOKEN_CONSTANT },
    { "operator", 8, TOKEN_KEYWORD },
    { "private", 7, TOKEN_KEYWORD },
    { "protected", 9, TOKEN_KEYWORD },
    { "public", 6, TOKEN_KEYWORD },
    { "register", 8, TOKEN_KEYWORD },
    { "reinterpret_cast", 16, TOKEN_KEYWORD },
    { "requires", 8, TOKEN_KEYWORD },
    { "restrict", 8, TOKEN_KEYWORD },
    { "return", 6, TOKEN_KEYWORD },
    { "short", 5, TOKEN_TYPE },
    { "signed", 6, TOKEN_TYPE },
    { "sizeof", 6, TOKEN_KEYWORD },
    { "static", 6, TOKEN_KEYWORD },
    { "static_assert", 13, TOKEN_KEYWORD },
    { "static_cast", 11, TOKEN_KEYWORD },
    { "struct", 6, TOKEN_KEYWORD },
    { "switch", 6, TOKEN_KEYWORD },
    { "template", 8, TOKEN_KEYWORD },
    { "this", 4, TOKEN_KEYWORD },
    { "thread_local", 12, TOKEN_KEYWORD },
    { "throw", 5, TOKEN_KEYWORD },
    { "true", 4, TOKEN_CONSTANT },
    { "try", 3, TOKEN_KEYWORD },
    { "typedef", 7, TOKEN_KEYWORD },
    { "typeid", 6, TOKEN_KEYWORD },
    { "typename", 8, TOKEN_KEYWORD },
    { "typeof", 6, TOKEN_KEYWORD },
    { "typeof_unqual", 13, TOKEN_KEYWORD },
    { "union", 5, TOKEN_KEYWORD },
    { "unsigned", 8, TOKEN_TYPE },
    { "using", 5, TOKEN_KEYWORD },
    { "virtual", 7, TOKEN_KEYWORD },
    { "void", 4, TOKEN_TYPE },
    { "volatile", 8, TOKEN_KEYWORD },
    { "wchar_t", 7, TOKEN_TYPE },
    { "while", 5, TOKEN_KEYWORD },
};

constexpr uint32_t WORD_COUNT = (uint32_t)(sizeof(WORDS) / sizeof(WORDS[0]));

static bool is_digit(uint8_t c) {
    return c >= '0' && c <= '9';
}

static bool is_alpha(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_ident_start(uint8_t c) {
    return is_alpha(c) || c == '_' || c == '$' || c >= 0x80U;
}

static bool is_ident_char(uint8_t c) {
    return is_ident_start(c) || is_digit(c);
}

static bool is_blank(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

static bool is_operator(uint8_t c) {
    switch (c) {
    case '+':
    case '-':
    case '*':
    case '/':
    case '%':
    case '=':
    case '<':
    case '>':
    case '!':
    case '&':
    case '|':
    case '^':
    case '~':
    case '?':
    case ':':
    case '#':
        return true;
    default:
        return false;
    }
}

static CState decode_state(const StateTable* table, LineState in) {
    CState st = { .mode = C_MODE_CODE };
    ByteSlice rec = state_table_get(table, in);
    if (rec.len < STATE_HEADER_LEN || rec.ptr[0] > C_MODE_LAST) {
        return st;
    }
    st.mode = (CMode)rec.ptr[0];
    st.directive = rec.ptr[1] != 0;
    ByteSlice payload = slice_drop(rec, STATE_HEADER_LEN);
    switch (st.mode) {
    case C_MODE_STRING:
        if (payload.len < 1U) {
            st.mode = C_MODE_CODE;
            return st;
        }
        st.quote = payload.ptr[0];
        break;
    case C_MODE_RAW:
        if (payload.len > RAW_DELIM_MAX) {
            st.mode = C_MODE_CODE;
            return st;
        }
        st.delim_len = u8_from_u64(payload.len);
        for (uint64_t i = 0; i < payload.len; i += 1U) {
            st.delim[i] = payload.ptr[i];
        }
        break;
    case C_MODE_CODE:
    case C_MODE_BLOCK:
    case C_MODE_LINE_COMMENT:
        break;
    }
    return st;
}

static ExecStatus intern_state(StateTable* table, const CState* st, LineState* out) {
    *out = LINE_STATE_DEFAULT;
    if (st->mode == C_MODE_CODE && !st->directive) {
        return STATUS_OK;
    }
    uint8_t rec[STATE_HEADER_LEN + RAW_DELIM_MAX];
    uint64_t len = STATE_HEADER_LEN;
    rec[0] = st->mode;
    rec[1] = u8_from_u32(st->directive ? 1U : 0U);
    switch (st->mode) {
    case C_MODE_STRING:
        rec[len] = st->quote;
        len += 1U;
        break;
    case C_MODE_RAW:
        for (uint8_t i = 0; i < st->delim_len; i += 1U) {
            rec[len] = st->delim[i];
            len += 1U;
        }
        break;
    case C_MODE_CODE:
    case C_MODE_BLOCK:
    case C_MODE_LINE_COMMENT:
        break;
    }
    ExecStatus status = state_table_intern(table, slice_from_parts(rec, len), out);
    if (status == STATUS_ERR_OVERFLOW) {
        *out = LINE_STATE_DEFAULT;
        return STATUS_OK;
    }
    return status;
}

static int32_t compare_word(ByteSlice word, const WordEntry* entry) {
    uint64_t common = min_u64(word.len, entry->len);
    for (uint64_t i = 0; i < common; i += 1U) {
        uint8_t a = word.ptr[i];
        uint8_t b = (uint8_t)entry->text[i];
        if (a != b) {
            return a < b ? -1 : 1;
        }
    }
    if (word.len == entry->len) {
        return 0;
    }
    return word.len < entry->len ? -1 : 1;
}

TokenKind lex_c_word_kind(ByteSlice word) {
    uint32_t lo = 0;
    uint32_t hi = WORD_COUNT;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        int32_t cmp = compare_word(word, &WORDS[mid]);
        if (cmp == 0) {
            return WORDS[mid].kind;
        }
        if (cmp < 0) {
            hi = mid;
        } else {
            lo = mid + 1U;
        }
    }
    return TOKEN_PLAIN;
}

static bool is_all_caps(ByteSlice word) {
    if (word.len < 2U) {
        return false;
    }
    bool has_letter = false;
    for (uint64_t i = 0; i < word.len; i += 1U) {
        uint8_t c = word.ptr[i];
        if (c >= 'A' && c <= 'Z') {
            has_letter = true;
        } else if (!is_digit(c) && c != '_') {
            return false;
        }
    }
    return has_letter;
}

static bool has_suffix_t(ByteSlice word) {
    return word.len > 2U && word.ptr[word.len - 2U] == '_' && word.ptr[word.len - 1U] == 't';
}

static uint32_t skip_blanks(ByteSlice line, uint32_t from) {
    uint32_t i = from;
    while (i < line.len && (line.ptr[i] == ' ' || line.ptr[i] == '\t')) {
        i += 1U;
    }
    return i;
}

static bool ends_with_backslash(ByteSlice line) {
    if (line.len == 0) {
        return false;
    }
    uint64_t last = line.len - 1U;
    if (line.ptr[last] == '\r' && last > 0) {
        last -= 1U;
    }
    return line.ptr[last] == '\\';
}

static TokenKind classify_word(ByteSlice word, bool called) {
    TokenKind kind = lex_c_word_kind(word);
    if (kind != TOKEN_PLAIN) {
        return kind;
    }
    if (has_suffix_t(word)) {
        return TOKEN_TYPE;
    }
    if (called) {
        return TOKEN_FUNCTION;
    }
    return is_all_caps(word) ? TOKEN_CONSTANT : TOKEN_PLAIN;
}

static bool is_encoding_prefix(ByteSlice word) {
    return slice_eq(word, slice_from_cstr("L")) || slice_eq(word, slice_from_cstr("u"))
        || slice_eq(word, slice_from_cstr("U")) || slice_eq(word, slice_from_cstr("u8"));
}

static bool is_raw_prefix(ByteSlice word) {
    return slice_eq(word, slice_from_cstr("R")) || slice_eq(word, slice_from_cstr("LR"))
        || slice_eq(word, slice_from_cstr("uR")) || slice_eq(word, slice_from_cstr("UR"))
        || slice_eq(word, slice_from_cstr("u8R"));
}

static bool is_header_directive(ByteSlice name) {
    return slice_eq(name, slice_from_cstr("include"))
        || slice_eq(name, slice_from_cstr("include_next"))
        || slice_eq(name, slice_from_cstr("import")) || slice_eq(name, slice_from_cstr("embed"));
}

typedef struct {
    uint32_t end;
    bool closed;
} QuotedScan;

static QuotedScan scan_quoted(ByteSlice line, uint32_t from, uint8_t quote) {
    uint32_t n = u32_from_u64(line.len);
    uint32_t i = from;
    while (i < n) {
        uint8_t c = line.ptr[i];
        if (c == '\\') {
            i = min_u32(i + 2U, n);
            continue;
        }
        if (c == quote) {
            return (QuotedScan){ .end = i + 1U, .closed = true };
        }
        i += 1U;
    }
    return (QuotedScan){ .end = n, .closed = false };
}

static uint32_t lex_quoted(
    CState* st,
    ByteSlice line,
    uint32_t start,
    uint32_t body,
    uint8_t quote,
    LexOut* out
) {
    QuotedScan scan = scan_quoted(line, body, quote);
    lex_out_push(out, start, scan.end, TOKEN_STRING);
    st->mode = scan.closed ? C_MODE_CODE : C_MODE_STRING;
    st->quote = quote;
    return scan.end;
}

static uint32_t lex_block(
    CState* st,
    ByteSlice line,
    uint32_t start,
    uint32_t from,
    LexOut* out
) {
    uint32_t n = u32_from_u64(line.len);
    for (uint32_t j = from; j + 1U < n; j += 1U) {
        if (line.ptr[j] == '*' && line.ptr[j + 1U] == '/') {
            lex_out_push(out, start, j + 2U, TOKEN_COMMENT);
            st->mode = C_MODE_CODE;
            return j + 2U;
        }
    }
    lex_out_push(out, start, n, TOKEN_COMMENT);
    st->mode = C_MODE_BLOCK;
    return n;
}

static bool find_raw_end(
    ByteSlice line,
    uint32_t from,
    const uint8_t* delim,
    uint8_t delim_len,
    uint32_t* out_end
) {
    uint32_t n = u32_from_u64(line.len);
    for (uint32_t j = from; (uint64_t)j + delim_len + 2U <= n; j += 1U) {
        if (line.ptr[j] != ')' || line.ptr[j + 1U + delim_len] != '"') {
            continue;
        }
        ByteSlice have = slice_sub(line, (uint64_t)j + 1U, (uint64_t)j + 1U + delim_len);
        if (slice_eq(have, slice_from_parts(delim, delim_len))) {
            *out_end = j + delim_len + 2U;
            return true;
        }
    }
    return false;
}

static uint32_t lex_raw_rest(CState* st, ByteSlice line, uint32_t start, LexOut* out) {
    uint32_t n = u32_from_u64(line.len);
    uint32_t end = 0;
    if (find_raw_end(line, start, st->delim, st->delim_len, &end)) {
        lex_out_push(out, start, end, TOKEN_STRING);
        st->mode = C_MODE_CODE;
        return end;
    }
    lex_out_push(out, start, n, TOKEN_STRING);
    return n;
}

static bool is_delim_char(uint8_t c) {
    return c > ' ' && c < 0x7FU && c != '(' && c != ')' && c != '\\' && c != '"';
}

static bool lex_raw_open(
    CState* st,
    ByteSlice line,
    uint32_t start,
    uint32_t quote_at,
    LexOut* out,
    uint32_t* out_next
) {
    uint32_t n = u32_from_u64(line.len);
    uint32_t open = quote_at + 1U;
    while (open < n && line.ptr[open] != '(') {
        if (open - (quote_at + 1U) >= RAW_DELIM_MAX || !is_delim_char(line.ptr[open])) {
            return false;
        }
        open += 1U;
    }
    if (open >= n) {
        return false;
    }
    st->delim_len = u8_from_u32(open - (quote_at + 1U));
    for (uint8_t i = 0; i < st->delim_len; i += 1U) {
        st->delim[i] = line.ptr[quote_at + 1U + i];
    }
    uint32_t end = 0;
    if (find_raw_end(line, open + 1U, st->delim, st->delim_len, &end)) {
        lex_out_push(out, start, end, TOKEN_STRING);
        *out_next = end;
        return true;
    }
    lex_out_push(out, start, n, TOKEN_STRING);
    st->mode = C_MODE_RAW;
    *out_next = n;
    return true;
}

static uint32_t lex_ident(CState* st, ByteSlice line, uint32_t start, LexOut* out) {
    uint32_t n = u32_from_u64(line.len);
    uint32_t end = start;
    while (end < n && is_ident_char(line.ptr[end])) {
        end += 1U;
    }
    ByteSlice word = slice_sub(line, start, end);
    if (end < n && (line.ptr[end] == '"' || line.ptr[end] == '\'')) {
        uint32_t next = 0;
        if (line.ptr[end] == '"' && is_raw_prefix(word)
            && lex_raw_open(st, line, start, end, out, &next)) {
            return next;
        }
        if (is_encoding_prefix(word) || is_raw_prefix(word)) {
            return lex_quoted(st, line, start, end + 1U, line.ptr[end], out);
        }
    }
    uint32_t after = skip_blanks(line, end);
    bool called = after < n && line.ptr[after] == '(';
    TokenKind kind = classify_word(word, called);
    if (kind != TOKEN_PLAIN) {
        lex_out_push(out, start, end, kind);
    }
    return end;
}

static uint32_t scan_number(ByteSlice line, uint32_t start) {
    uint32_t n = u32_from_u64(line.len);
    uint32_t j = start;
    while (j < n) {
        uint8_t c = line.ptr[j];
        bool exponent = c == 'e' || c == 'E' || c == 'p' || c == 'P';
        bool plain_digit = is_ident_char(c) && c < 0x80U;
        if (exponent && j + 1U < n && (line.ptr[j + 1U] == '+' || line.ptr[j + 1U] == '-')) {
            j += 2U;
        } else if (plain_digit || c == '.') {
            j += 1U;
        } else if (c == '\'' && j + 1U < n && is_ident_char(line.ptr[j + 1U])
                   && line.ptr[j + 1U] < 0x80U) {
            j += 2U;
        } else {
            break;
        }
    }
    return j;
}

static uint32_t lex_directive(CState* st, ByteSlice line, uint32_t start, LexOut* out) {
    uint32_t n = u32_from_u64(line.len);
    st->directive = true;
    uint32_t name_start = skip_blanks(line, start + 1U);
    uint32_t name_end = name_start;
    while (name_end < n && is_ident_char(line.ptr[name_end])) {
        name_end += 1U;
    }
    if (name_end == name_start) {
        lex_out_push(out, start, start + 1U, TOKEN_KEYWORD);
        return start + 1U;
    }
    lex_out_push(out, start, name_end, TOKEN_KEYWORD);
    if (!is_header_directive(slice_sub(line, name_start, name_end))) {
        return name_end;
    }
    uint32_t open = skip_blanks(line, name_end);
    if (open >= n || line.ptr[open] != '<') {
        return name_end;
    }
    for (uint32_t j = open + 1U; j < n; j += 1U) {
        if (line.ptr[j] == '>') {
            lex_out_push(out, open, j + 1U, TOKEN_STRING);
            return j + 1U;
        }
    }
    return name_end;
}

static uint32_t lex_code_token(
    CState* st,
    ByteSlice line,
    uint32_t i,
    LexOut* out,
    bool* at_start
) {
    uint32_t n = u32_from_u64(line.len);
    uint8_t c = line.ptr[i];
    if (is_blank(c)) {
        return i + 1U;
    }
    if (c == '/' && i + 1U < n && line.ptr[i + 1U] == '/') {
        lex_out_push(out, i, n, TOKEN_COMMENT);
        st->mode = C_MODE_LINE_COMMENT;
        return n;
    }
    if (c == '/' && i + 1U < n && line.ptr[i + 1U] == '*') {
        return lex_block(st, line, i, i + 2U, out);
    }
    bool first = *at_start;
    *at_start = false;
    if (c == '#' && first) {
        return lex_directive(st, line, i, out);
    }
    if (is_ident_start(c)) {
        return lex_ident(st, line, i, out);
    }
    if (is_digit(c) || (c == '.' && i + 1U < n && is_digit(line.ptr[i + 1U]))) {
        uint32_t end = scan_number(line, i);
        lex_out_push(out, i, end, TOKEN_NUMBER);
        return end;
    }
    if (c == '"' || c == '\'') {
        return lex_quoted(st, line, i, i + 1U, c, out);
    }
    if (is_operator(c)) {
        lex_out_push(out, i, i + 1U, TOKEN_OPERATOR);
    }
    return i + 1U;
}

static void finish_state(CState* st, ByteSlice line) {
    bool continued = ends_with_backslash(line);
    switch (st->mode) {
    case C_MODE_CODE:
        st->directive = st->directive && continued;
        break;
    case C_MODE_BLOCK:
    case C_MODE_RAW:
        break;
    case C_MODE_STRING:
    case C_MODE_LINE_COMMENT:
        if (!continued) {
            st->mode = C_MODE_CODE;
            st->directive = false;
        }
        break;
    }
}

[[nodiscard]] ExecStatus lex_c_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    CState st = decode_state(table, in);
    uint32_t n = u32_from_u64(line.len);
    uint32_t i = 0;
    bool at_start = !st.directive && st.mode != C_MODE_STRING && st.mode != C_MODE_RAW;
    while (i < n) {
        switch (st.mode) {
        case C_MODE_CODE:
            i = lex_code_token(&st, line, i, out, &at_start);
            break;
        case C_MODE_BLOCK:
            i = lex_block(&st, line, i, i, out);
            break;
        case C_MODE_STRING:
            i = lex_quoted(&st, line, i, i, st.quote, out);
            break;
        case C_MODE_RAW:
            i = lex_raw_rest(&st, line, i, out);
            break;
        case C_MODE_LINE_COMMENT:
            lex_out_push(out, i, n, TOKEN_COMMENT);
            i = n;
            break;
        }
    }
    finish_state(&st, line);
    return intern_state(table, &st, &out->state);
}
