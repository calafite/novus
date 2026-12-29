/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"
#include "syntax/lex.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

/**
 * map a token kind to its compact single-letter test encoding.
 *
 * @param kind token kind to encode
 * @return single ASCII character representing kind
 */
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
    StateTable* table;
    LineState state;
    char spans[512];
} LexFx;

/**
 * initialize a line lexer fixture for the given lexer kind.
 *
 * @param fx fixture to initialize
 * @param kind lexer kind to run
 */
static inline void lexfx_init(LexFx* fx, LexerKind kind) {
    *fx = (LexFx){ .kind = kind };
    TEST_ASSERT(syntax_state_table_create(test_allocator(), &fx->table) == STATUS_OK);
}

/**
 * destroy resources owned by a line lexer fixture.
 *
 * @param fx fixture to tear down
 */
static inline void lexfx_destroy(LexFx* fx) {
    syntax_state_table_destroy(fx->table);
    fx->table = nullptr;
}

/**
 * lex a byte slice line, validate span ordering, and format spans into fx->spans.
 *
 * @param fx lexer fixture holding state and output buffer
 * @param line input line bytes without trailing newline
 * @return formatted span summary string stored in fx->spans
 */
static inline const char* lexfx_line_bytes(LexFx* fx, ByteSlice line) {
    TokenSpan spans[LEX_SPANS_MAX];
    LexOut out = { .spans = spans, .cap = LEX_SPANS_MAX };
    TEST_ASSERT(lex_line(fx->kind, fx->table, fx->state, line, &out) == STATUS_OK);
    fx->state = out.state;
    u64 len = 0;
    fx->spans[0] = 0;
    for (u32 i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(out.spans[i].start < out.spans[i].end);
        TEST_ASSERT(out.spans[i].end <= line.len);
        if (i > 0) {
            TEST_ASSERT(out.spans[i - 1U].end <= out.spans[i].start);
        }
        const char* sep = "";
        if (i > 0) {
            sep = " ";
        }
        i32 written = snprintf(
            fx->spans + len, sizeof(fx->spans) - len, "%s%c%u-%u", sep,
            kind_letter(out.spans[i].kind), out.spans[i].start, out.spans[i].end
        );
        TEST_ASSERT(written > 0);
        len += static_cast(u64, written);
    }
    return fx->spans;
}

/**
 * lex a null-terminated line and return its formatted span summary.
 *
 * @param fx lexer fixture holding state and output buffer
 * @param text null-terminated input line
 * @return formatted span summary string stored in fx->spans
 */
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
