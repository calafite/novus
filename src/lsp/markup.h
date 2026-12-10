#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/* Style bits carried by every byte of a rendered line. They combine freely. */
constexpr uint8_t MARKUP_BOLD = 1U << 0;
constexpr uint8_t MARKUP_ITALIC = 1U << 1;
constexpr uint8_t MARKUP_CODE = 1U << 2;
constexpr uint8_t MARKUP_HEADING = 1U << 3;

/* One display line. styles holds one style byte per byte of text, so both have the same length. */
typedef struct {
    ByteSlice text;
    ByteSlice styles;
} MarkupLine;

typedef struct {
    MarkupLine* lines;
    uint32_t count;
} MarkupDoc;

/*
 * Limits for a render. width is the column budget of one line and must be at least 1. Output
 * stops at max_lines lines or max_bytes bytes of text, whichever comes first. With literal set
 * the input is plain text: no markup is interpreted, but lines are still wrapped.
 */
typedef struct {
    uint32_t width;
    uint32_t max_lines;
    uint32_t max_bytes;
    bool literal;
} MarkupOptions;

/*
 * Renders markdown, such as the value of an LSP MarkupContent, into styled and hard-wrapped
 * display lines allocated from arena. It understands fenced code blocks, inline code, headings,
 * bold, italic and bullet or numbered lists. Anything else stays as plain text, and unbalanced
 * markers are kept literally. Fenced code and long words are broken at the column width, prose is
 * broken at spaces. Columns are counted in code points. Runs of blank lines collapse into one and
 * leading and trailing blank lines are dropped.
 *
 * Fails only when the arena cannot satisfy an allocation.
 */
[[nodiscard]] ExecStatus markup_render(
    Arena* arena,
    ByteSlice markdown,
    MarkupOptions options,
    MarkupDoc* out
);
