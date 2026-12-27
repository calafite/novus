/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "state_table.h"

/*
 * State records are {mode, flags, payload...}: a single-quoted string, a double-quoted string
 * (both continuing over lines), or a heredoc body (flags: strip leading tabs, raw body;
 * payload: the unquoted terminator, 1 to 32 bytes). Only one heredoc is tracked per line: the
 * first <<WORD opened on a line owns the following lines, later ones on the same line are
 * styled but do not open a body. A terminator longer than 32 bytes is not tracked either.
 */
[[nodiscard]] ExecStatus lex_shell_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);

/* Interpreter name (after any env wrapper) of a "#!" line, or an empty slice. */
ByteSlice lex_shell_interpreter(ByteSlice first_line);

bool lex_shell_is_interpreter(ByteSlice name);
