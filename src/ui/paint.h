#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/icons.h"

#include <stdint.h>

/*
 * A left-to-right writer over one span of a grid row. Nothing is drawn outside the span: text
 * that does not fit is clipped at a grapheme boundary and a wide cluster that would straddle the
 * end is dropped. used counts the columns written so far; ui_row_seek moves it, so a caller can
 * paint right-aligned runs after left-aligned ones.
 */
typedef struct {
    CellGrid* grid;
    uint16_t row;
    uint16_t x;
    uint16_t width;
    uint16_t used;
    WidthMode width_mode;
    bool nerd;
} UiRow;

UiRow ui_row_make(
    CellGrid* grid,
    uint16_t row,
    uint16_t x,
    uint16_t width,
    WidthMode width_mode,
    bool nerd
);

uint16_t ui_row_free(const UiRow* row);
void ui_row_seek(UiRow* row, uint16_t used);

/* Spaces over the whole span, whatever was drawn before. */
[[nodiscard]] ExecStatus ui_row_fill(UiRow* row, CellColor fg, CellColor bg, uint8_t attrs);
[[nodiscard]] ExecStatus ui_row_spaces(
    UiRow* row,
    uint32_t count,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
);
[[nodiscard]] ExecStatus ui_row_text(
    UiRow* row,
    ByteSlice text,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
);

/* The icon's glyph in one cell, with nothing after it: for separators between segments. */
[[nodiscard]] ExecStatus ui_row_glyph(
    UiRow* row,
    IconId id,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
);

/* The icon's glyph in one cell followed by a blank cell (see icons.h). */
[[nodiscard]] ExecStatus ui_row_icon(
    UiRow* row,
    IconId id,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
);

uint32_t ui_text_cols(ByteSlice text, WidthMode width_mode);

/* The longest prefix of text, cut at a grapheme boundary, that takes at most cols cells. */
ByteSlice ui_text_fit(ByteSlice text, uint32_t cols, WidthMode width_mode);

constexpr uint32_t UI_U64_DIGITS_MAX = 20;

/* Decimal text of value into out, which holds UI_U64_DIGITS_MAX bytes; returns its length. */
uint32_t ui_u64_text(uint8_t* out, uint64_t value);
