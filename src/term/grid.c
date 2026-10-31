#include "term/grid.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <string.h>

static Cell make_blank_cell(void) {
    Cell c = {
        .fg = color_default(),
        .bg = color_default(),
        .attrs = 0,
        .width = 1,
        .len_tag = 1,
    };
    c.cluster.inline_bytes[0] = ' ';
    return c;
}

static Cell* mut_cell_at(CellGrid* grid, uint16_t row, uint16_t col) {
    uint64_t idx = (uint64_t)row * (uint64_t)grid->cols + (uint64_t)col;
    return &((Cell*)grid->cells.data)[idx];
}

static bool cell_equals(
    const CellGrid* ga,
    const Cell* a,
    const CellGrid* gb,
    const Cell* b
) {
    if (
        !color_eq(a->fg, b->fg)
        || !color_eq(a->bg, b->bg)
        || a->attrs != b->attrs
        || a->width != b->width
    ) {
        return false;
    }
    if (a->len_tag != CELL_LEN_OVERFLOW && b->len_tag != CELL_LEN_OVERFLOW) {
        if (a->len_tag != b->len_tag) {
            return false;
        }
        return a->len_tag == 0U
            || memcmp(a->cluster.inline_bytes, b->cluster.inline_bytes, (size_t)a->len_tag) == 0;
    }
    return slice_eq(cell_grid_cell_bytes(ga, a), cell_grid_cell_bytes(gb, b));
}

static ExecStatus append_cstr(HeapBuf* out, const char* s) {
    ByteSlice sl = slice_from_cstr(s);
    return heap_buf_append(out, sl.ptr, sl.len);
}

static ExecStatus append_u32(HeapBuf* out, uint32_t v) {
    uint8_t buf[10] = { 0 };
    uint32_t n = 0;
    do {
        buf[n] = u8_from_u32('0' + (v % 10U));
        v /= 10U;
        n += 1U;
    } while (v > 0);
    for (uint32_t i = 0; i < n / 2U; i += 1U) {
        uint8_t tmp = buf[i];
        buf[i] = buf[n - 1U - i];
        buf[n - 1U - i] = tmp;
    }
    return heap_buf_append(out, buf, (uint64_t)n);
}

static ExecStatus append_sgr_code(HeapBuf* out, bool* first, uint32_t code) {
    if (!*first) {
        uint8_t semi = ';';
        ExecStatus st = heap_buf_append(out, &semi, 1ULL);
        if (st != STATUS_OK) {
            return st;
        }
    }
    *first = false;
    return append_u32(out, code);
}

static ExecStatus append_sgr_rgb(
    HeapBuf* out,
    bool* first,
    uint32_t prefix_code,
    CellColor c
) {
    ExecStatus st = append_sgr_code(out, first, prefix_code);
    if (st != STATUS_OK) {
        return st;
    }
    st = append_sgr_code(out, first, 2U);
    if (st != STATUS_OK) {
        return st;
    }
    st = append_sgr_code(out, first, (c.raw >> 16) & 0xFFU);
    if (st != STATUS_OK) {
        return st;
    }
    st = append_sgr_code(out, first, (c.raw >> 8) & 0xFFU);
    if (st != STATUS_OK) {
        return st;
    }
    return append_sgr_code(out, first, c.raw & 0xFFU);
}

static ExecStatus emit_sgr_diff(
    HeapBuf* out,
    CellColor* cur_fg,
    CellColor* cur_bg,
    uint8_t* cur_attrs,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    if (color_eq(*cur_fg, fg) && color_eq(*cur_bg, bg) && *cur_attrs == attrs) {
        return STATUS_OK;
    }
    ExecStatus st = append_cstr(out, "\x1b[");
    if (st != STATUS_OK) {
        return st;
    }
    bool first = true;
    if ((*cur_attrs & (uint8_t)~attrs) != 0U) {
        st = append_sgr_code(out, &first, 0U);
        if (st != STATUS_OK) {
            return st;
        }
        *cur_attrs = 0U;
        *cur_fg = color_default();
        *cur_bg = color_default();
    }
    uint8_t add_attrs = u8_from_u32((uint32_t)attrs & (uint32_t)(uint8_t)~(*cur_attrs));
    if ((add_attrs & CELL_ATTR_BOLD) != 0U) {
        st = append_sgr_code(out, &first, 1U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if ((add_attrs & CELL_ATTR_DIM) != 0U) {
        st = append_sgr_code(out, &first, 2U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if ((add_attrs & CELL_ATTR_ITALIC) != 0U) {
        st = append_sgr_code(out, &first, 3U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if ((add_attrs & CELL_ATTR_UNDERLINE) != 0U) {
        st = append_sgr_code(out, &first, 4U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if ((add_attrs & CELL_ATTR_REVERSE) != 0U) {
        st = append_sgr_code(out, &first, 7U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (!color_eq(*cur_fg, fg)) {
        if (color_is_default(fg)) {
            st = append_sgr_code(out, &first, 39U);
        } else {
            st = append_sgr_rgb(out, &first, 38U, fg);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (!color_eq(*cur_bg, bg)) {
        if (color_is_default(bg)) {
            st = append_sgr_code(out, &first, 49U);
        } else {
            st = append_sgr_rgb(out, &first, 48U, bg);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    uint8_t m = 'm';
    st = heap_buf_append(out, &m, 1ULL);
    if (st != STATUS_OK) {
        return st;
    }
    *cur_fg = fg;
    *cur_bg = bg;
    *cur_attrs = attrs;
    return STATUS_OK;
}

static ExecStatus emit_cursor_move(HeapBuf* out, uint16_t row, uint16_t col) {
    ExecStatus st = append_cstr(out, "\x1b[");
    if (st != STATUS_OK) {
        return st;
    }
    st = append_u32(out, (uint32_t)row + 1U);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t semi = ';';
    st = heap_buf_append(out, &semi, 1ULL);
    if (st != STATUS_OK) {
        return st;
    }
    st = append_u32(out, (uint32_t)col + 1U);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t h = 'H';
    return heap_buf_append(out, &h, 1ULL);
}

[[nodiscard]] ExecStatus cell_grid_init(CellGrid* grid, uint16_t rows, uint16_t cols) {
    assert(grid != nullptr);
    heap_buf_init(&grid->cells);
    heap_buf_init(&grid->overflow_pool);
    grid->rows = rows;
    grid->cols = cols;
    uint64_t total = (uint64_t)rows * (uint64_t)cols;
    ExecStatus st = heap_buf_resize(&grid->cells, total * (uint64_t)sizeof(Cell));
    if (st != STATUS_OK) {
        cell_grid_destroy(grid);
        return st;
    }
    cell_grid_clear(grid);
    return STATUS_OK;
}

void cell_grid_destroy(CellGrid* grid) {
    assert(grid != nullptr);
    heap_buf_destroy(&grid->overflow_pool);
    heap_buf_destroy(&grid->cells);
    *grid = (CellGrid){ 0 };
}

[[nodiscard]] ExecStatus cell_grid_resize(CellGrid* grid, uint16_t rows, uint16_t cols) {
    assert(grid != nullptr);
    uint64_t total = (uint64_t)rows * (uint64_t)cols;
    ExecStatus st = heap_buf_resize(&grid->cells, total * (uint64_t)sizeof(Cell));
    if (st != STATUS_OK) {
        return st;
    }
    grid->rows = rows;
    grid->cols = cols;
    cell_grid_clear(grid);
    return STATUS_OK;
}

void cell_grid_clear(CellGrid* grid) {
    assert(grid != nullptr);
    grid->overflow_pool.len = 0;
    uint64_t total = (uint64_t)grid->rows * (uint64_t)grid->cols;
    Cell* cells = (Cell*)grid->cells.data;
    Cell blank = make_blank_cell();
    for (uint64_t i = 0; i < total; i += 1ULL) {
        cells[i] = blank;
    }
}

[[nodiscard]] ExecStatus cell_grid_put(
    CellGrid* grid,
    uint16_t row,
    uint16_t col,
    ByteSlice cluster,
    uint8_t width,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    assert(grid != nullptr);
    assert(cluster.ptr != nullptr || cluster.len == 0);
    if (row >= grid->rows || col >= grid->cols) {
        return STATUS_OK;
    }
    Cell* target = mut_cell_at(grid, row, col);
    if (target->width == 0U && col > 0U) {
        Cell* left = mut_cell_at(grid, row, u16_from_u32((uint32_t)col - 1U));
        if (left->width == 2U) {
            *left = make_blank_cell();
        }
    } else if (target->width == 2U && (uint32_t)col + 1U < grid->cols) {
        Cell* right = mut_cell_at(grid, row, u16_from_u32((uint32_t)col + 1U));
        if (right->width == 0U) {
            *right = make_blank_cell();
        }
    }

    uint8_t norm_width = width == 2U ? 2U : 1U;
    if (norm_width == 2U && (uint32_t)col + 1U >= grid->cols) {
        *target = make_blank_cell();
        target->fg = fg;
        target->bg = bg;
        target->attrs = attrs;
        return STATUS_OK;
    }

    Cell next = {
        .fg = fg,
        .bg = bg,
        .attrs = attrs,
        .width = norm_width,
    };
    if (cluster.len == 0) {
        next.len_tag = 1U;
        next.cluster.inline_bytes[0] = ' ';
    } else if (cluster.len <= (uint64_t)CELL_INLINE_CAP) {
        next.len_tag = u8_from_u64(cluster.len);
        core_memcpy(next.cluster.inline_bytes, cluster.ptr, cluster.len);
    } else {
        if (grid->overflow_pool.len > UINT32_MAX || cluster.len > UINT32_MAX) {
            return STATUS_ERR_OVERFLOW;
        }
        uint32_t off = u32_from_u64(grid->overflow_pool.len);
        uint32_t len = u32_from_u64(cluster.len);
        ExecStatus st = heap_buf_append(&grid->overflow_pool, cluster.ptr, cluster.len);
        if (st != STATUS_OK) {
            return st;
        }
        next.len_tag = CELL_LEN_OVERFLOW;
        next.cluster.overflow.off = off;
        next.cluster.overflow.len = len;
    }

    if (norm_width == 2U) {
        Cell* right = mut_cell_at(grid, row, u16_from_u32((uint32_t)col + 1U));
        if (right->width == 2U && (uint32_t)col + 2U < grid->cols) {
            Cell* right_trail = mut_cell_at(grid, row, u16_from_u32((uint32_t)col + 2U));
            if (right_trail->width == 0U) {
                *right_trail = make_blank_cell();
            }
        }
        *right = (Cell){
            .fg = fg,
            .bg = bg,
            .attrs = attrs,
            .width = 0U,
            .len_tag = 0U,
        };
    }

    *target = next;
    return STATUS_OK;
}

ByteSlice cell_grid_cell_bytes(const CellGrid* grid, const Cell* cell) {
    assert(grid != nullptr);
    assert(cell != nullptr);
    if (cell->len_tag == 0U) {
        return slice_empty();
    }
    if (cell->len_tag == CELL_LEN_OVERFLOW) {
        uint64_t off = cell->cluster.overflow.off;
        uint64_t len = cell->cluster.overflow.len;
        assert(off <= grid->overflow_pool.len && len <= grid->overflow_pool.len - off);
        return slice_from_parts(grid->overflow_pool.data + off, len);
    }
    assert(cell->len_tag <= CELL_INLINE_CAP);
    return slice_from_parts(cell->cluster.inline_bytes, (uint64_t)cell->len_tag);
}

const Cell* cell_grid_at(const CellGrid* grid, uint16_t row, uint16_t col) {
    assert(grid != nullptr);
    assert(row < grid->rows && col < grid->cols);
    uint64_t idx = (uint64_t)row * (uint64_t)grid->cols + (uint64_t)col;
    return &((const Cell*)grid->cells.data)[idx];
}

[[nodiscard]] ExecStatus composer_init(ScreenComposer* comp, uint16_t rows, uint16_t cols) {
    assert(comp != nullptr);
    *comp = (ScreenComposer){
        .rows = rows,
        .cols = cols,
        .force_full = true,
    };
    ExecStatus st = cell_grid_init(&comp->front, rows, cols);
    if (st != STATUS_OK) {
        return st;
    }
    st = cell_grid_init(&comp->back, rows, cols);
    if (st != STATUS_OK) {
        cell_grid_destroy(&comp->front);
        return st;
    }
    return STATUS_OK;
}

void composer_destroy(ScreenComposer* comp) {
    assert(comp != nullptr);
    cell_grid_destroy(&comp->back);
    cell_grid_destroy(&comp->front);
    *comp = (ScreenComposer){ 0 };
}

[[nodiscard]] ExecStatus composer_resize(ScreenComposer* comp, uint16_t rows, uint16_t cols) {
    assert(comp != nullptr);
    ExecStatus st = cell_grid_resize(&comp->front, rows, cols);
    if (st != STATUS_OK) {
        return st;
    }
    st = cell_grid_resize(&comp->back, rows, cols);
    if (st != STATUS_OK) {
        return st;
    }
    comp->rows = rows;
    comp->cols = cols;
    comp->force_full = true;
    return STATUS_OK;
}

void composer_begin_frame(ScreenComposer* comp) {
    assert(comp != nullptr);
    cell_grid_clear(&comp->back);
}

[[nodiscard]] ExecStatus composer_flush(
    ScreenComposer* comp,
    uint16_t cursor_row,
    uint16_t cursor_col,
    CursorShape shape,
    bool cursor_visible,
    HeapBuf* out_ansi
) {
    assert(comp != nullptr);
    assert(out_ansi != nullptr);
    out_ansi->len = 0;

    ExecStatus st = append_cstr(out_ansi, "\x1b[?2026h");
    if (st != STATUS_OK) {
        return st;
    }
    if (comp->force_full) {
        st = append_cstr(out_ansi, "\x1b[0m");
        if (st != STATUS_OK) {
            return st;
        }
    }

    CellColor cur_fg = color_default();
    CellColor cur_bg = color_default();
    uint8_t cur_attrs = 0U;
    bool hw_valid = false;
    uint16_t hw_row = 0;
    uint16_t hw_col = 0;

    for (uint16_t r = 0; r < comp->rows; r += 1U) {
        for (uint16_t c = 0; c < comp->cols; c += 1U) {
            const Cell* bcell = cell_grid_at(&comp->back, r, c);
            if (bcell->width == 0U) {
                continue;
            }
            const Cell* fcell = cell_grid_at(&comp->front, r, c);
            if (!comp->force_full && cell_equals(&comp->back, bcell, &comp->front, fcell)) {
                continue;
            }
            if (!hw_valid || hw_row != r || hw_col != c) {
                st = emit_cursor_move(out_ansi, r, c);
                if (st != STATUS_OK) {
                    return st;
                }
                hw_row = r;
                hw_col = c;
                hw_valid = true;
            }
            st = emit_sgr_diff(
                out_ansi,
                &cur_fg,
                &cur_bg,
                &cur_attrs,
                bcell->fg,
                bcell->bg,
                bcell->attrs
            );
            if (st != STATUS_OK) {
                return st;
            }
            ByteSlice bytes = cell_grid_cell_bytes(&comp->back, bcell);
            if (bytes.len == 0) {
                uint8_t sp = ' ';
                st = heap_buf_append(out_ansi, &sp, 1ULL);
            } else {
                st = heap_buf_append(out_ansi, bytes.ptr, bytes.len);
            }
            if (st != STATUS_OK) {
                return st;
            }
            hw_col = u16_from_u32((uint32_t)hw_col + bcell->width);
        }
    }

    if (cur_attrs != 0U || !color_is_default(cur_fg) || !color_is_default(cur_bg)) {
        st = append_cstr(out_ansi, "\x1b[0m");
        if (st != STATUS_OK) {
            return st;
        }
    }

    st = append_cstr(out_ansi, cursor_visible ? "\x1b[?25h\x1b[" : "\x1b[?25l\x1b[");
    if (st != STATUS_OK) {
        return st;
    }
    st = append_u32(out_ansi, (uint32_t)shape);
    if (st != STATUS_OK) {
        return st;
    }
    st = append_cstr(out_ansi, " q");
    if (st != STATUS_OK) {
        return st;
    }
    if (comp->rows > 0U && comp->cols > 0U) {
        uint16_t clamped_r = cursor_row < comp->rows
            ? cursor_row
            : u16_from_u32((uint32_t)comp->rows - 1U);
        uint16_t clamped_c = cursor_col < comp->cols
            ? cursor_col
            : u16_from_u32((uint32_t)comp->cols - 1U);
        st = emit_cursor_move(out_ansi, clamped_r, clamped_c);
        if (st != STATUS_OK) {
            return st;
        }
    }
    st = append_cstr(out_ansi, "\x1b[?2026l");
    if (st != STATUS_OK) {
        return st;
    }

    CellGrid tmp = comp->front;
    comp->front = comp->back;
    comp->back = tmp;
    comp->force_full = false;
    return STATUS_OK;
}
