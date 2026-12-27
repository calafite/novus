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
 * State records are {mode, 0, fence_char, fence_len, lang, inner...}: a fenced code block
 * (lang is the embedded LexerKind, inner the embedded lexer's own state record, at most 59
 * bytes) or a multi-line HTML comment (fence fields zero). Embedded lexing nests exactly one
 * level: a fence whose info string names markdown, or an unknown language, is plain code.
 * Inline closers (emphasis, code spans, links) are searched within 2048 bytes of their opener
 * on the same line, which keeps pathological lines linear; setext headings, indented code,
 * tables and constructs inside block quotes or list items other than inline text are not
 * recognized.
 */
[[nodiscard]] ExecStatus lex_markdown_line(
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
);
