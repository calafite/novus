/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/icons.h"

/**
 * configures a left-to-right row writer bound to one horizontal span of a grid.
 */
typedef struct {
    CellGrid* grid;
    u16 row;
    u16 x;
    u16 width;
    WidthMode width_mode;
    bool nerd;
} UiRowSpec;

/**
 * tracks a left-to-right writer over one span of a grid row. nothing is drawn
 * outside the span; wide clusters that would straddle the right edge are dropped.
 */
typedef struct {
    CellGrid* grid;
    u16 row;
    u16 x;
    u16 width;
    u16 used;
    WidthMode width_mode;
    bool nerd;
} UiRow;

/**
 * constructs a row writer initialized at column offset zero within spec.
 *
 * @param spec grid target, row coordinates, width mode, and icon style.
 * @return initialized row writer.
 */
[[nodiscard]] UiRow ui_row_make(UiRowSpec spec);

/**
 * returns the number of unused columns remaining inside the row span.
 *
 * @param row non-null row writer to inspect.
 * @return remaining column capacity.
 */
[[nodiscard]] u16 ui_row_free(const UiRow* row);

/**
 * moves the row cursor to used, clamped to the span width.
 *
 * @param row non-null row writer to reposition.
 * @param used target offset from the span origin.
 */
void ui_row_seek(UiRow* row, u16 used);

/**
 * fills the entire span with space cells without altering the writer cursor.
 *
 * @param row non-null row writer to fill.
 * @param foreground cell foreground color.
 * @param background cell background color.
 * @param attrs bitmask of CELL_ATTR_* flags.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ui_row_fill(
    UiRow* row,
    CellColor foreground,
    CellColor background,
    u8 attrs
);

/**
 * writes up to count space cells, clipped to remaining span width.
 *
 * @param row non-null row writer to advance.
 * @param count requested number of spaces.
 * @param foreground cell foreground color.
 * @param background cell background color.
 * @param attrs bitmask of CELL_ATTR_* flags.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ui_row_spaces(
    UiRow* row,
    u32 count,
    CellColor foreground,
    CellColor background,
    u8 attrs
);

/**
 * writes UTF-8 text clipped at a grapheme boundary within remaining span width.
 *
 * @param row non-null row writer to advance.
 * @param text UTF-8 byte slice to draw.
 * @param foreground cell foreground color.
 * @param background cell background color.
 * @param attrs bitmask of CELL_ATTR_* flags.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ui_row_text(
    UiRow* row,
    ByteSlice text,
    CellColor foreground,
    CellColor background,
    u8 attrs
);

/**
 * draws an icon glyph alone in one cell without a trailing space.
 *
 * @param row non-null row writer to advance.
 * @param id icon identifier.
 * @param foreground cell foreground color.
 * @param background cell background color.
 * @param attrs bitmask of CELL_ATTR_* flags.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ui_row_glyph(
    UiRow* row,
    IconId id,
    CellColor foreground,
    CellColor background,
    u8 attrs
);

/**
 * draws an icon glyph followed by one blank space cell.
 *
 * @param row non-null row writer to advance.
 * @param id icon identifier.
 * @param foreground cell foreground color.
 * @param background cell background color.
 * @param attrs bitmask of CELL_ATTR_* flags.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ui_row_icon(
    UiRow* row,
    IconId id,
    CellColor foreground,
    CellColor background,
    u8 attrs
);

/**
 * computes the display column width of UTF-8 text under width_mode.
 *
 * @param text UTF-8 byte slice to measure.
 * @param width_mode terminal width policy.
 * @return total display columns.
 */
[[nodiscard]] u32 ui_text_cols(ByteSlice text, WidthMode width_mode);

/**
 * returns the longest grapheme-aligned prefix fitting within cols columns.
 *
 * @param text UTF-8 byte slice to truncate.
 * @param cols maximum display column budget.
 * @param width_mode terminal width policy.
 * @return prefix slice fitting within cols.
 */
[[nodiscard]] ByteSlice ui_text_fit(ByteSlice text, u32 cols, WidthMode width_mode);

constexpr u32 UI_U64_DIGITS_MAX = 20U;

/**
 * formats an unsigned 64-bit integer as base-10 ASCII digits into out_digits.
 *
 * @param out_digits destination buffer holding at least UI_U64_DIGITS_MAX bytes.
 * @param value integer value to format.
 * @return number of ASCII digits written.
 */
[[nodiscard]] u32 ui_u64_text(u8* out_digits, u64 value);
