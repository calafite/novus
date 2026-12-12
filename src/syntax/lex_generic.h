/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-10
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/state_table.h"

/*
 * one table driven lexer behind every language that has no dedicated lexer: python, rust, go,
 * javascript, typescript, yaml, lua, makefile and sql. each kind owns a const language table
 * (word sets, comment and string delimiters, number and annotation rules) and the scanning
 * code is shared. these kinds only fill languages that nothing else covers: an installed
 * tree-sitter grammar and the dedicated lexers are chosen before any of them.
 *
 * the state record is {mode, arg, 0}. mode is a block comment (arg is the nesting depth), a
 * string that continues on the next line (arg is the quote), a triple quoted string (arg is the
 * quote), a long bracket comment or string (arg is the level), a hashed raw string (arg is the
 * hash count) or a yaml block scalar (arg is the parent indent). plain text has the empty
 * record. a record that does not fit the language decodes to plain text.
 */

/* true for the kinds this lexer serves. */
bool lex_generic_serves(LexerKind kind);

/*
 * lexes one line of a generic kind, under the same contract as the shared line lexer: only an
 * out of memory status can fail.
 * kind must satisfy lex_generic_serves.
 */
[[nodiscard]] ExecStatus lex_generic_line(
    LexerKind kind,
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);

/*
 * the kind for a "#!" interpreter name as returned by lex_shell_interpreter: python, python3,
 * python3.12, node, deno, bun, ts-node, tsx, lua, luajit and friends. the plain kind when the
 * name is not one of them.
 */
LexerKind lex_generic_from_interpreter(ByteSlice name);
