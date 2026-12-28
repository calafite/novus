/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "ui/paint.h"

#include "text/grapheme.h"
#include "text/utf8.h"

#include <assert.h>

static constexpr u32 UI_CLUSTER_MAX_CELLS = 2U;

/**
 * constructs a row writer initialized at column offset zero within spec.
 *
 * @param spec grid target, row coordinates, width mode, and icon style.
 * @return initialized row writer.
 */
[[nodiscard]] UiRow ui_row_make(UiRowSpec spec) {
    assert(spec.grid != nullptr);
    assert(spec.row < cell_grid_rows(spec.grid));
    assert(static_cast(u32, spec.x) + spec.width <= cell_grid_cols(spec.grid));
    return (UiRow){
        .grid = spec.grid,
        .row = spec.row,
        .x = spec.x,
        .width = spec.width,
        .used = 0U,
        .width_mode = spec.width_mode,
        .nerd = spec.nerd,
    };
}

/**
 * returns the number of unused columns remaining inside the row span.
 *
 * @param row non-null row writer to inspect.
 * @return remaining column capacity.
 */
[[nodiscard]] u16 ui_row_free(const UiRow* row) {
    return narrow_u16(static_cast(u32, row->width) - row->used);
}

/**
 * moves the row cursor to used, clamped to the span width.
 *
 * @param row non-null row writer to reposition.
 * @param used target offset from the span origin.
 */
void ui_row_seek(UiRow* row, u16 used) {
    if (used < row->width) {
        row->used = used;
    } else {
        row->used = row->width;
    }
}

/**
 * writes one styled grapheme cluster into the grid and advances the row cursor.
 *
 * @param row non-null row writer.
 * @param cluster UTF-8 grapheme slice to place.
 * @param cells column width occupied by cluster.
 * @param style visual foreground, background, and attributes.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] static ExecStatus put_cell(UiRow* row, ByteSlice cluster, u8 cells, CellStyle style) {
    assert(static_cast(u32, row->used) + cells <= row->width);
    u16 column = narrow_u16(static_cast(u32, row->x) + row->used);
    CellPutSpec put = {
        .row = row->row,
        .column = column,
        .cluster = cluster,
        .width = cells,
        .style = style,
    };
    TRY(cell_grid_put(row->grid, put));
    row->used = narrow_u16(static_cast(u32, row->used) + cells);
    return STATUS_OK;
}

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
) {
    u16 saved = row->used;
    row->used = 0U;
    ExecStatus status = ui_row_spaces(row, row->width, foreground, background, attrs);
    row->used = saved;
    return status;
}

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
) {
    ByteSlice space = SLICE_LIT(" ");
    CellStyle style = { .foreground = foreground, .background = background, .attrs = attrs };
    u32 room = ui_row_free(row);
    u32 limit = min_u32(count, room);
    for (u32 index = 0U; index < limit; index += 1U) {
        TRY(put_cell(row, space, 1U, style));
    }
    return STATUS_OK;
}

/**
 * computes the display column width of one grapheme cluster and flags controls.
 *
 * @param cluster grapheme cluster bytes.
 * @param width_mode terminal width policy.
 * @param out_control non-null output set when the cluster is a control code.
 * @return column width clamped to UI_CLUSTER_MAX_CELLS.
 */
[[nodiscard]] static u32 cluster_cells(ByteSlice cluster, WidthMode width_mode, bool* out_control) {
    TextToken token = { 0 };
    bool decoded = utf8_decode_next(cluster, 0U, &token);
    assert(decoded);
    static_cast(void, decoded);
    *out_control = token_is_control(token);
    if (*out_control) {
        return 1U;
    }
    return min_u32(grapheme_width(cluster, width_mode), UI_CLUSTER_MAX_CELLS);
}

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
) {
    CellStyle style = { .foreground = foreground, .background = background, .attrs = attrs };
    u64 offset = 0U;
    while (offset < text.len) {
        u64 next = grapheme_next_break(text, offset);
        ByteSlice cluster = slice_sub(text, offset, next);
        offset = next;
        bool control = false;
        u32 cells = cluster_cells(cluster, row->width_mode, &control);
        if (control) {
            cluster = SLICE_LIT("?");
        }
        if (cells == 0U) {
            continue;
        }
        if (cells > ui_row_free(row)) {
            break;
        }
        TRY(put_cell(row, cluster, narrow_u8(cells), style));
    }
    return STATUS_OK;
}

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
) {
    ByteSlice text = icon_text(id, row->nerd);
    if (!row->nerd) {
        return ui_row_text(row, text, foreground, background, attrs);
    }
    if (ui_row_free(row) < 1U) {
        return STATUS_OK;
    }
    CellStyle style = { .foreground = foreground, .background = background, .attrs = attrs };
    return put_cell(row, text, 1U, style);
}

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
) {
    TRY(ui_row_glyph(row, id, foreground, background, attrs));
    return ui_row_spaces(row, 1U, foreground, background, attrs);
}

/**
 * computes the display column width of UTF-8 text under width_mode.
 *
 * @param text UTF-8 byte slice to measure.
 * @param width_mode terminal width policy.
 * @return total display columns.
 */
[[nodiscard]] u32 ui_text_cols(ByteSlice text, WidthMode width_mode) {
    u32 columns = 0U;
    u64 offset = 0U;
    while (offset < text.len) {
        u64 next = grapheme_next_break(text, offset);
        bool control = false;
        columns += cluster_cells(slice_sub(text, offset, next), width_mode, &control);
        offset = next;
    }
    return columns;
}

/**
 * returns the longest grapheme-aligned prefix fitting within cols columns.
 *
 * @param text UTF-8 byte slice to truncate.
 * @param cols maximum display column budget.
 * @param width_mode terminal width policy.
 * @return prefix slice fitting within cols.
 */
[[nodiscard]] ByteSlice ui_text_fit(ByteSlice text, u32 cols, WidthMode width_mode) {
    u32 used = 0U;
    u64 offset = 0U;
    while (offset < text.len) {
        u64 next = grapheme_next_break(text, offset);
        bool control = false;
        u32 cells = cluster_cells(slice_sub(text, offset, next), width_mode, &control);
        if (used + cells > cols) {
            break;
        }
        used += cells;
        offset = next;
    }
    return slice_take(text, offset);
}

/**
 * formats an unsigned 64-bit integer as base-10 ASCII digits into out_digits.
 *
 * @param out_digits destination buffer holding at least UI_U64_DIGITS_MAX bytes.
 * @param value integer value to format.
 * @return number of ASCII digits written.
 */
[[nodiscard]] u32 ui_u64_text(u8* out_digits, u64 value) {
    u8 reversed[UI_U64_DIGITS_MAX];
    u32 count = 0U;
    do {
        reversed[count] = narrow_u8('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    for (u32 index = 0U; index < count; index += 1U) {
        out_digits[index] = reversed[count - 1U - index];
    }
    return count;
}
