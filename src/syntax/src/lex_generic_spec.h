/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "syntax/lex.h"

constexpr u32 LANG_GROUPS_MAX = 6;

typedef struct {
    const char* const* words;
    TokenKind kind;
} WordGroup;

typedef struct {
    u8 quote;
    bool multiline;
    bool raw;
} QuoteRule;

typedef enum : u8 {
    LANG_STYLE_CODE = 0,
    LANG_STYLE_YAML,
    LANG_STYLE_MAKE,
} LangStyle;

typedef struct {
    WordGroup groups[LANG_GROUPS_MAX];
    const char* const* line_comments;
    const char* block_open;
    const char* block_close;
    const QuoteRule* quotes;
    const char* triples;
    const char* const* prefixes;
    u8 char_quote;
    u8 decorator;
    LangStyle style;
    bool decorator_line_start;
    bool nest_blocks;
    bool long_brackets;
    bool hash_raw;
    bool attributes;
    bool fold_case;
    bool calls;
    bool bang_calls;
    bool case_classes;
    bool numbers;
    bool ident_dollar;
    bool ident_dash;
    bool comment_after_blank;
    bool quotes_at_value;
    bool first_word_only;
    bool char_quote_exact;
    bool zig_lines;
    bool line_comment_symbols;
    bool agda_line_comment;
    bool pascal_paren_comments;
    const char* line_comment_exclude;
} LangSpec;

/**
 * return the language specification table for a generic lexer kind.
 *
 * @param kind lexer language selector
 * @return pointer to the static specification, or nullptr when kind is not generic
 */
[[nodiscard]] const LangSpec* lex_generic_spec(LexerKind kind);
