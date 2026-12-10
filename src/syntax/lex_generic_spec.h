/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-10
 */
#pragma once

#include "syntax/lex.h"

#include <stdint.h>

/*
 * the data model of the generic lexer. a language spec is a const table that describes one
 * language; the scanning engine in lex_generic.c reads it and holds no per language code, apart
 * from the line structure of yaml and make, which are selected by the language style.
 */

constexpr uint32_t LANG_GROUPS_MAX = 6;

/* a null terminated list of words that all get one token kind. */
typedef struct {
    const char* const* words;
    TokenKind kind;
} WordGroup;

/*
 * a quote character that opens a string. a string ends at its closing quote; one that is not
 * multiline also ends with the line unless the line ends in a backslash. raw strings have no
 * escape, so a backslash is an ordinary byte and doubled quotes read as two adjacent strings.
 */
typedef struct {
    uint8_t quote;
    bool multiline;
    bool raw;
} QuoteRule;

/* the line structure a language needs on top of the shared scanner. */
typedef enum : uint8_t {
    LANG_STYLE_CODE = 0,
    LANG_STYLE_YAML,
    LANG_STYLE_MAKE,
} LangStyle;

typedef struct {
    WordGroup groups[LANG_GROUPS_MAX];
    /* null terminated list of line comment openers. */
    const char* const* line_comments;
    /* block comment delimiters, null when the language has none. */
    const char* block_open;
    const char* block_close;
    /* quote rules, terminated by an entry with quote 0. */
    const QuoteRule* quotes;
    /* quote characters that also open a triple quoted string, such as "\"'". */
    const char* triples;
    /* lowercase string prefixes (r, b, f) that may touch an opening quote. */
    const char* const* prefixes;
    /* quote that opens a char literal or a lifetime (rust, go), 0 when unused. */
    uint8_t char_quote;
    /* decorator character that starts an annotation (python, typescript), 0 when unused. */
    uint8_t decorator;
    LangStyle style;
    bool decorator_line_start;
    /* block comments nest (rust). */
    bool nest_blocks;
    /* lua long brackets: [[ ]] strings and --[[ ]] comments, with equals signs for levels. */
    bool long_brackets;
    /* rust raw strings r"..." and r#"..."#. */
    bool hash_raw;
    /* rust attributes #[...] and #![...]. */
    bool attributes;
    /* match words without regard to case; word lists must then be lowercase (sql). */
    bool fold_case;
    /* a word followed by an open parenthesis is a function. */
    bool calls;
    /* a word followed by a bang is a function, for rust macros. */
    bool bang_calls;
    /* capitalized words are types and all caps words are constants. */
    bool case_classes;
    bool numbers;
    bool ident_dollar;
    bool ident_dash;
    /* a comment opener must follow a blank or start the line (yaml). */
    bool comment_after_blank;
    /* a quote opens a string only where a value may start (yaml). */
    bool quotes_at_value;
    /* word groups apply only to the first word of a line (make directives). */
    bool first_word_only;
} LangSpec;

/* the table of a generic kind, or nullptr for every other kind. */
const LangSpec* lex_generic_spec(LexerKind kind);
