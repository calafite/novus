/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-12
 */

#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

#include <stdint.h>

/* style flags and an optional syntax token carried by every byte of a rendered line. */
constexpr uint8_t MARKUP_BOLD = 1U << 0;
constexpr uint8_t MARKUP_ITALIC = 1U << 1;
constexpr uint8_t MARKUP_CODE = 1U << 7;
constexpr uint8_t MARKUP_HEADING = 1U << 3;
constexpr uint8_t MARKUP_TOKEN_SHIFT = 0;
constexpr uint8_t MARKUP_TOKEN_MASK = 0x1FU;
constexpr uint8_t MARKUP_TOKEN_PRESENT = 1U << 6;

/*
 * decodes the optional syntax token from one style byte.
 *
 * the token-present flag distinguishes lexer tags from markdown emphasis flags. invalid tags and
 * styles without a token return TOKEN_PLAIN.
 */
static inline TokenKind markup_token_kind(uint8_t style) {
    if ((style & MARKUP_TOKEN_PRESENT) == 0) {
        return TOKEN_PLAIN;
    }
    uint8_t packed = (style & MARKUP_TOKEN_MASK) >> MARKUP_TOKEN_SHIFT;
    if (packed > TOKEN_DIFF_HEADER) {
        return TOKEN_PLAIN;
    }
    switch ((TokenKind)packed) {
    case TOKEN_PLAIN:
        return TOKEN_PLAIN;
    case TOKEN_KEYWORD:
        return TOKEN_KEYWORD;
    case TOKEN_TYPE:
        return TOKEN_TYPE;
    case TOKEN_FUNCTION:
        return TOKEN_FUNCTION;
    case TOKEN_STRING:
        return TOKEN_STRING;
    case TOKEN_NUMBER:
        return TOKEN_NUMBER;
    case TOKEN_COMMENT:
        return TOKEN_COMMENT;
    case TOKEN_OPERATOR:
        return TOKEN_OPERATOR;
    case TOKEN_CONSTANT:
        return TOKEN_CONSTANT;
    case TOKEN_VARIABLE:
        return TOKEN_VARIABLE;
    case TOKEN_PROPERTY:
        return TOKEN_PROPERTY;
    case TOKEN_HEADING:
        return TOKEN_HEADING;
    case TOKEN_EMPHASIS:
        return TOKEN_EMPHASIS;
    case TOKEN_STRONG:
        return TOKEN_STRONG;
    case TOKEN_LINK:
        return TOKEN_LINK;
    case TOKEN_CODE:
        return TOKEN_CODE;
    case TOKEN_DIFF_ADD:
        return TOKEN_DIFF_ADD;
    case TOKEN_DIFF_DEL:
        return TOKEN_DIFF_DEL;
    case TOKEN_DIFF_HUNK:
        return TOKEN_DIFF_HUNK;
    case TOKEN_DIFF_HEADER:
        return TOKEN_DIFF_HEADER;
    }
    return TOKEN_PLAIN;
}

/* one display line. styles holds one style byte per byte of text, so both have the same length. */
typedef struct {
    ByteSlice text;
    ByteSlice styles;
} MarkupLine;

/* the rendered lines. truncated is set when a limit cut the input or the output short. */
typedef struct {
    MarkupLine* lines;
    uint32_t count;
    bool truncated;
} MarkupDoc;

/*
 * limits for a render. width is the column budget of one line and must be at least 1. output
 * stops at max_lines lines or max_bytes bytes of text, whichever comes first. with literal set
 * the input is plain text: no markup is interpreted, but lines are still wrapped.
 */
typedef struct {
    uint32_t width;
    uint32_t max_lines;
    uint32_t max_bytes;
    bool literal;
} MarkupOptions;

/*
 * renders markdown, such as the value of an LSP MarkupContent, into styled and hard-wrapped
 * display lines allocated from arena. it understands fenced code blocks, inline code, headings,
 * bold, italic and bullet or numbered lists. anything else stays as plain text, and unbalanced
 * markers are kept literally. fenced code and long words are broken at the column width, prose is
 * broken at spaces. columns are counted in code points. runs of blank lines collapse into one and
 * leading and trailing blank lines are dropped.
 *
 * fails only when the arena cannot satisfy an allocation.
 */
[[nodiscard]] ExecStatus markup_render(
    Arena* arena,
    ByteSlice markdown,
    MarkupOptions options,
    MarkupDoc* out
);
