#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/state_table.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static inline char kind_letter(TokenKind kind) {
    switch (kind) {
    case TOKEN_PLAIN:
        return 'P';
    case TOKEN_KEYWORD:
        return 'K';
    case TOKEN_TYPE:
        return 'T';
    case TOKEN_FUNCTION:
        return 'F';
    case TOKEN_STRING:
        return 'S';
    case TOKEN_NUMBER:
        return 'N';
    case TOKEN_COMMENT:
        return 'C';
    case TOKEN_OPERATOR:
        return 'O';
    case TOKEN_CONSTANT:
        return 'X';
    case TOKEN_VARIABLE:
        return 'V';
    case TOKEN_PROPERTY:
        return 'R';
    case TOKEN_HEADING:
        return 'H';
    case TOKEN_EMPHASIS:
        return 'E';
    case TOKEN_STRONG:
        return 'B';
    case TOKEN_LINK:
        return 'L';
    case TOKEN_CODE:
        return 'Q';
    case TOKEN_DIFF_ADD:
        return 'a';
    case TOKEN_DIFF_DEL:
        return 'd';
    case TOKEN_DIFF_HUNK:
        return 'h';
    case TOKEN_DIFF_HEADER:
        return 'm';
    }
    return '?';
}

typedef struct {
    LexerKind kind;
    StateTable table;
    LineState state;
    char spans[512];
} LexFx;

static inline void lexfx_init(LexFx* fx, LexerKind kind) {
    *fx = (LexFx){ .kind = kind };
    state_table_init(&fx->table);
}

static inline void lexfx_destroy(LexFx* fx) {
    state_table_destroy(&fx->table);
}

static inline const char* lexfx_line_bytes(LexFx* fx, ByteSlice line) {
    TokenSpan spans[LEX_SPANS_MAX];
    LexOut out = { .spans = spans, .cap = LEX_SPANS_MAX };
    TEST_ASSERT(lex_line(fx->kind, &fx->table, fx->state, line, &out) == STATUS_OK);
    fx->state = out.state;
    uint64_t len = 0;
    fx->spans[0] = 0;
    for (uint32_t i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(out.spans[i].start < out.spans[i].end);
        TEST_ASSERT(out.spans[i].end <= line.len);
        if (i > 0) {
            TEST_ASSERT(out.spans[i - 1U].end <= out.spans[i].start);
        }
        int32_t written = snprintf(
            fx->spans + len, sizeof(fx->spans) - len, "%s%c%u-%u", i > 0 ? " " : "",
            kind_letter(out.spans[i].kind), out.spans[i].start, out.spans[i].end
        );
        TEST_ASSERT(written > 0);
        len += (uint64_t)written;
    }
    return fx->spans;
}

static inline const char* lexfx_line(LexFx* fx, const char* text) {
    return lexfx_line_bytes(fx, slice_from_cstr(text));
}

#define EXPECT_LINE(fx, text, expected) \
    do { \
        const char* got_ = lexfx_line(fx, text); \
        if (strcmp(got_, expected) != 0) { \
            fprintf(stderr, "line '%s': got '%s' want '%s'\n", text, got_, expected); \
        } \
        TEST_ASSERT(strcmp(got_, expected) == 0); \
    } while (0)

