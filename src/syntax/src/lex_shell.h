/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"
#include "syntax/lex.h"

/**
 * lex one line of shell script tracking quoted strings and single active heredoc bodies.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_shell_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
);

/**
 * extract the interpreter basename after any env wrapper from a shebang first line.
 *
 * @param first_line first line of file content without terminating LF
 * @return interpreter basename slice, or an empty slice when absent
 */
[[nodiscard]] ByteSlice lex_shell_interpreter(ByteSlice first_line);

/**
 * test whether name matches a known POSIX or common shell interpreter.
 *
 * @param name candidate interpreter basename slice
 * @return true when name belongs to the shell interpreter table
 */
[[nodiscard]] bool lex_shell_is_interpreter(ByteSlice name);
