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
 * State records are {mode, 0, depth, bits[8]}: outside a multi-line string (mode 0) or inside
 * a """ or ''' string (modes 1 and 2), plus the stack of open [ and { values (depth <= 64,
 * bit set for an inline table, little-endian), so arrays and inline tables may span lines. The
 * empty record is mode 0 with nothing open. Keys and table headers are styled only where the
 * grammar expects them, so the lines of a multi-line array are values.
 */
[[nodiscard]] ExecStatus lex_toml_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);
