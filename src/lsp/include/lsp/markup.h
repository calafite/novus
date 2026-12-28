/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

constexpr u8 MARKUP_BOLD = 1U << 0;
constexpr u8 MARKUP_ITALIC = 1U << 1;
constexpr u8 MARKUP_CODE = 1U << 7;
constexpr u8 MARKUP_HEADING = 1U << 3;
constexpr u8 MARKUP_TOKEN_SHIFT = 0;
constexpr u8 MARKUP_TOKEN_MASK = 0x1FU;
constexpr u8 MARKUP_TOKEN_PRESENT = 1U << 6;

/**
 * decode the optional syntax token from one rendered style byte.
 *
 * the token-present bit separates lexer tags from markdown emphasis flags. invalid tags and
 * unflagged bytes return TOKEN_PLAIN.
 */
static inline TokenKind markup_token_kind(u8 style) {
    if ((style & MARKUP_TOKEN_PRESENT) == 0) {
        return TOKEN_PLAIN;
    }
    u8 packed = narrow_u8(static_cast(u32, style & MARKUP_TOKEN_MASK) >> MARKUP_TOKEN_SHIFT);
    if (packed > TOKEN_DIFF_HEADER) {
        return TOKEN_PLAIN;
    }
    switch (static_cast(TokenKind, packed)) {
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

typedef struct {
    ByteSlice text;
    ByteSlice styles;
} MarkupLine;

typedef struct {
    MarkupLine* lines;
    u32 count;
    bool truncated;
} MarkupDoc;

typedef struct {
    u32 width;
    u32 max_lines;
    u32 max_bytes;
    bool literal;
} MarkupOptions;

/**
 * render markdown into styled and hard-wrapped display lines allocated from arena.
 *
 * supports fenced code blocks with built-in syntax highlighting, inline code, headings,
 * bold, italic, and bullet or numbered lists. literal mode disables markup parsing while
 * keeping line wrapping. fails only when arena allocation fails.
 */
[[nodiscard]] ExecStatus markup_render(
    Allocator allocator,
    Arena* arena,
    ByteSlice markdown,
    MarkupOptions options,
    MarkupDoc* out
);
