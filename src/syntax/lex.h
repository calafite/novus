#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/state_table.h"

#include <stdint.h>

/*
 * Lexers are byte oriented and see one line at a time without its terminating LF; a CR before
 * the LF stays part of the line. Lines longer than LEX_LINE_MAX are cut back to a UTF-8
 * boundary: the lexer sees only that prefix, the rest of the line is unstyled and the outgoing
 * state is the one reached at the cut. A lexer never emits a span boundary inside a multibyte
 * sequence it can recognize, and drops spans past LEX_SPANS_MAX while still tracking state.
 */
constexpr uint32_t LEX_LINE_MAX = 16384;
constexpr uint32_t LEX_SPANS_MAX = 4096;

typedef enum : uint8_t {
    LEXER_PLAIN = 0,
    LEXER_C,
    LEXER_SHELL,
    LEXER_MARKDOWN,
    LEXER_DIFF,
    LEXER_DATA,
} LexerKind;

/* Each kind maps to one palette slot through theme_token_color. */
typedef enum : uint8_t {
    TOKEN_PLAIN = 0,
    TOKEN_KEYWORD,
    TOKEN_TYPE,
    TOKEN_FUNCTION,
    TOKEN_STRING,
    TOKEN_NUMBER,
    TOKEN_COMMENT,
    TOKEN_OPERATOR,
    TOKEN_CONSTANT,
} TokenKind;

/* Byte offsets into the lexed line; spans are sorted, non-empty and never overlap. */
typedef struct {
    uint32_t start;
    uint32_t end;
    TokenKind kind;
} TokenSpan;

typedef struct {
    TokenSpan* spans;
    uint32_t cap;
    uint32_t count;
    LineState state;
} LexOut;

/*
 * Lexes one line. in is the state at the start of the line; out->state receives the state at
 * its end and out->spans (capacity out->cap) the styled spans. Only STATUS_ERR_OOM can fail.
 */
[[nodiscard]] ExecStatus lex_line(
    LexerKind kind,
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);

/* Appends a span, merging it into the previous one when adjacent and of the same kind. */
void lex_out_push(LexOut* out, uint32_t start, uint32_t end, TokenKind kind);

/* Picks a lexer from the file name alone; unknown names yield LEXER_PLAIN. */
LexerKind lexer_detect(ByteSlice path);

/* The lexers a user may select with :set syntax, in menu order. */
uint32_t lexer_selectable_count(void);
LexerKind lexer_selectable(uint32_t index);
bool lexer_from_name(ByteSlice name, LexerKind* out);
ByteSlice lexer_name(LexerKind kind);
