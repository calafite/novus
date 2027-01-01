/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2027-01-01
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u8 CELL_ATTR_BOLD = 1U << 0;
constexpr u8 CELL_ATTR_ITALIC = 1U << 1;
constexpr u8 CELL_ATTR_UNDERLINE = 1U << 2;
constexpr u8 CELL_ATTR_REVERSE = 1U << 3;
constexpr u8 CELL_ATTR_DIM = 1U << 4;

constexpr u8 CELL_INLINE_CAP = 12U;
constexpr u8 CELL_LEN_OVERFLOW = 0xFFU;

typedef struct {
    u32 raw;
} CellColor;

/**
 * return the terminal default foreground or background color value.
 *
 * @return default cell color with raw value zero
 */
[[nodiscard]] static inline CellColor color_default(void) {
    return (CellColor){ .raw = 0U };
}

/**
 * construct a 24-bit RGB cell color.
 *
 * @param red red channel intensity in 0..255
 * @param green green channel intensity in 0..255
 * @param blue blue channel intensity in 0..255
 * @return packed RGB cell color distinct from the default color
 */
[[nodiscard]] static inline CellColor color_rgb(u8 red, u8 green, u8 blue) {
    return (CellColor){
        .raw = (1U << 24) | (static_cast(u32, red) << 16) | (static_cast(u32, green) << 8)
               | static_cast(u32, blue),
    };
}

/**
 * test whether a cell color represents the terminal default.
 *
 * @param color cell color to inspect
 * @return true when color has raw value zero
 */
[[nodiscard]] static inline bool color_is_default(CellColor color) {
    return color.raw == 0U;
}

/**
 * compare two cell colors for equality.
 *
 * @param left first cell color
 * @param right second cell color
 * @return true when both colors share the same raw value
 */
[[nodiscard]] static inline bool color_eq(CellColor left, CellColor right) {
    return left.raw == right.raw;
}

typedef struct {
    CellColor foreground;
    CellColor background;
    u8 attrs;
} CellStyle;

typedef struct {
    u16 row;
    u16 column;
    ByteSlice cluster;
    u8 width;
    CellStyle style;
} CellPutSpec;

typedef struct {
    CellColor fg;
    CellColor bg;
    u8 attrs;
    u8 width;
    u8 len_tag;
    u8 pad0;
    union {
        u8 inline_bytes[CELL_INLINE_CAP];
        struct {
            u32 off;
            u32 len;
        } overflow;
    } cluster;
} Cell;

static_assert(sizeof(Cell) == 24);

typedef enum : u8 {
    CURSOR_BLOCK_BLINK = 1,
    CURSOR_BLOCK_STEADY = 2,
    CURSOR_BAR_BLINK = 5,
    CURSOR_BAR_STEADY = 6,
} CursorShape;

typedef struct {
    u16 row;
    u16 column;
    CursorShape shape;
    bool visible;
} CursorSpec;

typedef struct CellGrid CellGrid;
typedef struct ScreenComposer ScreenComposer;

/**
 * allocate a cell grid cleared to blank default cells.
 *
 * leaves out_grid set to null on error.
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
);

/**
 * release a cell grid and all backing buffers.
 *
 * safely ignores a null grid pointer.
 *
 * @param grid grid handle to destroy, or null for a no-op
 */
void cell_grid_destroy(CellGrid* grid);

/**
 * return the height of a cell grid in rows.
 *
 * @param grid non-null grid handle
 * @return number of rows
 */
[[nodiscard]] u16 cell_grid_rows(const CellGrid* grid);

/**
 * return the width of a cell grid in columns.
 *
 * @param grid non-null grid handle
 * @return number of columns
 */
[[nodiscard]] u16 cell_grid_cols(const CellGrid* grid);

/**
 * resize a cell grid and clear all cells to blank defaults.
 *
 * @param grid non-null grid handle
 * @param rows new row count
 * @param cols new column count
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null grid,
 * STATUS_ERR_OVERFLOW on cell count overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus cell_grid_resize(CellGrid* grid, u16 rows, u16 cols);

/**
 * reset a cell grid to blank default cells and clear its overflow cluster pool.
 *
 * @param grid non-null grid handle
 */
void cell_grid_clear(CellGrid* grid);

/**
 * write a grapheme cluster with normalized width and style into a cell grid.
 *
 * clears orphaned halves when overwriting wide glyphs and ignores out-of-bounds positions.
 *
 * @param grid non-null grid handle
 * @param spec target position, grapheme bytes, display width, and visual style
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on overflow pool limit, or STATUS_ERR_OOM on pool growth failure
 */
[[nodiscard]] ExecStatus cell_grid_put(CellGrid* grid, CellPutSpec spec);

/**
 * return the UTF-8 cluster bytes stored for a cell belonging to grid.
 *
 * @param grid non-null grid owning cell
 * @param cell non-null cell pointer returned from grid
 * @return byte slice over inline or overflow storage
 */
[[nodiscard]] ByteSlice cell_grid_cell_bytes(const CellGrid* grid, const Cell* cell);

/**
 * return a read-only pointer to the cell at the specified row and column.
 *
 * @param grid non-null grid handle
 * @param row zero-based row index strictly less than cell_grid_rows(grid)
 * @param column zero-based column index strictly less than cell_grid_cols(grid)
 * @return immutable pointer to the cell
 */
[[nodiscard]] const Cell* cell_grid_at(const CellGrid* grid, u16 row, u16 column);

/**
 * allocate a double-buffered screen composer initialized for a full redraw.
 *
 * leaves out_composer set to null on error.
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
);

/**
 * release a screen composer and both of its internal grids.
 *
 * safely ignores a null composer pointer.
 *
 * @param composer composer handle to destroy, or null for a no-op
 */
void composer_destroy(ScreenComposer* composer);

/**
 * return the height of a screen composer in rows.
 *
 * @param composer non-null composer handle
 * @return number of rows
 */
[[nodiscard]] u16 composer_rows(const ScreenComposer* composer);

/**
 * return the width of a screen composer in columns.
 *
 * @param composer non-null composer handle
 * @return number of columns
 */
[[nodiscard]] u16 composer_cols(const ScreenComposer* composer);

/**
 * return the mutable back grid rendered into before flushing the frame.
 *
 * @param composer non-null composer handle
 * @return mutable back CellGrid pointer
 */
[[nodiscard]] CellGrid* composer_back(ScreenComposer* composer);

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
[[nodiscard]] ExecStatus composer_resize(ScreenComposer* composer, u16 rows, u16 cols);

/**
 * clear the back grid to prepare for rendering a new frame.
 *
 * @param composer non-null composer handle
 */
void composer_begin_frame(ScreenComposer* composer);

/**
 * diff the back grid against the front grid, encode minimal ANSI updates, and swap buffers.
 *
 * clears out_ansi before encoding synchronized output sequences.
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
);
