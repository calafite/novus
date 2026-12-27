/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#include "ui/paint.h"

#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"
#include "ui/icons.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t UI_CLUSTER_MAX_CELLS = 2;

UiRow ui_row_make(
    CellGrid* grid,
    uint16_t row,
    uint16_t x,
    uint16_t width,
    WidthMode width_mode,
    bool nerd
) {
    assert(grid != nullptr);
    assert(row < cell_grid_rows(grid));
    assert((uint32_t)x + width <= cell_grid_cols(grid));
    return (UiRow){
        .grid = grid,
        .row = row,
        .x = x,
        .width = width,
        .used = 0,
        .width_mode = width_mode,
        .nerd = nerd,
    };
}

uint16_t ui_row_free(const UiRow* row) {
    return u16_from_u32((uint32_t)row->width - row->used);
}

void ui_row_seek(UiRow* row, uint16_t used) {
    row->used = used < row->width ? used : row->width;
}

static ExecStatus put_cell(
    UiRow* row,
    ByteSlice cluster,
    uint8_t cells,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    assert((uint32_t)row->used + cells <= row->width);
    ExecStatus st = cell_grid_put(
        row->grid, (CellPutSpec){
                       .row = row->row,
                       .column = u16_from_u32((uint32_t)row->x + row->used),
                       .cluster = cluster,
                       .width = cells,
                       .style = { .foreground = fg, .background = bg, .attrs = attrs },
                   }
    );
    if (st == STATUS_OK) {
        row->used = u16_from_u32((uint32_t)row->used + cells);
    }
    return st;
}

[[nodiscard]] ExecStatus ui_row_fill(UiRow* row, CellColor fg, CellColor bg, uint8_t attrs) {
    uint16_t keep = row->used;
    row->used = 0;
    ExecStatus st = ui_row_spaces(row, row->width, fg, bg, attrs);
    row->used = keep;
    return st;
}

[[nodiscard]] ExecStatus ui_row_spaces(
    UiRow* row,
    uint32_t count,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    ByteSlice space = slice_from_cstr(" ");
    uint32_t room = ui_row_free(row);
    for (uint32_t i = 0; i < count && i < room; i += 1U) {
        ExecStatus st = put_cell(row, space, 1, fg, bg, attrs);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static uint32_t cluster_cells(ByteSlice cluster, WidthMode width_mode, bool* out_control) {
    TextToken tok = { 0 };
    bool decoded = utf8_decode_next(cluster, 0, &tok);
    assert(decoded);
    (void)decoded;
    *out_control = token_is_control(tok);
    if (*out_control) {
        return 1;
    }
    return min_u32(grapheme_width(cluster, width_mode), UI_CLUSTER_MAX_CELLS);
}

[[nodiscard]] ExecStatus ui_row_text(
    UiRow* row,
    ByteSlice text,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        off = next;
        bool control = false;
        uint32_t cells = cluster_cells(cluster, row->width_mode, &control);
        if (control) {
            cluster = slice_from_cstr("?");
        }
        if (cells == 0) {
            continue;
        }
        if (cells > ui_row_free(row)) {
            break;
        }
        ExecStatus st = put_cell(row, cluster, u8_from_u32(cells), fg, bg, attrs);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ui_row_glyph(
    UiRow* row,
    IconId id,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    ByteSlice text = icon_text(id, row->nerd);
    if (!row->nerd) {
        return ui_row_text(row, text, fg, bg, attrs);
    }
    if (ui_row_free(row) < 1U) {
        return STATUS_OK;
    }
    return put_cell(row, text, 1, fg, bg, attrs);
}

[[nodiscard]] ExecStatus ui_row_icon(
    UiRow* row,
    IconId id,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    ExecStatus st = ui_row_glyph(row, id, fg, bg, attrs);
    if (st != STATUS_OK) {
        return st;
    }
    return ui_row_spaces(row, 1, fg, bg, attrs);
}

uint32_t ui_text_cols(ByteSlice text, WidthMode width_mode) {
    uint32_t cols = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        bool control = false;
        cols += cluster_cells(slice_sub(text, off, next), width_mode, &control);
        off = next;
    }
    return cols;
}

ByteSlice ui_text_fit(ByteSlice text, uint32_t cols, WidthMode width_mode) {
    uint32_t used = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        bool control = false;
        uint32_t cells = cluster_cells(slice_sub(text, off, next), width_mode, &control);
        if (used + cells > cols) {
            break;
        }
        used += cells;
        off = next;
    }
    return slice_take(text, off);
}

uint32_t ui_u64_text(uint8_t* out, uint64_t value) {
    uint8_t rev[UI_U64_DIGITS_MAX];
    uint32_t count = 0;
    do {
        rev[count] = u8_from_u64('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0);
    for (uint32_t i = 0; i < count; i += 1U) {
        out[i] = rev[count - 1U - i];
    }
    return count;
}
