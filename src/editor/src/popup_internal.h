/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/popup.h"
#include "term/grid.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

constexpr u32 POPUP_HOVER_ROWS_MAX = 12;

typedef struct {
    CellGrid* grid;
    CellColor foreground;
    CellColor background;
    WidthMode width_mode;
} Pen;

typedef struct {
    u16 row;
    u16 column;
    u32 max_cols;
    ByteSlice text;
    CellColor foreground;
    u8 attrs;
} TextRunSpec;

/**
 * counts newline-separated lines in a byte slice, always returning at least one.
 *
 * @param slice source text slice.
 * @return total line count.
 */
[[nodiscard]] static inline u32 popup_line_count(ByteSlice slice) {
    u32 lines = 1U;
    for (u64 i = 0; i < slice.len; i += 1U) {
        if (slice.ptr[i] == '\n') {
            lines += 1U;
        }
    }
    return lines;
}

/**
 * reports whether a decoded text token represents a raw byte or ASCII control.
 *
 * @param token decoded UTF-8 token, must not be null.
 * @return true for raw bytes, bytes below 0x20, or DEL (0x7F).
 */
[[nodiscard]] static inline bool popup_is_control(const TextToken* token) {
    if (token->is_raw_byte) {
        return true;
    }
    if (token->codepoint < 0x20U) {
        return true;
    }
    return token->codepoint == 0x7FU;
}

/**
 * computes the display column width of a grapheme cluster, clamped to two cells.
 *
 * @param pen active drawing pen providing width mode, must not be null.
 * @param cluster grapheme cluster bytes.
 * @param control true when the cluster represents a control byte shown as '?'.
 * @return display width in cells (0, 1, or 2).
 */
[[nodiscard]] static inline u32 popup_cluster_width(
    const Pen* pen,
    ByteSlice cluster,
    bool control
) {
    if (control) {
        return 1U;
    }
    return min_u32(grapheme_width(cluster, pen->width_mode), 2U);
}

/**
 * draws text clipped to max_cols display columns, replacing control bytes with '?'.
 *
 * stops early if *status becomes non-OK.
 *
 * @param pen active drawing pen, must not be null.
 * @param spec placement, clipping limit, text, and style, must not be null.
 * @param status in/out grid write status, must not be null.
 * @return number of display columns written.
 */
u32 popup_put_text(const Pen* pen, const TextRunSpec* spec, ExecStatus* status);

/**
 * fills a horizontal cell span with spaces using the pen's colors.
 *
 * @param pen active drawing pen, must not be null.
 * @param row zero-based target grid row.
 * @param column zero-based starting grid column.
 * @param width number of cells to fill.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] ExecStatus popup_fill_row(const Pen* pen, u16 row, u16 column, u32 width);

/**
 * measures the display column width of a UTF-8 slice using the pen's width mode.
 *
 * @param pen active drawing pen, must not be null.
 * @param text UTF-8 byte slice to measure.
 * @return total width in display columns.
 */
[[nodiscard]] u32 popup_text_cols(const Pen* pen, ByteSlice text);

/**
 * picks the top row for a popup box, preferring below the cursor and falling back above.
 *
 * @param grid target cell grid, must not be null.
 * @param cursor_row zero-based cursor row.
 * @param rows popup height in rows.
 * @param out output receiving the chosen top row, must not be null.
 * @return true when the popup fits either below or above the cursor.
 */
[[nodiscard]] bool popup_place_rows(const CellGrid* grid, u16 cursor_row, u32 rows, u16* out);

/**
 * clamps a desired popup starting column so the box stays within the grid width.
 *
 * @param grid target cell grid, must not be null.
 * @param want preferred zero-based left column.
 * @param width popup width in columns.
 * @return clamped zero-based left column.
 */
[[nodiscard]] u16 popup_place_col(const CellGrid* grid, u16 want, u32 width);
