/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#include "lex_toml.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "lex_util.h"
#include "state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t TOML_RECORD_LEN = 11;
constexpr uint32_t TOML_DEPTH_MAX = 64;
constexpr uint32_t TOML_QUOTE_RUN_MAX = 5;

typedef enum : uint8_t {
    TOML_MODE_NORMAL = 0,
    TOML_MODE_ML_BASIC,
    TOML_MODE_ML_LITERAL,
} TomlMode;

constexpr uint8_t TOML_MODE_LAST = TOML_MODE_ML_LITERAL;

typedef struct {
    ByteSlice line;
    uint32_t n;
    LexOut* out;
    TomlMode mode;
    uint32_t depth;
    uint64_t bits;
    bool key_ctx;
    bool stmt_start;
} TomlCtx;

static bool top_is_table(const TomlCtx* cx) {
    return cx->depth > 0 && ((cx->bits >> (cx->depth - 1U)) & 1U) != 0;
}

static void stack_push(TomlCtx* cx, bool is_table) {
    if (cx->depth >= TOML_DEPTH_MAX) {
        return;
    }
    uint64_t bit = (uint64_t)1 << cx->depth;
    cx->bits = is_table ? (cx->bits | bit) : (cx->bits & ~bit);
    cx->depth += 1U;
}

static void stack_pop(TomlCtx* cx) {
    if (cx->depth > 0) {
        cx->depth -= 1U;
    }
}

static void decode_state(const StateTable* table, LineState in, TomlCtx* cx) {
    ByteSlice rec = state_table_get(table, in);
    if (rec.len != TOML_RECORD_LEN || rec.ptr[0] > TOML_MODE_LAST || rec.ptr[2] > TOML_DEPTH_MAX) {
        return;
    }
    cx->mode = (TomlMode)rec.ptr[0];
    cx->depth = rec.ptr[2];
    for (uint32_t b = 0; b < 8U; b += 1U) {
        cx->bits |= (uint64_t)rec.ptr[3U + b] << (8U * b);
    }
    if (cx->depth < TOML_DEPTH_MAX) {
        cx->bits &= ((uint64_t)1 << cx->depth) - 1U;
    }
}

static ExecStatus intern_state(StateTable* table, const TomlCtx* cx, LineState* out) {
    *out = LINE_STATE_DEFAULT;
    if (cx->mode == TOML_MODE_NORMAL && cx->depth == 0) {
        return STATUS_OK;
    }
    uint8_t rec[TOML_RECORD_LEN] = { 0 };
    rec[0] = cx->mode;
    rec[2] = u8_from_u32(cx->depth);
    for (uint32_t b = 0; b < 8U; b += 1U) {
        rec[3U + b] = u8_from_u32((uint32_t)((cx->bits >> (8U * b)) & 0xFFU));
    }
    return lex_intern_record(table, rec, TOML_RECORD_LEN, out);
}

static bool is_bare_key_char(uint8_t c) {
    return lex_is_alnum(c) || c == '_' || c == '-';
}

static bool is_value_char(uint8_t c) {
    return lex_is_alnum(c) || c == '_' || c == '+' || c == '-' || c == '.' || c == ':';
}

static uint32_t scan_basic(const TomlCtx* cx, uint32_t from) {
    uint32_t j = from;
    while (j < cx->n) {
        if (cx->line.ptr[j] == '\\') {
            j += 2U;
            continue;
        }
        if (cx->line.ptr[j] == '"') {
            return j + 1U;
        }
        j += 1U;
    }
    return cx->n;
}

static uint32_t scan_literal(const TomlCtx* cx, uint32_t from) {
    for (uint32_t j = from; j < cx->n; j += 1U) {
        if (cx->line.ptr[j] == '\'') {
            return j + 1U;
        }
    }
    return cx->n;
}

static uint32_t scan_quoted(const TomlCtx* cx, uint32_t i) {
    return cx->line.ptr[i] == '"' ? scan_basic(cx, i + 1U) : scan_literal(cx, i + 1U);
}

static bool find_multiline_end(const TomlCtx* cx, uint32_t from, uint8_t quote, uint32_t* end) {
    uint32_t j = from;
    while (j < cx->n) {
        uint8_t c = cx->line.ptr[j];
        if (c == '\\' && quote == '"') {
            j += 2U;
            continue;
        }
        if (c == quote && j + 2U < cx->n && cx->line.ptr[j + 1U] == quote
            && cx->line.ptr[j + 2U] == quote) {
            uint32_t run = 3;
            while (run < TOML_QUOTE_RUN_MAX && j + run < cx->n && cx->line.ptr[j + run] == quote) {
                run += 1U;
            }
            *end = j + run;
            return true;
        }
        j += 1U;
    }
    *end = cx->n;
    return false;
}

static uint32_t lex_multiline(TomlCtx* cx, uint32_t start, uint32_t from, uint8_t quote) {
    uint32_t end = cx->n;
    bool closed = find_multiline_end(cx, from, quote, &end);
    if (start < end) {
        lex_out_push(cx->out, start, end, TOKEN_STRING);
    }
    if (closed) {
        cx->mode = TOML_MODE_NORMAL;
    } else {
        cx->mode = quote == '"' ? TOML_MODE_ML_BASIC : TOML_MODE_ML_LITERAL;
    }
    return end;
}

static bool is_date_prefix(ByteSlice line, uint32_t i) {
    for (uint32_t k = 0; k < 10U; k += 1U) {
        uint8_t c = line.ptr[i + k];
        bool dash = k == 4U || k == 7U;
        if (dash ? c != '-' : !lex_is_digit(c)) {
            return false;
        }
    }
    return true;
}

static uint32_t lex_bare_value(TomlCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t j = i;
    while (j < n && is_value_char(line.ptr[j])) {
        j += 1U;
    }
    if (j == i) {
        return i + 1U;
    }
    if (j - i == 10U && is_date_prefix(line, i) && j + 1U < n && line.ptr[j] == ' '
        && lex_is_digit(line.ptr[j + 1U])) {
        j += 1U;
        while (j < n && is_value_char(line.ptr[j])) {
            j += 1U;
        }
    }
    ByteSlice word = slice_sub(line, i, j);
    uint8_t c = line.ptr[i];
    if (slice_eq(word, slice_from_cstr("true")) || slice_eq(word, slice_from_cstr("false"))) {
        lex_out_push(cx->out, i, j, TOKEN_CONSTANT);
    } else if (lex_is_digit(c) || c == '+' || c == '-' || slice_eq(word, slice_from_cstr("inf"))
               || slice_eq(word, slice_from_cstr("nan"))) {
        lex_out_push(cx->out, i, j, TOKEN_NUMBER);
    }
    return j;
}

static uint32_t lex_header(TomlCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t open = i + 1U < n && line.ptr[i + 1U] == '[' ? 2U : 1U;
    lex_out_push(cx->out, i, i + open, TOKEN_OPERATOR);
    uint32_t j = i + open;
    while (j < n) {
        uint8_t c = line.ptr[j];
        if (c == ']') {
            uint32_t close = open == 2U && j + 1U < n && line.ptr[j + 1U] == ']' ? 2U : 1U;
            lex_out_push(cx->out, j, j + close, TOKEN_OPERATOR);
            return j + close;
        }
        if (c == '#') {
            return j;
        }
        if (c == '"' || c == '\'') {
            uint32_t end = scan_quoted(cx, j);
            lex_out_push(cx->out, j, end, TOKEN_TYPE);
            j = end;
        } else if (is_bare_key_char(c)) {
            uint32_t end = j;
            while (end < n && is_bare_key_char(line.ptr[end])) {
                end += 1U;
            }
            lex_out_push(cx->out, j, end, TOKEN_TYPE);
            j = end;
        } else {
            j += 1U;
        }
    }
    return n;
}

static uint32_t lex_key_token(TomlCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint8_t c = line.ptr[i];
    if (c == '"' || c == '\'') {
        uint32_t end = scan_quoted(cx, i);
        lex_out_push(cx->out, i, end, TOKEN_PROPERTY);
        return end;
    }
    if (is_bare_key_char(c)) {
        uint32_t end = i;
        while (end < cx->n && is_bare_key_char(line.ptr[end])) {
            end += 1U;
        }
        lex_out_push(cx->out, i, end, TOKEN_PROPERTY);
        return end;
    }
    if (c == '=') {
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        cx->key_ctx = false;
    } else if (c == ',') {
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
    } else if (c == '}') {
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        stack_pop(cx);
        cx->key_ctx = false;
    }
    return i + 1U;
}

static uint32_t lex_quoted_value(TomlCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint8_t quote = line.ptr[i];
    if (i + 2U < cx->n && line.ptr[i + 1U] == quote && line.ptr[i + 2U] == quote) {
        return lex_multiline(cx, i, i + 3U, quote);
    }
    uint32_t end = scan_quoted(cx, i);
    lex_out_push(cx->out, i, end, TOKEN_STRING);
    return end;
}

static uint32_t lex_value_token(TomlCtx* cx, uint32_t i) {
    uint8_t c = cx->line.ptr[i];
    switch (c) {
    case '"':
    case '\'':
        return lex_quoted_value(cx, i);
    case '[':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        stack_push(cx, false);
        return i + 1U;
    case '{':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        stack_push(cx, true);
        cx->key_ctx = true;
        return i + 1U;
    case ']':
    case '}':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        stack_pop(cx);
        return i + 1U;
    case ',':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        cx->key_ctx = top_is_table(cx);
        return i + 1U;
    case '=':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        return i + 1U;
    default:
        return lex_bare_value(cx, i);
    }
}

static uint32_t lex_token(TomlCtx* cx, uint32_t i) {
    uint8_t c = cx->line.ptr[i];
    if (lex_is_blank(c)) {
        return i + 1U;
    }
    if (c == '#') {
        lex_out_push(cx->out, i, cx->n, TOKEN_COMMENT);
        return cx->n;
    }
    if (cx->stmt_start) {
        cx->stmt_start = false;
        if (c == '[') {
            cx->key_ctx = false;
            return lex_header(cx, i);
        }
    }
    return cx->key_ctx ? lex_key_token(cx, i) : lex_value_token(cx, i);
}

[[nodiscard]] ExecStatus lex_toml_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    TomlCtx cx = { .line = line, .n = lex_content_len(line), .out = out };
    decode_state(table, in, &cx);
    uint32_t i = 0;
    cx.stmt_start = cx.depth == 0 && cx.mode == TOML_MODE_NORMAL;
    cx.key_ctx = cx.depth == 0 || top_is_table(&cx);
    if (cx.mode != TOML_MODE_NORMAL) {
        uint8_t quote = cx.mode == TOML_MODE_ML_BASIC ? '"' : '\'';
        i = lex_multiline(&cx, 0, 0, quote);
        cx.key_ctx = false;
    }
    while (i < cx.n) {
        i = lex_token(&cx, i);
    }
    return intern_state(table, &cx, &out->state);
}
