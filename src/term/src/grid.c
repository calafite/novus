/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2027-01-01
 */
#include "term/grid.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <string.h>

struct CellGrid {
    Allocator allocator;
    Cell* cells;
    u64 cell_capacity;
    ByteBuffer* overflow_pool;
    u16 rows;
    u16 cols;
};

struct ScreenComposer {
    Allocator allocator;
    CellGrid* front;
    CellGrid* back;
    u16 rows;
    u16 cols;
    bool force_full;
};

typedef struct {
    CellStyle current;
    bool hardware_valid;
    u16 hardware_row;
    u16 hardware_col;
} FlushState;

typedef struct {
    const Cell* cell;
    u16 row;
    u16 column;
} DirtyCell;

/**
 * return a single-column blank space cell with default colors and attributes.
 *
 * @return initialized blank Cell
 */
[[nodiscard]] static Cell make_blank_cell(void) {
    Cell cell = {
        .fg = color_default(),
        .bg = color_default(),
        .attrs = 0U,
        .width = 1U,
        .len_tag = 1U,
    };
    cell.cluster.inline_bytes[0] = ' ';
    return cell;
}

/**
 * return the cell count for the given grid dimensions, checking for overflow.
 *
 * @param rows number of rows
 * @param cols number of columns
 * @param out_total non-null output receiving rows * cols
 * @return execution status; STATUS_OK on success or STATUS_ERR_OVERFLOW on overflow
 */
[[nodiscard]] static ExecStatus compute_cell_count(u16 rows, u16 cols, u64* out_total) {
    u64 total = static_cast(u64, rows) * static_cast(u64, cols);
    if (total > UINT64_MAX / static_cast(u64, sizeof(Cell))) {
        return STATUS_ERR_OVERFLOW;
    }
    *out_total = total;
    return STATUS_OK;
}

/**
 * return a mutable pointer to the cell at row and column within grid.
 *
 * @param grid non-null grid handle
 * @param row zero-based row index strictly less than grid->rows
 * @param column zero-based column index strictly less than grid->cols
 * @return mutable pointer to the target cell
 */
[[nodiscard]] static Cell* mutable_cell_at(CellGrid* grid, u16 row, u16 column) {
    u64 index = static_cast(u64, row) * static_cast(u64, grid->cols) + static_cast(u64, column);
    return &grid->cells[index];
}

/**
 * compare colors, attributes, and display width of two cells.
 *
 * @param left_cell first cell to compare
 * @param right_cell second cell to compare
 * @return true when visual style fields and width match
 */
[[nodiscard]] static bool cell_style_equal(const Cell* left_cell, const Cell* right_cell) {
    if (!color_eq(left_cell->fg, right_cell->fg) || !color_eq(left_cell->bg, right_cell->bg)) {
        return false;
    }
    return left_cell->attrs == right_cell->attrs && left_cell->width == right_cell->width;
}

/**
 * report whether a cell stores its grapheme bytes inline.
 *
 * @param cell non-null cell to inspect
 * @return true when cell does not reference the overflow pool
 */
[[nodiscard]] static bool cell_is_inline(const Cell* cell) {
    return cell->len_tag != CELL_LEN_OVERFLOW;
}

/**
 * compare the inline grapheme bytes of two non-overflow cells.
 *
 * @param left_cell first inline cell
 * @param right_cell second inline cell
 * @return true when inline byte lengths and contents match
 */
[[nodiscard]] static bool inline_bytes_equal(const Cell* left_cell, const Cell* right_cell) {
    if (left_cell->len_tag != right_cell->len_tag) {
        return false;
    }
    if (left_cell->len_tag == 0U) {
        return true;
    }
    return memcmp(
               left_cell->cluster.inline_bytes, right_cell->cluster.inline_bytes,
               static_cast(usize, left_cell->len_tag)
           )
           == 0;
}

/**
 * compare two cells owned by potentially different grids for visual equality.
 *
 * @param left_grid grid owning left_cell
 * @param left_cell first cell to compare
 * @param right_grid grid owning right_cell
 * @param right_cell second cell to compare
 * @return true when colors, attributes, width, and cluster bytes match
 */
[[nodiscard]] static bool cells_equal(
    const CellGrid* left_grid,
    const Cell* left_cell,
    const CellGrid* right_grid,
    const Cell* right_cell
) {
    if (!cell_style_equal(left_cell, right_cell)) {
        return false;
    }
    if (cell_is_inline(left_cell) && cell_is_inline(right_cell)) {
        return inline_bytes_equal(left_cell, right_cell);
    }
    ByteSlice left_bytes = cell_grid_cell_bytes(left_grid, left_cell);
    ByteSlice right_bytes = cell_grid_cell_bytes(right_grid, right_cell);
    return slice_eq(left_bytes, right_bytes);
}

/**
 * append the unsigned decimal representation of value to out.
 *
 * @param out non-null destination byte buffer
 * @param value unsigned 32-bit integer to format
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus append_u32(ByteBuffer* out, u32 value) {
    u8 digits[10] = { 0 };
    u32 count = 0;
    do {
        digits[count] = narrow_u8('0' + (value % 10U));
        value /= 10U;
        count += 1U;
    } while (value > 0U);
    for (u32 index = 0; index < count / 2U; index += 1U) {
        u8 temp = digits[index];
        digits[index] = digits[count - 1U - index];
        digits[count - 1U - index] = temp;
    }
    return byte_buffer_append(out, slice_from_parts(digits, static_cast(u64, count)));
}

/**
 * append one semicolon-separated SGR parameter code to out.
 *
 * @param out non-null destination byte buffer
 * @param is_first non-null flag cleared after the first code is written
 * @param code numeric SGR parameter code
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus append_sgr_code(ByteBuffer* out, bool* is_first, u32 code) {
    if (!*is_first) {
        TRY(byte_buffer_append(out, SLICE_LIT(";")));
    }
    *is_first = false;
    return append_u32(out, code);
}

/**
 * append a 24-bit truecolor SGR parameter tuple using prefix_code (38 or 48).
 *
 * @param out non-null destination byte buffer
 * @param is_first non-null separator state flag
 * @param prefix_code 38 for foreground or 48 for background
 * @param color packed RGB cell color
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus append_sgr_rgb(
    ByteBuffer* out,
    bool* is_first,
    u32 prefix_code,
    CellColor color
) {
    TRY(append_sgr_code(out, is_first, prefix_code));
    TRY(append_sgr_code(out, is_first, 2U));
    TRY(append_sgr_code(out, is_first, (color.raw >> 16) & 0xFFU));
    TRY(append_sgr_code(out, is_first, (color.raw >> 8) & 0xFFU));
    return append_sgr_code(out, is_first, color.raw & 0xFFU);
}

/**
 * append SGR attribute enable codes for every bit set in added_attrs.
 *
 * @param out non-null destination byte buffer
 * @param is_first non-null separator state flag
 * @param added_attrs attribute bitmask newly turned on
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus append_sgr_attrs(ByteBuffer* out, bool* is_first, u8 added_attrs) {
    static const struct {
        u8 flag;
        u32 code;
    } ATTR_CODES[5] = {
        { CELL_ATTR_BOLD, 1U },      { CELL_ATTR_DIM, 2U },     { CELL_ATTR_ITALIC, 3U },
        { CELL_ATTR_UNDERLINE, 4U }, { CELL_ATTR_REVERSE, 7U },
    };
    for (u32 index = 0; index < 5U; index += 1U) {
        if ((added_attrs & ATTR_CODES[index].flag) != 0U) {
            TRY(append_sgr_code(out, is_first, ATTR_CODES[index].code));
        }
    }
    return STATUS_OK;
}

/**
 * emit a minimal SGR escape sequence transitioning current style to target style.
 *
 * @param out non-null destination byte buffer
 * @param current non-null active terminal style updated after emission
 * @param target desired cell style
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus emit_sgr_diff(
    ByteBuffer* out,
    CellStyle* current,
    CellStyle target
) {
    bool same_fg = color_eq(current->foreground, target.foreground);
    bool same_bg = color_eq(current->background, target.background);
    if (same_fg && same_bg) {
        if (current->attrs == target.attrs) {
            return STATUS_OK;
        }
    }
    TRY(byte_buffer_append(out, SLICE_LIT("\x1b[")));
    bool is_first = true;
    u8 removed = narrow_u8(
        static_cast(u32, current->attrs) & static_cast(u32, static_cast(u8, ~target.attrs))
    );
    if (removed != 0U) {
        TRY(append_sgr_code(out, &is_first, 0U));
        *current = (CellStyle){
            .foreground = color_default(),
            .background = color_default(),
            .attrs = 0U,
        };
    }
    u8 added = narrow_u8(
        static_cast(u32, target.attrs) & static_cast(u32, static_cast(u8, ~current->attrs))
    );
    TRY(append_sgr_attrs(out, &is_first, added));
    if (!color_eq(current->foreground, target.foreground)) {
        if (color_is_default(target.foreground)) {
            TRY(append_sgr_code(out, &is_first, 39U));
        } else {
            TRY(append_sgr_rgb(out, &is_first, 38U, target.foreground));
        }
    }
    if (!color_eq(current->background, target.background)) {
        if (color_is_default(target.background)) {
            TRY(append_sgr_code(out, &is_first, 49U));
        } else {
            TRY(append_sgr_rgb(out, &is_first, 48U, target.background));
        }
    }
    TRY(byte_buffer_append(out, SLICE_LIT("m")));
    *current = target;
    return STATUS_OK;
}

/**
 * emit a one-based ANSI cursor positioning sequence for zero-based coordinates.
 *
 * @param out non-null destination byte buffer
 * @param row zero-based target row
 * @param column zero-based target column
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus emit_cursor_move(ByteBuffer* out, u16 row, u16 column) {
    TRY(byte_buffer_append(out, SLICE_LIT("\x1b[")));
    TRY(append_u32(out, static_cast(u32, row) + 1U));
    TRY(byte_buffer_append(out, SLICE_LIT(";")));
    TRY(append_u32(out, static_cast(u32, column) + 1U));
    return byte_buffer_append(out, SLICE_LIT("H"));
}

/**
 * clear any orphaned continuation or leading half when overwriting a wide glyph cell.
 *
 * @param grid non-null grid handle
 * @param row target row index within bounds
 * @param column target column index within bounds
 */
static void clear_orphaned_wide_half(CellGrid* grid, u16 row, u16 column) {
    Cell* target = mutable_cell_at(grid, row, column);
    if (target->width == 0U && column > 0U) {
        Cell* left = mutable_cell_at(grid, row, narrow_u16(static_cast(u32, column) - 1U));
        if (left->width == 2U) {
            *left = make_blank_cell();
        }
    } else if (target->width == 2U && static_cast(u32, column) + 1U < grid->cols) {
        Cell* right = mutable_cell_at(grid, row, narrow_u16(static_cast(u32, column) + 1U));
        if (right->width == 0U) {
            *right = make_blank_cell();
        }
    }
}

/**
 * store a grapheme cluster inline or append it to the grid overflow pool.
 *
 * @param grid non-null grid handle
 * @param cluster grapheme bytes to store
 * @param out_cell non-null destination cell whose cluster fields are populated
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on pool limit,
 * or STATUS_ERR_OOM on pool growth failure
 */
[[nodiscard]] static ExecStatus store_cell_cluster(
    CellGrid* grid,
    ByteSlice cluster,
    Cell* out_cell
) {
    if (cluster.len == 0) {
        out_cell->len_tag = 1U;
        out_cell->cluster.inline_bytes[0] = ' ';
        return STATUS_OK;
    }
    if (cluster.len <= static_cast(u64, CELL_INLINE_CAP)) {
        out_cell->len_tag = narrow_u8(cluster.len);
        core_memcpy(out_cell->cluster.inline_bytes, cluster.ptr, cluster.len);
        return STATUS_OK;
    }
    u64 pool_offset = byte_buffer_length(grid->overflow_pool);
    if (pool_offset > UINT32_MAX || cluster.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(byte_buffer_append(grid->overflow_pool, cluster));
    out_cell->len_tag = CELL_LEN_OVERFLOW;
    out_cell->cluster.overflow.off = narrow_u32(pool_offset);
    out_cell->cluster.overflow.len = narrow_u32(cluster.len);
    return STATUS_OK;
}

/**
 * emit ANSI updates for a single dirty cell and update cursor tracking state.
 *
 * @param composer non-null composer being flushed
 * @param dirty dirty back-grid cell and its coordinates
 * @param state non-null active flush cursor and style state
 * @param out_ansi non-null output buffer
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus emit_dirty_cell(
    const ScreenComposer* composer,
    DirtyCell dirty,
    FlushState* state,
    ByteBuffer* out_ansi
) {
    if (!state->hardware_valid) {
        TRY(emit_cursor_move(out_ansi, dirty.row, dirty.column));
        state->hardware_row = dirty.row;
        state->hardware_col = dirty.column;
        state->hardware_valid = true;
    } else if (state->hardware_row != dirty.row || state->hardware_col != dirty.column) {
        TRY(emit_cursor_move(out_ansi, dirty.row, dirty.column));
        state->hardware_row = dirty.row;
        state->hardware_col = dirty.column;
    }
    CellStyle target_style = {
        .foreground = dirty.cell->fg,
        .background = dirty.cell->bg,
        .attrs = dirty.cell->attrs,
    };
    TRY(emit_sgr_diff(out_ansi, &state->current, target_style));
    ByteSlice bytes = cell_grid_cell_bytes(composer->back, dirty.cell);
    if (bytes.len == 0) {
        TRY(byte_buffer_append(out_ansi, SLICE_LIT(" ")));
    } else {
        TRY(byte_buffer_append(out_ansi, bytes));
    }
    state->hardware_col = narrow_u16(static_cast(u32, state->hardware_col) + dirty.cell->width);
    return STATUS_OK;
}

/**
 * emit trailing style reset, cursor shape, cursor position, and sync-end sequence.
 *
 * @param composer non-null composer being flushed
 * @param cursor desired final cursor state
 * @param current active style after cell emission
 * @param out_ansi non-null output buffer
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus emit_flush_epilogue(
    const ScreenComposer* composer,
    CursorSpec cursor,
    CellStyle current,
    ByteBuffer* out_ansi
) {
    const bool default_colors =
        color_is_default(current.foreground) && color_is_default(current.background);
    if (current.attrs != 0U || !default_colors) {
        TRY(byte_buffer_append(out_ansi, SLICE_LIT("\x1b[0m")));
    }
    ByteSlice show_cursor = SLICE_LIT("\x1b[?25l\x1b[");
    if (cursor.visible) {
        show_cursor = SLICE_LIT("\x1b[?25h\x1b[");
    }
    TRY(byte_buffer_append(out_ansi, show_cursor));
    TRY(append_u32(out_ansi, static_cast(u32, cursor.shape)));
    TRY(byte_buffer_append(out_ansi, SLICE_LIT(" q")));
    if (composer->rows > 0U && composer->cols > 0U) {
        u16 clamped_row = narrow_u16(static_cast(u32, composer->rows) - 1U);
        if (cursor.row < composer->rows) {
            clamped_row = cursor.row;
        }
        u16 clamped_col = narrow_u16(static_cast(u32, composer->cols) - 1U);
        if (cursor.column < composer->cols) {
            clamped_col = cursor.column;
        }
        TRY(emit_cursor_move(out_ansi, clamped_row, clamped_col));
    }
    return byte_buffer_append(out_ansi, SLICE_LIT("\x1b[?2026l"));
}

/**
 * allocate a cell grid cleared to blank default cells.
 *
 * @param allocator valid allocator owning the grid handle and cell storage
 * @param rows number of grid rows
 * @param cols number of grid columns
 * @param out_grid non-null output receiving the created grid handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on cell count overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus cell_grid_create(
    Allocator allocator,
    u16 rows,
    u16 cols,
    CellGrid** out_grid
) {
    if (out_grid == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_grid = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }

    CellGrid* grid = nullptr;
    TRY(allocator_new(allocator, CellGrid, &grid));
    grid->allocator = allocator;

    ExecStatus status = byte_buffer_create(allocator, 0, &grid->overflow_pool);
    TRY_CLEANUP(status);
    TRY_CLEANUP(cell_grid_resize(grid, rows, cols));

    *out_grid = grid;
    return STATUS_OK;

cleanup:
    cell_grid_destroy(grid);
    return status;
}

/**
 * release a cell grid and all backing buffers.
 *
 * @param grid grid handle to destroy, or null for a no-op
 */
void cell_grid_destroy(CellGrid* grid) {
    if (grid == nullptr) {
        return;
    }
    Allocator allocator = grid->allocator;
    byte_buffer_destroy(grid->overflow_pool);
    if (grid->cells != nullptr) {
        allocator_free(
            allocator, grid->cells, grid->cell_capacity * static_cast(u64, sizeof(Cell))
        );
    }
    allocator_delete(allocator, CellGrid, grid);
}

/**
 * return the height of a cell grid in rows.
 *
 * @param grid non-null grid handle
 * @return number of rows
 */
[[nodiscard]] u16 cell_grid_rows(const CellGrid* grid) {
    assert(grid != nullptr);
    return grid->rows;
}

/**
 * return the width of a cell grid in columns.
 *
 * @param grid non-null grid handle
 * @return number of columns
 */
[[nodiscard]] u16 cell_grid_cols(const CellGrid* grid) {
    assert(grid != nullptr);
    return grid->cols;
}

/**
 * grow the cell storage of a grid to hold a given size without changing its dimensions.
 *
 * @param grid non-null grid handle
 * @param rows row count to make room for
 * @param cols column count to make room for
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on cell count overflow, or
 * STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus reserve_cells(CellGrid* grid, u16 rows, u16 cols) {
    u64 needed = 0;
    TRY(compute_cell_count(rows, cols, &needed));
    if (needed <= grid->cell_capacity) {
        return STATUS_OK;
    }
    void* resized = nullptr;
    const ReallocSpec spec = {
        .memory = grid->cells,
        .old_size = grid->cell_capacity * static_cast(u64, sizeof(Cell)),
        .new_size = needed * static_cast(u64, sizeof(Cell)),
        .alignment = static_cast(u64, alignof(Cell)),
    };
    TRY(allocator_realloc(grid->allocator, spec, &resized));
    grid->cells = static_cast(Cell*, resized);
    grid->cell_capacity = needed;
    return STATUS_OK;
}

/**
 * resize a cell grid and clear all cells to blank defaults.
 *
 * @param grid non-null grid handle
 * @param rows new row count
 * @param cols new column count
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null grid,
 * STATUS_ERR_OVERFLOW on cell count overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus cell_grid_resize(CellGrid* grid, u16 rows, u16 cols) {
    if (grid == nullptr) {
        return STATUS_ERR_INVALID;
    }
    TRY(reserve_cells(grid, rows, cols));
    grid->rows = rows;
    grid->cols = cols;
    cell_grid_clear(grid);
    return STATUS_OK;
}

/**
 * reset a cell grid to blank default cells and clear its overflow cluster pool.
 *
 * @param grid non-null grid handle
 */
void cell_grid_clear(CellGrid* grid) {
    assert(grid != nullptr);
    byte_buffer_clear(grid->overflow_pool);
    u64 total = static_cast(u64, grid->rows) * static_cast(u64, grid->cols);
    Cell blank = make_blank_cell();
    for (u64 index = 0; index < total; index += 1ULL) {
        grid->cells[index] = blank;
    }
}

/**
 * write a grapheme cluster with normalized width and style into a cell grid.
 *
 * @param grid non-null grid handle
 * @param spec target position, grapheme bytes, display width, and visual style
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on overflow pool limit, or STATUS_ERR_OOM on pool growth failure
 */
[[nodiscard]] ExecStatus cell_grid_put(CellGrid* grid, CellPutSpec spec) {
    if (grid == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (spec.cluster.ptr == nullptr && spec.cluster.len != 0) {
        return STATUS_ERR_INVALID;
    }
    if (spec.row >= grid->rows || spec.column >= grid->cols) {
        return STATUS_OK;
    }
    clear_orphaned_wide_half(grid, spec.row, spec.column);

    Cell* target = mutable_cell_at(grid, spec.row, spec.column);
    u8 normalized_width = 1U;
    if (spec.width == 2U) {
        normalized_width = 2U;
    }
    if (normalized_width == 2U && static_cast(u32, spec.column) + 1U >= grid->cols) {
        *target = make_blank_cell();
        target->fg = spec.style.foreground;
        target->bg = spec.style.background;
        target->attrs = spec.style.attrs;
        return STATUS_OK;
    }

    Cell next = {
        .fg = spec.style.foreground,
        .bg = spec.style.background,
        .attrs = spec.style.attrs,
        .width = normalized_width,
    };
    TRY(store_cell_cluster(grid, spec.cluster, &next));

    if (normalized_width == 2U) {
        Cell* right =
            mutable_cell_at(grid, spec.row, narrow_u16(static_cast(u32, spec.column) + 1U));
        if (right->width == 2U && static_cast(u32, spec.column) + 2U < grid->cols) {
            Cell* right_trail =
                mutable_cell_at(grid, spec.row, narrow_u16(static_cast(u32, spec.column) + 2U));
            if (right_trail->width == 0U) {
                *right_trail = make_blank_cell();
            }
        }
        *right = (Cell){
            .fg = spec.style.foreground,
            .bg = spec.style.background,
            .attrs = spec.style.attrs,
            .width = 0U,
            .len_tag = 0U,
        };
    }

    *target = next;
    return STATUS_OK;
}

/**
 * return the UTF-8 cluster bytes stored for a cell belonging to grid.
 *
 * @param grid non-null grid owning cell
 * @param cell non-null cell pointer returned from grid
 * @return byte slice over inline or overflow storage
 */
[[nodiscard]] ByteSlice cell_grid_cell_bytes(const CellGrid* grid, const Cell* cell) {
    assert(grid != nullptr);
    assert(cell != nullptr);
    if (cell->len_tag == 0U) {
        return slice_empty();
    }
    if (cell->len_tag == CELL_LEN_OVERFLOW) {
        u64 offset = cell->cluster.overflow.off;
        u64 length = cell->cluster.overflow.len;
        assert(offset <= byte_buffer_length(grid->overflow_pool));
        assert(length <= byte_buffer_length(grid->overflow_pool) - offset);
        return slice_from_parts(byte_buffer_data(grid->overflow_pool) + offset, length);
    }
    assert(cell->len_tag <= CELL_INLINE_CAP);
    return slice_from_parts(cell->cluster.inline_bytes, static_cast(u64, cell->len_tag));
}

/**
 * return a read-only pointer to the cell at the specified row and column.
 *
 * @param grid non-null grid handle
 * @param row zero-based row index strictly less than cell_grid_rows(grid)
 * @param column zero-based column index strictly less than cell_grid_cols(grid)
 * @return immutable pointer to the cell
 */
[[nodiscard]] const Cell* cell_grid_at(const CellGrid* grid, u16 row, u16 column) {
    assert(grid != nullptr);
    assert(row < grid->rows && column < grid->cols);
    u64 index = static_cast(u64, row) * static_cast(u64, grid->cols) + static_cast(u64, column);
    return &grid->cells[index];
}

/**
 * allocate a double-buffered screen composer initialized for a full redraw.
 *
 * @param allocator valid allocator owning the composer and both internal grids
 * @param rows initial terminal row count
 * @param cols initial terminal column count
 * @param out_composer non-null output receiving the created composer handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on cell count overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus composer_create(
    Allocator allocator,
    u16 rows,
    u16 cols,
    ScreenComposer** out_composer
) {
    if (out_composer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_composer = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }

    ScreenComposer* composer = nullptr;
    TRY(allocator_new(allocator, ScreenComposer, &composer));
    composer->allocator = allocator;
    composer->rows = rows;
    composer->cols = cols;
    composer->force_full = true;

    ExecStatus status = cell_grid_create(allocator, rows, cols, &composer->front);
    TRY_CLEANUP(status);
    TRY_CLEANUP(cell_grid_create(allocator, rows, cols, &composer->back));

    *out_composer = composer;
    return STATUS_OK;

cleanup:
    composer_destroy(composer);
    return status;
}

/**
 * release a screen composer and both of its internal grids.
 *
 * @param composer composer handle to destroy, or null for a no-op
 */
void composer_destroy(ScreenComposer* composer) {
    if (composer == nullptr) {
        return;
    }
    Allocator allocator = composer->allocator;
    cell_grid_destroy(composer->back);
    cell_grid_destroy(composer->front);
    allocator_delete(allocator, ScreenComposer, composer);
}

/**
 * return the height of a screen composer in rows.
 *
 * @param composer non-null composer handle
 * @return number of rows
 */
[[nodiscard]] u16 composer_rows(const ScreenComposer* composer) {
    assert(composer != nullptr);
    return composer->rows;
}

/**
 * return the width of a screen composer in columns.
 *
 * @param composer non-null composer handle
 * @return number of columns
 */
[[nodiscard]] u16 composer_cols(const ScreenComposer* composer) {
    assert(composer != nullptr);
    return composer->cols;
}

/**
 * return the mutable back grid rendered into before flushing the frame.
 *
 * @param composer non-null composer handle
 * @return mutable back CellGrid pointer
 */
[[nodiscard]] CellGrid* composer_back(ScreenComposer* composer) {
    assert(composer != nullptr);
    return composer->back;
}

/**
 * resize both internal grids and force a full redraw on the next flush. on failure both grids keep
 * their old size.
 *
 * @param composer non-null composer handle
 * @param rows new row count
 * @param cols new column count
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null composer,
 * STATUS_ERR_OVERFLOW on cell count overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus composer_resize(ScreenComposer* composer, u16 rows, u16 cols) {
    if (composer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    TRY(reserve_cells(composer->front, rows, cols));
    TRY(reserve_cells(composer->back, rows, cols));
    TRY(cell_grid_resize(composer->front, rows, cols));
    TRY(cell_grid_resize(composer->back, rows, cols));
    composer->rows = rows;
    composer->cols = cols;
    composer->force_full = true;
    return STATUS_OK;
}

/**
 * clear the back grid to prepare for rendering a new frame.
 *
 * @param composer non-null composer handle
 */
void composer_begin_frame(ScreenComposer* composer) {
    assert(composer != nullptr);
    cell_grid_clear(composer->back);
}

/**
 * diff the back grid against the front grid, encode minimal ANSI updates, and swap buffers.
 *
 * @param composer non-null composer handle
 * @param cursor final cursor position, shape, and visibility
 * @param out_ansi non-null byte buffer receiving encoded terminal sequences
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null arguments,
 * or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus composer_flush(
    ScreenComposer* composer,
    CursorSpec cursor,
    ByteBuffer* out_ansi
) {
    if (composer == nullptr || out_ansi == nullptr) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out_ansi);
    TRY(byte_buffer_append(out_ansi, SLICE_LIT("\x1b[?2026h")));
    if (composer->force_full) {
        TRY(byte_buffer_append(out_ansi, SLICE_LIT("\x1b[0m")));
    }

    FlushState state = {
        .current = {
            .foreground = color_default(),
            .background = color_default(),
            .attrs = 0U,
        },
        .hardware_valid = false,
        .hardware_row = 0U,
        .hardware_col = 0U,
    };
    for (u16 row = 0; row < composer->rows; row += 1U) {
        for (u16 col = 0; col < composer->cols; col += 1U) {
            const Cell* back_cell = cell_grid_at(composer->back, row, col);
            if (back_cell->width == 0U) {
                continue;
            }
            const Cell* front_cell = cell_grid_at(composer->front, row, col);
            if (!composer->force_full) {
                if (cells_equal(composer->back, back_cell, composer->front, front_cell)) {
                    continue;
                }
            }
            TRY(emit_dirty_cell(
                composer, (DirtyCell){ .cell = back_cell, .row = row, .column = col }, &state,
                out_ansi
            ));
        }
    }
    TRY(emit_flush_epilogue(composer, cursor, state.current, out_ansi));

    CellGrid* previous_front = composer->front;
    composer->front = composer->back;
    composer->back = previous_front;
    composer->force_full = false;
    return STATUS_OK;
}
