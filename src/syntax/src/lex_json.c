/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#include "lex_json.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "lex_util.h"
#include "state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint8_t JSON_MODE_BLOCK = 1;
constexpr uint32_t JSON_RECORD_LEN = 2;

typedef struct {
    ByteSlice line;
    uint32_t n;
    LexOut* out;
    bool in_block;
} JsonCtx;

static uint32_t lex_block_comment(JsonCtx* cx, uint32_t start, uint32_t from) {
    for (uint32_t j = from; j + 1U < cx->n; j += 1U) {
        if (cx->line.ptr[j] == '*' && cx->line.ptr[j + 1U] == '/') {
            lex_out_push(cx->out, start, j + 2U, TOKEN_COMMENT);
            cx->in_block = false;
            return j + 2U;
        }
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, TOKEN_COMMENT);
    }
    cx->in_block = true;
    return cx->n;
}

static uint32_t lex_string(JsonCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint32_t n = cx->n;
    uint32_t j = i + 1U;
    bool closed = false;
    while (j < n) {
        if (line.ptr[j] == '\\') {
            j += 2U;
            continue;
        }
        if (line.ptr[j] == '"') {
            closed = true;
            j += 1U;
            break;
        }
        j += 1U;
    }
    uint32_t end = min_u32(j, n);
    bool is_key = false;
    if (closed) {
        uint32_t k = lex_skip_blanks(line, end, n);
        is_key = k < n && line.ptr[k] == ':';
    }
    lex_out_push(cx->out, i, end, is_key ? TOKEN_PROPERTY : TOKEN_STRING);
    return end;
}

static uint32_t lex_number(JsonCtx* cx, uint32_t i) {
    uint32_t j = i + 1U;
    while (j < cx->n) {
        uint8_t c = cx->line.ptr[j];
        if (!lex_is_digit(c) && c != '.' && c != 'e' && c != 'E' && c != '+' && c != '-') {
            break;
        }
        j += 1U;
    }
    lex_out_push(cx->out, i, j, TOKEN_NUMBER);
    return j;
}

static uint32_t lex_word(JsonCtx* cx, uint32_t i) {
    uint32_t j = i;
    while (j < cx->n && lex_is_alpha(cx->line.ptr[j])) {
        j += 1U;
    }
    ByteSlice word = slice_sub(cx->line, i, j);
    if (slice_eq(word, slice_from_cstr("true")) || slice_eq(word, slice_from_cstr("false"))
        || slice_eq(word, slice_from_cstr("null"))) {
        lex_out_push(cx->out, i, j, TOKEN_CONSTANT);
    }
    return j;
}

static uint32_t lex_token(JsonCtx* cx, uint32_t i) {
    ByteSlice line = cx->line;
    uint8_t c = line.ptr[i];
    uint8_t next = i + 1U < cx->n ? line.ptr[i + 1U] : 0;
    if (c == '"') {
        return lex_string(cx, i);
    }
    if (c == '/' && next == '/') {
        lex_out_push(cx->out, i, cx->n, TOKEN_COMMENT);
        return cx->n;
    }
    if (c == '/' && next == '*') {
        return lex_block_comment(cx, i, i + 2U);
    }
    switch (c) {
    case '{':
    case '}':
    case '[':
    case ']':
    case ',':
    case ':':
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        return i + 1U;
    default:
        break;
    }
    if (lex_is_digit(c) || (c == '-' && lex_is_digit(next))) {
        return lex_number(cx, i);
    }
    if (lex_is_alpha(c)) {
        return lex_word(cx, i);
    }
    return i + 1U;
}

[[nodiscard]] ExecStatus lex_json_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    ByteSlice rec = state_table_get(table, in);
    JsonCtx cx = {
        .line = line,
        .n = lex_content_len(line),
        .out = out,
        .in_block = rec.len == JSON_RECORD_LEN && rec.ptr[0] == JSON_MODE_BLOCK,
    };
    uint32_t i = 0;
    if (cx.in_block) {
        i = lex_block_comment(&cx, 0, 0);
    }
    while (i < cx.n) {
        i = lex_token(&cx, i);
    }
    out->state = LINE_STATE_DEFAULT;
    if (!cx.in_block) {
        return STATUS_OK;
    }
    const uint8_t next_rec[JSON_RECORD_LEN] = { JSON_MODE_BLOCK, 0 };
    return lex_intern_record(table, next_rec, JSON_RECORD_LEN, &out->state);
}
