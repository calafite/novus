#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint8_t CELL_ATTR_BOLD = 1U << 0;
constexpr uint8_t CELL_ATTR_ITALIC = 1U << 1;
constexpr uint8_t CELL_ATTR_UNDERLINE = 1U << 2;
constexpr uint8_t CELL_ATTR_REVERSE = 1U << 3;
constexpr uint8_t CELL_ATTR_DIM = 1U << 4;

constexpr uint8_t CELL_INLINE_CAP = 12;
constexpr uint8_t CELL_LEN_OVERFLOW = 0xFFU;

typedef struct {
    uint32_t raw;
} CellColor;

static inline CellColor color_default(void) {
    return (CellColor){ .raw = 0U };
}

static inline CellColor color_rgb(uint8_t r, uint8_t g, uint8_t b) {
    return (CellColor){
        .raw = (1U << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b,
    };
}

static inline bool color_is_default(CellColor c) {
    return c.raw == 0U;
}

static inline bool color_eq(CellColor a, CellColor b) {
    return a.raw == b.raw;
}

typedef struct {
    CellColor fg;
    CellColor bg;
    uint8_t attrs;
    uint8_t width;
    uint8_t len_tag;
    uint8_t pad0;
    union {
        uint8_t inline_bytes[CELL_INLINE_CAP];
        struct {
            uint32_t off;
            uint32_t len;
        } overflow;
    } cluster;
} Cell;

static_assert(sizeof(Cell) == 24);

typedef enum : uint8_t {
    CURSOR_BLOCK_BLINK = 1,
    CURSOR_BLOCK_STEADY = 2,
    CURSOR_BAR_BLINK = 5,
    CURSOR_BAR_STEADY = 6,
} CursorShape;

typedef struct {
    HeapBuf cells;
    HeapBuf overflow_pool;
    uint16_t rows;
    uint16_t cols;
} CellGrid;

typedef struct {
    CellGrid front;
    CellGrid back;
    uint16_t rows;
    uint16_t cols;
    bool force_full;
} ScreenComposer;

[[nodiscard]] ExecStatus cell_grid_init(CellGrid* grid, uint16_t rows, uint16_t cols);
void cell_grid_destroy(CellGrid* grid);
[[nodiscard]] ExecStatus cell_grid_resize(CellGrid* grid, uint16_t rows, uint16_t cols);
void cell_grid_clear(CellGrid* grid);
[[nodiscard]] ExecStatus cell_grid_put(
    CellGrid* grid,
    uint16_t row,
    uint16_t col,
    ByteSlice cluster,
    uint8_t width,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
);
ByteSlice cell_grid_cell_bytes(const CellGrid* grid, const Cell* cell);
const Cell* cell_grid_at(const CellGrid* grid, uint16_t row, uint16_t col);

[[nodiscard]] ExecStatus composer_init(ScreenComposer* comp, uint16_t rows, uint16_t cols);
void composer_destroy(ScreenComposer* comp);
[[nodiscard]] ExecStatus composer_resize(ScreenComposer* comp, uint16_t rows, uint16_t cols);
void composer_begin_frame(ScreenComposer* comp);
[[nodiscard]] ExecStatus composer_flush(
    ScreenComposer* comp,
    uint16_t cursor_row,
    uint16_t cursor_col,
    CursorShape shape,
    bool cursor_visible,
    HeapBuf* out_ansi
);
