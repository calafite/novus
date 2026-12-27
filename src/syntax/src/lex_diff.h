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
 * Unified diffs only. The state record is empty outside a hunk and {1, old_left, new_left}
 * inside one (two little-endian 32-bit counts of hunk lines still to come, taken from the
 * hunk header), so a removed line that starts with "-- " is never mistaken for a "---" file
 * header while a hunk is open.
 */
[[nodiscard]] ExecStatus lex_diff_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);
