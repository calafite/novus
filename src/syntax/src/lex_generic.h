/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"
#include "syntax/lex.h"

/**
 * test whether kind is served by the table-driven generic lexer.
 *
 * @param kind lexer language selector
 * @return true when kind maps to a generic language specification
 */
[[nodiscard]] bool lex_generic_serves(LexerKind kind);

/**
 * lex one line of a generic lexer kind using state records {mode, value, 0}.
 *
 * @param kind generic lexer kind satisfying lex_generic_serves
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_generic_line(
    LexerKind kind,
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
);

/**
 * map a shebang interpreter basename to its matching generic lexer kind.
 *
 * @param name interpreter basename returned by lex_shell_interpreter
 * @return matching generic lexer kind, or LEXER_PLAIN when unrecognized
 */
[[nodiscard]] LexerKind lex_generic_from_interpreter(ByteSlice name);
