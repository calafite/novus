/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"
#include "syntax/lex.h"

/**
 * lex one line of c or c++ source using state records {mode, directive, payload...}.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_c_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
);

/**
 * look up the token classification of a complete c or c++ identifier.
 *
 * @param word identifier byte slice
 * @return matching keyword, type, or constant kind, or TOKEN_PLAIN otherwise
 */
[[nodiscard]] TokenKind lex_c_word_kind(ByteSlice word);
