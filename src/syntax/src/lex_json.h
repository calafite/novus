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
 * JSON with // and block comments accepted, so one lexer serves JSONC. The state record is
 * empty in plain text and {1, 0} inside a block comment. A string followed on its own line by
 * optional blanks and ':' is an object key (TOKEN_PROPERTY); a key split from its colon by a
 * line break is styled as a value string.
 */
[[nodiscard]] ExecStatus lex_json_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);
