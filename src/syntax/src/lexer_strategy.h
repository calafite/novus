/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

/**
 * input bundle passed to a lexer strategy line callback.
 */
typedef struct {
    LexerKind kind;
    StateTable* table;
    LineState incoming;
    ByteSlice line;
    LexOut* out;
} LexerLineSpec;

/**
 * line lexing callback owned by a LexerStrategy entry.
 *
 * @param spec line lexing arguments including kind, state table, incoming state, line bytes, and
 * output buffer
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when state interning fails
 */
typedef ExecStatus (*LexerLineFn)(LexerLineSpec spec);

/**
 * strategy entry mapping a LexerKind to its canonical name and line lexer callback.
 */
typedef struct {
    const char* name;
    LexerLineFn lex_line;
} LexerStrategy;

/**
 * return the strategy entry for kind, or nullptr when kind is out of range.
 *
 * @param kind lexer language selector
 * @return pointer to the static strategy entry, or nullptr when invalid
 */
[[nodiscard]] const LexerStrategy* lexer_strategy_for(LexerKind kind);
