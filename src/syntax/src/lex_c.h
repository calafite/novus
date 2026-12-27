/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "state_table.h"

/*
 * State records are {mode, directive, payload...}: block comment, string continued over a
 * backslash-newline (payload: quote), raw string (payload: delimiter), line comment continued
 * over a backslash-newline, and plain code inside a preprocessor directive that continues.
 * Only raw strings carry a variable-length payload.
 */
[[nodiscard]] ExecStatus lex_c_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);

/* Keyword, builtin type or constant lookup for a whole identifier, TOKEN_PLAIN otherwise. */
TokenKind lex_c_word_kind(ByteSlice word);
