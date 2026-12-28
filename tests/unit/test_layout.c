/*
 * author: Walter Linhares
 * created: 2026-09-23
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "core/allocator.h"
#include "term/grid.h"
#include "term/layout.h"
#include "layout_test_support.h"
#include "test_harness.h"

#include <stdint.h>
#include <string.h>

#define FAMILY \
    "\xF0\x9F\x91\xA8" \
    "\xE2\x80\x8D" \
    "\xF0\x9F\x91\xA9" \
    "\xE2\x80\x8D" \
    "\xF0\x9F\x91\xA7"

constexpr uint64_t FAMILY_LEN = 18;

typedef struct {
    Buffer* buf;
    LayoutCache* cache;
    LayoutConfig cfg;
} Fixture;

static void fixture_init(Fixture* fx, ByteSlice text) {
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &fx->buf) == STATUS_OK);
    if (text.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = text }, nullptr) == STATUS_OK
        );
    }
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fx->cache) == STATUS_OK);
    fx->cfg = layout_config_default();
    fx->cfg.show_line_numbers = false;
    fx->cfg.wordwrap = false;
}

static void fixture_init_cstr(Fixture* fx, const char* text) {
    fixture_init(fx, slice_from_cstr(text));
}

static void fixture_destroy(Fixture* fx) {
    layout_cache_destroy(fx->cache);
    buffer_destroy(fx->buf);
}

static LayoutEnv env_for(Fixture* fx, uint16_t cols) {
    ViewRect rect = { .x = 0, .y = 0, .w = cols, .h = 10 };
    return layout_env_make(fx->cache, fx->buf, &fx->cfg, rect);
}

static bool cell_is(const CellGrid* grid, uint16_t row, uint16_t col, ByteSlice expect) {
    const Cell* cell = cell_grid_at(grid, row, col);
    return slice_eq(cell_grid_cell_bytes(grid, cell), expect);
}

static bool cell_is_str(const CellGrid* grid, uint16_t row, uint16_t col, const char* expect) {
    return cell_is(grid, row, col, slice_from_cstr(expect));
}

static void test_tab_expansion(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab\tc\t\td");
    LayoutEnv env = env_for(&fx, 40);
    VisualPos p = layout_byte_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 0 && p.col == 2);
    p = layout_byte_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 0 && p.col == 4);
    p = layout_byte_to_visual(&env, 0, 4);
    TEST_ASSERT(p.row == 0 && p.col == 5);
    p = layout_byte_to_visual(&env, 0, 5);
    TEST_ASSERT(p.row == 0 && p.col == 8);
    p = layout_byte_to_visual(&env, 0, 6);
    TEST_ASSERT(p.row == 0 && p.col == 12);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 3) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 4) == 3);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 6) == 4);

    fx.cfg.tabstop = 8;
    env = env_for(&fx, 40);
    p = layout_byte_to_visual(&env, 0, 3);
    TEST_ASSERT(p.col == 8);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 2, 20, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 20, .h = 2 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    fx.cfg.tabstop = 4;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 0, 0, "a"));
    TEST_ASSERT(cell_is_str(grid, 0, 1, "b"));
    TEST_ASSERT(cell_is_str(grid, 0, 2, " "));
    TEST_ASSERT(cell_is_str(grid, 0, 3, " "));
    TEST_ASSERT(cell_is_str(grid, 0, 4, "c"));
    TEST_ASSERT(cell_is_str(grid, 0, 12, "d"));
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 4);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void test_wide_and_zwj(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
    LayoutEnv env = env_for(&fx, 5);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    VisualPos p = layout_byte_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 0 && p.col == 2 && p.width == 2);
    p = layout_byte_to_visual(&env, 0, 6);
    TEST_ASSERT(p.row == 1 && p.col == 0 && p.width == 2);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "abcd\xE6\x97\xA5");
    env = env_for(&fx, 5);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    p = layout_byte_to_visual(&env, 0, 4);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "ab" FAMILY "c");
    env = env_for(&fx, 3);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    p = layout_byte_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 1 && p.col == 0 && p.width == 2);
    p = layout_byte_to_visual(&env, 0, 2 + FAMILY_LEN);
    TEST_ASSERT(p.row == 1 && p.col == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 1) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 2) == 2 + FAMILY_LEN);

    env = env_for(&fx, 2);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 3);
    p = layout_byte_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    p = layout_byte_to_visual(&env, 0, 2 + FAMILY_LEN);
    TEST_ASSERT(p.row == 2 && p.col == 0);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 3, 2, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 2, .h = 3 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is(grid, 1, 0, slice_from_parts((const uint8_t*)FAMILY, FAMILY_LEN)));
    TEST_ASSERT(cell_grid_at(grid, 1, 0)->width == 2);
    TEST_ASSERT(cell_is_str(grid, 2, 0, "c"));
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void test_invalid_bytes(void) {
    Fixture fx = { 0 };
    uint8_t raw[] = { 'a', 0xFF, 'b', 0xC3 };
    fixture_init(&fx, slice_from_parts(raw, 4));
    LayoutEnv env = env_for(&fx, 20);
    VisualPos p = layout_byte_to_visual(&env, 0, 1);
    TEST_ASSERT(p.col == 1);
    p = layout_byte_to_visual(&env, 0, 2);
    TEST_ASSERT(p.col == 5);
    p = layout_byte_to_visual(&env, 0, 3);
    TEST_ASSERT(p.col == 6);
    p = layout_byte_to_visual(&env, 0, 4);
    TEST_ASSERT(p.col == 10);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 1, 20, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 20, .h = 1 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    const char* expect = "a<FF>b<C3>";
    for (uint16_t i = 0; i < 10U; i += 1U) {
        char one[2] = { expect[i], 0 };
        TEST_ASSERT(cell_is_str(grid, 0, i, one));
    }
    cell_grid_destroy(grid);

    env = env_for(&fx, 6);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    p = layout_byte_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 0 && p.col == 5);
    p = layout_byte_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    fixture_destroy(&fx);
}

static void check_cells(const CellGrid* grid, uint16_t row, const char* expect) {
    for (uint16_t i = 0; expect[i] != 0; i += 1U) {
        char one[2] = { expect[i], 0 };
        TEST_ASSERT(cell_is_str(grid, row, i, one));
    }
}

static void check_raw_dim(const CellGrid* grid, uint16_t row, uint16_t first) {
    for (uint16_t i = 0; i < 4U; i += 1U) {
        TEST_ASSERT(cell_grid_at(grid, row, first + i)->attrs == CELL_ATTR_DIM);
    }
}

static void check_raw_case(uint16_t cols, uint64_t rows, const VisualPos* expect, bool wordwrap) {
    uint8_t raw[] = { 'a', 'b', 0xFF, 'c', 'd' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 5));
    fx.cfg.wordwrap = wordwrap;
    LayoutEnv env = env_for(&fx, cols);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == rows);
    for (uint64_t b = 0; b <= 5U; b += 1U) {
        VisualPos p = layout_byte_to_visual(&env, 0, b);
        TEST_ASSERT(p.row == expect[b].row && p.col == expect[b].col);
        TEST_ASSERT(layout_visual_to_byte(&env, 0, p.row, p.col) == b);
    }
    fixture_destroy(&fx);
}

static void test_raw_token_wrap_atomic(void) {
    const VisualPos w7[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 0, 2, 4 }, { 0, 6, 1 }, { 1, 0, 1 }, { 1, 1, 0 },
    };
    const VisualPos w5[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 1, 0, 4 }, { 1, 4, 1 }, { 2, 0, 1 }, { 2, 1, 0 },
    };
    const VisualPos w4[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 1, 0, 4 }, { 2, 0, 1 }, { 2, 1, 1 }, { 2, 2, 0 },
    };
    const VisualPos w3[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 0, 2, 1 }, { 1, 0, 1 }, { 1, 1, 1 }, { 1, 2, 0 },
    };
    for (uint32_t ww = 0; ww < 2U; ww += 1U) {
        check_raw_case(7, 2, w7, ww == 1U);
        check_raw_case(5, 3, w5, ww == 1U);
        check_raw_case(4, 3, w4, ww == 1U);
        check_raw_case(3, 2, w3, ww == 1U);
    }

    uint8_t raw[] = { 'a', 'b', 0xFF, 'c', 'd' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 5));
    LayoutEnv env = env_for(&fx, 5);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 0) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 1) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 3) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 4) == 3);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 4) == 1);
    fixture_destroy(&fx);
}

static void test_raw_token_render(void) {
    uint8_t raw[] = { 'a', 'b', 0xFF, 'c', 'd' };
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 4, 7, &grid) == STATUS_OK);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 5));

    ViewRect rect = { .x = 0, .y = 0, .w = 7, .h = 4 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 2 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "ab<FF>c");
    check_raw_dim(grid, 0, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 0)->attrs == 0);
    TEST_ASSERT(cell_grid_at(grid, 0, 6)->attrs == 0);
    check_cells(grid, 1, "d");
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 2);

    rect = (ViewRect){ .x = 0, .y = 0, .w = 5, .h = 4 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 2 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "ab   ");
    check_cells(grid, 1, "<FF>c");
    check_raw_dim(grid, 1, 0);
    check_cells(grid, 2, "d");
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);

    rect = (ViewRect){ .x = 0, .y = 0, .w = 4, .h = 4 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "ab  ");
    check_cells(grid, 1, "<FF>");
    check_cells(grid, 2, "cd  ");
    TEST_ASSERT(rc.visible && rc.row == 2 && rc.col == 0);

    rect = (ViewRect){ .x = 0, .y = 0, .w = 3, .h = 4 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "ab ");
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->attrs == 0);
    check_cells(grid, 1, "cd ");
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);
    fixture_destroy(&fx);

    uint8_t twin[] = { 0xC3, 0xC3 };
    fixture_init(&fx, slice_from_parts(twin, 2));
    rect = (ViewRect){ .x = 0, .y = 0, .w = 7, .h = 4 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "<C3>   ");
    check_cells(grid, 1, "<C3>");
    fixture_destroy(&fx);
    cell_grid_destroy(grid);
}

static void test_raw_token_nowrap_clip(void) {
    uint8_t raw[] = { 'a', 0xFF, 'b' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 3));
    fx.cfg.wrap = false;
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 1, 4, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 4, .h = 1 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { .horiz_col = 3 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "F>b ");
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void check_ctl_case(
    ByteSlice text,
    uint16_t cols,
    uint64_t rows,
    const uint64_t* bounds,
    const VisualPos* expect,
    uint32_t n,
    bool wordwrap
) {
    Fixture fx = { 0 };
    fixture_init(&fx, text);
    fx.cfg.wordwrap = wordwrap;
    LayoutEnv env = env_for(&fx, cols);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == rows);
    for (uint32_t i = 0; i < n; i += 1U) {
        VisualPos p = layout_byte_to_visual(&env, 0, bounds[i]);
        TEST_ASSERT(p.row == expect[i].row && p.col == expect[i].col);
        TEST_ASSERT(p.width == expect[i].width);
        TEST_ASSERT(layout_visual_to_byte(&env, 0, p.row, p.col) == bounds[i]);
    }
    fixture_destroy(&fx);
}

static void test_control_token_wrap_atomic(void) {
    const uint8_t caret[] = { 'a', 'b', 0x01, 'c', 'd' };
    const uint64_t cb[] = { 0, 1, 2, 3, 4, 5 };
    const VisualPos c7[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 0, 2, 2 }, { 0, 4, 1 }, { 0, 5, 1 }, { 0, 6, 0 },
    };
    const VisualPos c3[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 1, 0, 2 }, { 1, 2, 1 }, { 2, 0, 1 }, { 2, 1, 0 },
    };
    const VisualPos c2[] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 1, 0, 2 }, { 2, 0, 1 }, { 2, 1, 1 }, { 2, 2, 0 },
    };
    const VisualPos c1[] = {
        { 0, 0, 1 }, { 1, 0, 1 }, { 2, 0, 1 }, { 3, 0, 1 }, { 4, 0, 1 }, { 4, 1, 0 },
    };
    const uint8_t c1text[] = { 'a', 0xC2, 0x85, 'b' };
    const uint64_t c1b[] = { 0, 1, 3, 4 };
    const VisualPos k6[] = { { 0, 0, 1 }, { 0, 1, 4 }, { 0, 5, 1 }, { 0, 6, 0 } };
    const VisualPos k5[] = { { 0, 0, 1 }, { 0, 1, 4 }, { 1, 0, 1 }, { 1, 1, 0 } };
    const VisualPos k4[] = { { 0, 0, 1 }, { 1, 0, 4 }, { 2, 0, 1 }, { 2, 1, 0 } };
    const VisualPos k3[] = { { 0, 0, 1 }, { 0, 1, 1 }, { 0, 2, 1 }, { 0, 3, 0 } };
    ByteSlice ctext = slice_from_parts(caret, 5);
    ByteSlice ktext = slice_from_parts(c1text, 4);
    for (uint32_t ww = 0; ww < 2U; ww += 1U) {
        bool wordwrap = ww == 1U;
        check_ctl_case(ctext, 7, 1, cb, c7, 6, wordwrap);
        check_ctl_case(ctext, 3, 3, cb, c3, 6, wordwrap);
        check_ctl_case(ctext, 2, 3, cb, c2, 6, wordwrap);
        check_ctl_case(ctext, 1, 5, cb, c1, 6, wordwrap);
        check_ctl_case(ktext, 6, 1, c1b, k6, 4, wordwrap);
        check_ctl_case(ktext, 5, 2, c1b, k5, 4, wordwrap);
        check_ctl_case(ktext, 4, 3, c1b, k4, 4, wordwrap);
        check_ctl_case(ktext, 3, 1, c1b, k3, 4, wordwrap);
    }

    Fixture fx = { 0 };
    fixture_init(&fx, ctext);
    LayoutEnv env = env_for(&fx, 7);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 2) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 3) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 4) == 3);
    fx.cfg.wrap = false;
    env = env_for(&fx, 7);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 2) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 3) == 2);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 4) == 3);
    VisualPos p = layout_byte_to_visual(&env, 0, 2);
    TEST_ASSERT(p.col == 2 && p.width == 2);
    fixture_destroy(&fx);
}

static void check_dim_span(const CellGrid* grid, uint16_t row, uint16_t first, uint16_t count) {
    for (uint16_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(cell_grid_at(grid, row, first + i)->attrs == CELL_ATTR_DIM);
    }
}

static void test_control_token_render(void) {
    const uint8_t text[] = { 'a', 0x01, 'b', 0x7F, 'c', '\r', 'd' };
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 8, 9, &grid) == STATUS_OK);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(text, 7));

    ViewRect rect = { .x = 0, .y = 0, .w = 9, .h = 8 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "a^Ab^?c^M");
    check_cells(grid, 1, "d");
    TEST_ASSERT(cell_grid_at(grid, 1, 0)->attrs == 0);
    TEST_ASSERT(cell_grid_at(grid, 0, 0)->attrs == 0);
    check_dim_span(grid, 0, 1, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 3)->attrs == 0);
    check_dim_span(grid, 0, 4, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 6)->attrs == 0);
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 4);

    rect = (ViewRect){ .x = 0, .y = 0, .w = 5, .h = 8 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "a^Ab ");
    check_cells(grid, 1, "^?c^M");
    check_cells(grid, 2, "d");
    TEST_ASSERT(cell_grid_at(grid, 0, 4)->attrs == 0);
    check_dim_span(grid, 1, 0, 2);
    check_dim_span(grid, 1, 3, 2);
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);

    rect = (ViewRect){ .x = 0, .y = 0, .w = 1, .h = 8 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 7);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 1 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "a");
    check_cells(grid, 1, " ");
    check_cells(grid, 2, "b");
    check_cells(grid, 3, " ");
    TEST_ASSERT(cell_grid_at(grid, 1, 0)->attrs == 0);
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);
    fixture_destroy(&fx);

    const uint8_t c1[] = { 'a', 0xC2, 0x9F, 'b' };
    fixture_init(&fx, slice_from_parts(c1, 4));
    rect = (ViewRect){ .x = 0, .y = 0, .w = 5, .h = 8 };
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 1 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "a[9F]");
    check_cells(grid, 1, "b");
    check_dim_span(grid, 0, 1, 4);
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 1);
    fixture_destroy(&fx);
    cell_grid_destroy(grid);
}

static void test_control_token_nowrap_clip(void) {
    const uint8_t caret[] = { 'a', 0x01, 'b' };
    const uint8_t c1[] = { 'a', 0xC2, 0x85, 'b' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(caret, 3));
    fx.cfg.wrap = false;
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 1, 4, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 4, .h = 1 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { .horiz_col = 2 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "Ab  ");
    TEST_ASSERT(cell_grid_at(grid, 0, 0)->attrs == CELL_ATTR_DIM);
    TEST_ASSERT(cell_grid_at(grid, 0, 1)->attrs == 0);
    rect.w = 2;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    anchor.horiz_col = 0;
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "a^");
    check_dim_span(grid, 0, 1, 1);
    fixture_destroy(&fx);

    fixture_init(&fx, slice_from_parts(c1, 4));
    fx.cfg.wrap = false;
    rect.w = 4;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    anchor.horiz_col = 3;
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "5]b ");
    check_dim_span(grid, 0, 0, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->attrs == 0);
    VisualPos p = layout_byte_to_visual(&env, 0, 1);
    TEST_ASSERT(p.col == 1 && p.width == 4);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 3) == 1);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 4) == 1);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 5) == 3);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void test_wrap_rows_and_wordwrap(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "xxxxxxxxxxxxxxxxxxxxxxxxx\nshort\n\n");
    LayoutEnv env = env_for(&fx, 10);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 3);
    TEST_ASSERT(layout_count_visual_rows(&env, 26) == 1);
    TEST_ASSERT(layout_count_visual_rows(&env, 32) == 1);
    VisualPos p = layout_byte_to_visual(&env, 0, 24);
    TEST_ASSERT(p.row == 2 && p.col == 4);
    p = layout_byte_to_visual(&env, 0, 10);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    p = layout_byte_to_visual(&env, 0, 25);
    TEST_ASSERT(p.row == 2 && p.col == 5);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "aaaa bbbbbb");
    env = env_for(&fx, 8);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    p = layout_byte_to_visual(&env, 0, 5);
    TEST_ASSERT(p.row == 0 && p.col == 5);
    p = layout_byte_to_visual(&env, 0, 8);
    TEST_ASSERT(p.row == 1 && p.col == 0);

    fx.cfg.wordwrap = true;
    env = env_for(&fx, 8);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 2);
    p = layout_byte_to_visual(&env, 0, 5);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    p = layout_byte_to_visual(&env, 0, 8);
    TEST_ASSERT(p.row == 1 && p.col == 3);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 1, 0) == 5);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 4) == 4);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "abcdefghijklmnop qrs");
    fx.cfg.wordwrap = true;
    env = env_for(&fx, 8);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 3);
    p = layout_byte_to_visual(&env, 0, 16);
    TEST_ASSERT(p.row == 2 && p.col == 0);
    fixture_destroy(&fx);
}

static void test_nowrap_horizontal(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "0123456789012345678901234567890123456789\nab\n");
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 10);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 1);
    VisualPos p = layout_byte_to_visual(&env, 0, 25);
    TEST_ASSERT(p.row == 0 && p.col == 25);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 17) == 17);

    ScrollAnchor anchor = { 0 };
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 25) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 16);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 20) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 16);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 3) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 3);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 12) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 3);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 13) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 4);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 3, 10, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 10, .h = 3 };
    anchor.horiz_col = 15;
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 20 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 0, 0, "5"));
    TEST_ASSERT(cell_is_str(grid, 0, 9, "4"));
    TEST_ASSERT(cell_is_str(grid, 1, 0, " "));
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 5);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 2 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(!rc.visible);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);

    fixture_init_cstr(
        &fx, "a\xE6\x97\xA5"
             "b\xE6\x97\xA5"
             "c"
    );
    fx.cfg.wrap = false;
    env = env_for(&fx, 4);
    TEST_ASSERT(cell_grid_create(allocator_heap(), 1, 4, &grid) == STATUS_OK);
    ViewRect narrow = { .x = 0, .y = 0, .w = 4, .h = 1 };
    anchor = (ScrollAnchor){ .horiz_col = 2 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = narrow, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 0, 0, " "));
    TEST_ASSERT(cell_is_str(grid, 0, 1, "b"));
    TEST_ASSERT(cell_is_str(grid, 0, 2, "\xE6\x97\xA5"));
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void check_roundtrip(const LayoutEnv* env, const uint64_t* bounds, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 1U) {
        VisualPos p = layout_byte_to_visual(env, 0, bounds[i]);
        uint64_t back = layout_visual_to_byte(env, 0, p.row, p.col);
        TEST_ASSERT(back == bounds[i]);
    }
}

static void test_roundtrip(void) {
    Fixture fx = { 0 };
    fixture_init(
        &fx, slice_from_cstr(
                 "a\t\xE6\x97\xA5"
                 "e\xCC\x81" FAMILY "x\xFF"
                 "z\tq\xE6\x97\xA5"
                 "end"
             )
    );
    const uint64_t bounds[] = { 0,
                                1,
                                2,
                                5,
                                8,
                                8 + FAMILY_LEN,
                                9 + FAMILY_LEN,
                                10 + FAMILY_LEN,
                                11 + FAMILY_LEN,
                                12 + FAMILY_LEN,
                                13 + FAMILY_LEN,
                                16 + FAMILY_LEN,
                                17 + FAMILY_LEN,
                                18 + FAMILY_LEN,
                                19 + FAMILY_LEN };
    uint32_t n = (uint32_t)(sizeof(bounds) / sizeof(bounds[0]));
    uint16_t widths[] = { 80, 12, 7, 5, 3, 2 };
    for (uint32_t w = 0; w < 6U; w += 1U) {
        for (uint32_t ww = 0; ww < 2U; ww += 1U) {
            fx.cfg.wordwrap = ww == 1U;
            LayoutEnv env = env_for(&fx, widths[w]);
            check_roundtrip(&env, bounds, n);
        }
    }
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 10);
    check_roundtrip(&env, bounds, n);
    fixture_destroy(&fx);
}

static uint64_t next_ascii(const Buffer* buf, uint64_t from) {
    uint64_t total = buffer_total_bytes(buf);
    for (uint64_t b = from; b < total; b += 1U) {
        uint8_t c = 0;
        TEST_ASSERT(buffer_read(buf, b, 1, &c) == STATUS_OK);
        if (c < 0x80U) {
            return b;
        }
    }
    return total;
}

static void compare_envs(const LayoutEnv* a, const LayoutEnv* b, uint64_t line_len) {
    TEST_ASSERT(layout_count_visual_rows(a, 0) == layout_count_visual_rows(b, 0));
    uint64_t rows = layout_count_visual_rows(b, 0);
    for (uint64_t k = 0; k < 8U; k += 1U) {
        uint64_t cand = next_ascii(a->buf, (line_len * k) / 8U);
        if (cand >= line_len) {
            continue;
        }
        VisualPos pa = layout_byte_to_visual(a, 0, cand);
        VisualPos pb = layout_byte_to_visual(b, 0, cand);
        TEST_ASSERT(pa.row == pb.row && pa.col == pb.col && pa.width == pb.width);
        TEST_ASSERT(layout_visual_to_byte(a, 0, pa.row, pa.col) == cand);
        uint64_t row = (rows * k) / 8U;
        TEST_ASSERT(layout_visual_to_byte(a, 0, row, 3) == layout_visual_to_byte(b, 0, row, 3));
    }
    VisualPos ea = layout_byte_to_visual(a, 0, line_len);
    VisualPos eb = layout_byte_to_visual(b, 0, line_len);
    TEST_ASSERT(ea.row == eb.row && ea.col == eb.col);
    TEST_ASSERT(ea.row + 1U == rows);
}

static void run_long_line_case(uint32_t wmode, uint32_t which) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    const char* unit = "word \xE6\x97\xA5\t";
    ByteSlice unit_s = slice_from_cstr(unit);
    for (uint32_t i = 0; i < 7500U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, unit_s) == STATUS_OK);
    }
    uint64_t line_len = byte_buffer_length(text);
    TEST_ASSERT(line_len > 65536U);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\nsecond\n")) == STATUS_OK);

    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
    fx.cfg.wrap = wmode != 2U;
    fx.cfg.wordwrap = wmode == 1U;
    LayoutEnv env = env_for(&fx, u16_from_u32(wmode == 1U ? 73U : 40U));
    compare_envs(&env, &env, line_len);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= 3U);
    uint64_t before_len = layout_test_checkpoint_count(fx.cache);

    uint64_t pos = which == 0 ? 9U * 3U : (which == 1 ? 9U * 3500U + 5U : 9U * 7000U);
    uint64_t del = which == 1 ? 7U : 0U;
    ByteSlice ins = which == 1 ? slice_from_cstr("q\t") : slice_from_cstr("zz ");
    TEST_ASSERT(buffer_begin_edit(fx.buf, slice_empty()) == STATUS_OK);
    TEST_ASSERT(
        buffer_edit_replace(
            fx.buf, (BufferReplaceSpec){ .offset = pos, .delete_length = del, .text = ins }
        )
            .status
        == STATUS_OK
    );
    ChangeSet* cs = nullptr;
    TEST_ASSERT(change_set_clone(allocator_heap(), buffer_open_changes(fx.buf), &cs) == STATUS_OK);
    TEST_ASSERT(buffer_commit_edit(fx.buf, slice_empty(), nullptr) == STATUS_OK);
    layout_cache_on_changes(fx.cache, fx.buf, cs);
    change_set_destroy(cs);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) <= before_len);
    if (which == 2U) {
        TEST_ASSERT(layout_test_checkpoint_count(fx.cache) > before_len / 2U);
    }
    if (which == 0U) {
        TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == 0);
    }

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    uint64_t new_len = line_len + ins.len - del;
    compare_envs(&env, &fresh, new_len);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
}

static void run_hinted_long_line_case(uint32_t wmode) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    const char* unit = "word \xE6\x97\xA5\t";
    ByteSlice unit_s = slice_from_cstr(unit);
    for (uint32_t i = 0; i < 7500U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, unit_s) == STATUS_OK);
    }
    uint64_t line_len = byte_buffer_length(text);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\nsecond\n")) == STATUS_OK);

    constexpr uint32_t HINTS = 60;
    LayoutVirtual virt[HINTS];
    uint8_t virt_text[HINTS * 4U];
    for (uint32_t i = 0; i < HINTS; i += 1U) {
        virt[i] = (LayoutVirtual){
            .byte = (uint64_t)i * 9U * 120U,
            .text_off = i * 4U,
            .text_len = 4U,
        };
        memcpy(virt_text + i * 4U, ": ab", 4);
    }

    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
    fx.cfg.wrap = wmode != 2U;
    fx.cfg.wordwrap = wmode == 1U;
    LayoutEnv env = env_for(&fx, u16_from_u32(wmode == 1U ? 73U : 40U));
    env.virt = virt;
    env.virt_text = virt_text;
    env.virt_count = HINTS;
    env.virt_epoch = 7;

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    compare_envs(&env, &env, line_len);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= 3U);

    uint64_t count = layout_test_checkpoint_count(fx.cache);
    bool past_hints = false;
    for (uint64_t i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx.cache, i);
        past_hints = past_hints || item.byte_in_line > (uint64_t)HINTS * 9U * 120U / 2U;
    }
    TEST_ASSERT(past_hints);

    compare_envs(&env, &fresh, line_len);
    uint64_t late = 9U * 7400U;
    VisualPos cached = layout_byte_to_visual(&env, 0, late);
    VisualPos plain = layout_byte_to_visual(&fresh, 0, late);
    TEST_ASSERT(cached.row == plain.row && cached.col == plain.col);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
}

static void test_hinted_long_line_uses_checkpoints(void) {
    run_hinted_long_line_case(0);
    run_hinted_long_line_case(1);
    run_hinted_long_line_case(2);
}

static void test_hinted_line_seek_is_bounded_by_the_checkpoint_gap(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    for (uint32_t i = 0; i < 20000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("abcdefgh")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\n")) == STATUS_OK);
    LayoutVirtual virt[2] = {
        { .byte = 100, .text_off = 0, .text_len = 3 },
        { .byte = 150000, .text_off = 3, .text_len = 3 },
    };
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
    LayoutEnv env = env_for(&fx, 50);
    env.virt = virt;
    env.virt_text = (const uint8_t*)": x: y";
    env.virt_count = 2;
    env.virt_epoch = 3;
    (void)layout_byte_to_visual(&env, 0, 159000);
    uint64_t count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(count >= 30U);
    uint64_t newest = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx.cache, i);
        newest = max_u64(newest, item.byte_in_line);
    }
    TEST_ASSERT(newest + 2U * 4096U + 64U > 159000U);
    fixture_destroy(&fx);
}

static void test_long_line_wrap_before(void) {
    run_long_line_case(0, 0);
}

static void test_long_line_wrap_inside(void) {
    run_long_line_case(0, 1);
}

static void test_long_line_wrap_after(void) {
    run_long_line_case(0, 2);
}

static void test_long_line_word_before(void) {
    run_long_line_case(1, 0);
}

static void test_long_line_word_inside(void) {
    run_long_line_case(1, 1);
}

static void test_long_line_word_after(void) {
    run_long_line_case(1, 2);
}

static void test_long_line_nowrap_before(void) {
    run_long_line_case(2, 0);
}

static void test_long_line_nowrap_inside(void) {
    run_long_line_case(2, 1);
}

static void test_long_line_nowrap_after(void) {
    run_long_line_case(2, 2);
}

static uint32_t rng_next(uint32_t* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state >> 8;
}

static void append_random_piece(ByteBuffer* out, uint32_t* rng) {
    static const char* const pieces[] = {
        "w",
        "o",
        "rd",
        " ",
        " ",
        "\t",
        "\xE6\x97\xA5",
        "e\xCC\x81",
        FAMILY,
        "\xFF",
        "abcdefghijklmnopqrstuvwxyz",
        "x",
        "-",
        "\xC3",
    };
    uint32_t count = (uint32_t)(sizeof(pieces) / sizeof(pieces[0]));
    const char* piece = pieces[rng_next(rng) % count];
    TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(piece)) == STATUS_OK);
}

static void check_line_consistency(const LayoutEnv* env, uint64_t line_len) {
    uint64_t rows = layout_count_visual_rows(env, 0);
    uint64_t step = max_u64(line_len / 16U, 1U);
    for (uint64_t from = 0; from < line_len; from += step) {
        uint64_t b = next_ascii(env->buf, from);
        if (b >= line_len) {
            break;
        }
        VisualPos p = layout_byte_to_visual(env, 0, b);
        TEST_ASSERT(p.row < rows);
        TEST_ASSERT(layout_visual_to_byte(env, 0, p.row, p.col) == b);
    }
}

static void run_random_remap(uint32_t seed, uint32_t first_iter) {
    static const uint16_t cols_list[8] = { 17, 80, 300, 23, 17, 700, 80, 40 };
    static const bool wrap_list[8] = { true, true, true, false, true, true, false, true };
    static const bool word_list[8] = { true, false, true, true, false, true, false, true };
    static const uint8_t tab_list[8] = { 8, 4, 4, 8, 4, 8, 4, 4 };
    uint32_t rng = seed;
    for (uint32_t iter = first_iter; iter < first_iter + 2U; iter += 1U) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
        uint32_t target = 4500U + rng_next(&rng) % 2000U;
        while (byte_buffer_length(text) < target) {
            append_random_piece(text, &rng);
        }
        uint64_t line_len = byte_buffer_length(text);
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\ntail\n")) == STATUS_OK);
        Fixture fx = { 0 };
        fixture_init(&fx, byte_buffer_slice(text));
        byte_buffer_destroy(text);
        fx.cfg.wrap = wrap_list[iter];
        fx.cfg.wordwrap = word_list[iter];
        fx.cfg.tabstop = tab_list[iter];
        LayoutEnv env = env_for(&fx, cols_list[iter]);
        check_line_consistency(&env, line_len);

        for (uint32_t round = 0; round < 2U; round += 1U) {
            ByteBuffer* ins = nullptr;
            TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &ins) == STATUS_OK);
            uint32_t pieces = 1U + rng_next(&rng) % 40U;
            for (uint32_t k = 0; k < pieces; k += 1U) {
                append_random_piece(ins, &rng);
            }
            uint64_t pos = rng_next(&rng) % (line_len + 1U);
            uint64_t del = rng_next(&rng) % 3U == 0U ? rng_next(&rng) % 400U : 0U;
            del = min_u64(del, line_len - pos);
            TEST_ASSERT(buffer_begin_edit(fx.buf, slice_empty()) == STATUS_OK);
            BufferReplaceResult replaced = buffer_edit_replace(
                fx.buf, (BufferReplaceSpec){
                            .offset = pos,
                            .delete_length = del,
                            .text = byte_buffer_slice(ins),
                        }
            );
            TEST_ASSERT(replaced.status == STATUS_OK);
            uint64_t actual_del = replaced.actual_delete;
            ChangeSet* cs = nullptr;
            TEST_ASSERT(
                change_set_clone(allocator_heap(), buffer_open_changes(fx.buf), &cs) == STATUS_OK
            );
            TEST_ASSERT(buffer_commit_edit(fx.buf, slice_empty(), nullptr) == STATUS_OK);
            layout_cache_on_changes(fx.cache, fx.buf, cs);
            change_set_destroy(cs);
            line_len = line_len - actual_del + byte_buffer_length(ins);
            byte_buffer_destroy(ins);

            LayoutCache* fresh_cache = nullptr;
            TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
            LayoutEnv fresh = env;
            fresh.cache = fresh_cache;
            compare_envs(&env, &fresh, line_len);
            check_line_consistency(&env, line_len);
            layout_cache_destroy(fresh_cache);
        }
        fixture_destroy(&fx);
    }
}

static void test_randomized_remap_a(void) {
    run_random_remap(12345U, 0);
}

static void test_randomized_remap_b(void) {
    run_random_remap(777U, 2);
}

static void test_randomized_remap_c(void) {
    run_random_remap(31337U, 4);
}

static void test_randomized_remap_d(void) {
    run_random_remap(99U, 6);
}

typedef struct {
    uint64_t pos;
    uint64_t del;
    const char* ins;
} EditSpec;

static void apply_edits_collect(Fixture* fx, const EditSpec* edits, uint32_t n, ChangeSet** out) {
    TEST_ASSERT(buffer_begin_edit(fx->buf, slice_empty()) == STATUS_OK);
    for (uint32_t i = n; i > 0; i -= 1U) {
        const EditSpec* e = &edits[i - 1U];
        TEST_ASSERT(
            buffer_edit_replace(
                fx->buf,
                (BufferReplaceSpec){
                    .offset = e->pos,
                    .delete_length = e->del,
                    .text = slice_from_cstr(e->ins),
                }
            )
                .status
            == STATUS_OK
        );
    }
    TEST_ASSERT(change_set_clone(allocator_heap(), buffer_open_changes(fx->buf), out) == STATUS_OK);
    TEST_ASSERT(buffer_commit_edit(fx->buf, slice_empty(), nullptr) == STATUS_OK);
    layout_cache_on_changes(fx->cache, fx->buf, *out);
}

static void apply_edits_and_remap(Fixture* fx, const EditSpec* edits, uint32_t n) {
    ChangeSet* cs = nullptr;
    apply_edits_collect(fx, edits, n, &cs);
    TEST_ASSERT(change_set_count(cs) == n);
    change_set_destroy(cs);
}

static void compare_line_at(const LayoutEnv* a, const LayoutEnv* b, uint64_t start, uint64_t len) {
    TEST_ASSERT(layout_count_visual_rows(a, start) == layout_count_visual_rows(b, start));
    uint64_t rows = layout_count_visual_rows(b, start);
    for (uint64_t k = 0; k < 12U; k += 1U) {
        uint64_t cand = next_ascii(a->buf, start + (len * k) / 12U);
        if (cand >= start + len) {
            continue;
        }
        VisualPos pa = layout_byte_to_visual(a, start, cand);
        VisualPos pb = layout_byte_to_visual(b, start, cand);
        TEST_ASSERT(pa.row == pb.row && pa.col == pb.col && pa.width == pb.width);
        TEST_ASSERT(layout_visual_to_byte(a, start, pa.row, pa.col) == cand);
        uint64_t row = (rows * k) / 12U;
        TEST_ASSERT(
            layout_visual_to_byte(a, start, row, 3) == layout_visual_to_byte(b, start, row, 3)
        );
    }
    VisualPos ea = layout_byte_to_visual(a, start, start + len);
    VisualPos eb = layout_byte_to_visual(b, start, start + len);
    TEST_ASSERT(ea.row == eb.row && ea.col == eb.col);
    TEST_ASSERT(ea.row + 1U == rows);
}

static void compare_all_lines(const LayoutEnv* a, const LayoutEnv* b) {
    uint64_t lines = buffer_line_count(a->buf);
    uint64_t total = buffer_total_bytes(a->buf);
    for (uint64_t idx = 0; idx < lines; idx += 1U) {
        uint64_t start = 0;
        TEST_ASSERT(buffer_line_start(a->buf, idx, &start) == STATUS_OK);
        uint64_t end = total;
        if (idx + 1U < lines) {
            TEST_ASSERT(buffer_line_start(a->buf, idx + 1U, &end) == STATUS_OK);
            end -= 1U;
        }
        compare_line_at(a, b, start, end - start);
    }
}

static void warm_all_lines(const LayoutEnv* env) {
    uint64_t lines = buffer_line_count(env->buf);
    for (uint64_t idx = 0; idx < lines; idx += 1U) {
        uint64_t start = 0;
        TEST_ASSERT(buffer_line_start(env->buf, idx, &start) == STATUS_OK);
        (void)layout_count_visual_rows(env, start);
    }
}

static void append_repeated(ByteBuffer* out, const char* unit, uint32_t reps) {
    ByteSlice slice = slice_from_cstr(unit);
    for (uint32_t i = 0; i < reps; i += 1U) {
        TEST_ASSERT(byte_buffer_append(out, slice) == STATUS_OK);
    }
}

constexpr uint64_t LONG_UNIT_BYTES = 9;
constexpr uint32_t LONG_UNIT_REPS = 1500;
constexpr uint64_t LONG_LINE_BYTES = LONG_UNIT_BYTES * LONG_UNIT_REPS;

static void fixture_init_long_lines(
    Fixture* fx,
    const char* head,
    const char* mid,
    const char* tail
) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    const char* unit = "word \xE6\x97\xA5\t";
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(head)) == STATUS_OK);
    append_repeated(text, unit, LONG_UNIT_REPS);
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(mid)) == STATUS_OK);
    append_repeated(text, unit, LONG_UNIT_REPS);
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(tail)) == STATUS_OK);
    fixture_init(fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
}

static void run_multi_change_case(bool wordwrap, uint32_t scenario) {
    Fixture fx = { 0 };
    fixture_init_long_lines(&fx, "head line zero\n", "\nmiddle\n", "\ntail end\n");
    fx.cfg.wordwrap = wordwrap;
    LayoutEnv env = env_for(&fx, 37);
    warm_all_lines(&env);
    uint64_t long1 = 15;
    uint64_t mid = long1 + LONG_LINE_BYTES + 1U;
    uint64_t long2 = mid + 7U;
    uint64_t tail = long2 + LONG_LINE_BYTES + 1U;
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= 4U);

    if (scenario == 0U) {
        const EditSpec edits[] = {
            { 4, 0, "\n" },
            { mid + 6U, 1, "" },
            { tail + 2U, 2, "ZZ" },
        };
        apply_edits_and_remap(&fx, edits, 3);
    } else {
        const EditSpec edits[] = {
            { 4, 0, "\n" },
            { long2 + 7000U, 3, "q" },
            { tail + 8U, 1, "" },
        };
        apply_edits_and_remap(&fx, edits, 3);
        uint64_t count = layout_test_checkpoint_count(fx.cache);
        bool saw_long1 = false;
        for (uint64_t i = 0; i < count; i += 1U) {
            LayoutTestCheckpoint item = layout_test_checkpoint_at(fx.cache, i);
            saw_long1 = saw_long1 || item.line_start == long1 + 1U;
        }
        TEST_ASSERT(saw_long1);
    }

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    compare_all_lines(&env, &fresh);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
}

static void test_multi_change_set_merge_split_plain(void) {
    run_multi_change_case(false, 0);
}

static void test_multi_change_set_merge_split_word(void) {
    run_multi_change_case(true, 0);
}

static void test_multi_change_set_retains_earlier_line_plain(void) {
    run_multi_change_case(false, 1);
}

static void test_multi_change_set_retains_earlier_line_word(void) {
    run_multi_change_case(true, 1);
}

static void test_cache_checkpoints_shifted(void) {
    Fixture fx = { 0 };
    fixture_init_long_lines(&fx, "head\n", "\n", "\ntail\n");
    LayoutEnv env = env_for(&fx, 40);
    warm_all_lines(&env);
    uint64_t before_count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(before_count >= 6U && before_count <= 64U);
    LayoutTestCheckpoint before[64] = { 0 };
    TEST_ASSERT(layout_test_checkpoints_copy(fx.cache, before, 64U) == before_count);
    TEST_ASSERT(before[0].line_start == 5U);

    const EditSpec head_edit[] = { { 2, 0, "XYZ" } };
    apply_edits_and_remap(&fx, head_edit, 1);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == before_count);
    for (uint64_t i = 0; i < before_count; i += 1U) {
        LayoutTestCheckpoint after = layout_test_checkpoint_at(fx.cache, i);
        TEST_ASSERT(after.line_start == before[i].line_start + 3U);
        TEST_ASSERT(after.byte_in_line == before[i].byte_in_line);
        TEST_ASSERT(after.visual_row == before[i].visual_row);
        TEST_ASSERT(after.visual_col == before[i].visual_col);
    }

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    uint64_t kept_len = layout_test_checkpoint_count(fx.cache);
    compare_all_lines(&env, &fresh);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= kept_len);
    layout_cache_destroy(fresh_cache);

    uint64_t long2 = 8U + LONG_LINE_BYTES + 1U;
    uint64_t pivot = 6000;
    const EditSpec second_edit[] = { { long2 + pivot, 1, "" } };
    before_count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(layout_test_checkpoints_copy(fx.cache, before, 64U) == before_count);
    apply_edits_and_remap(&fx, second_edit, 1);
    uint64_t after_count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(after_count < before_count);
    uint64_t long1_kept = 0;
    uint64_t long2_kept = 0;
    for (uint64_t i = 0; i < after_count; i += 1U) {
        LayoutTestCheckpoint after = layout_test_checkpoint_at(fx.cache, i);
        TEST_ASSERT(after.line_start == before[i].line_start);
        TEST_ASSERT(after.byte_in_line == before[i].byte_in_line);
        if (after.line_start == 8U) {
            long1_kept += 1U;
        } else {
            long2_kept += 1U;
            TEST_ASSERT(after.byte_in_line < pivot);
        }
    }
    TEST_ASSERT(long1_kept >= 3U);
    TEST_ASSERT(long2_kept >= 1U);
    fixture_destroy(&fx);
}

constexpr uint64_t RETAIN_REPS = 480;
constexpr uint64_t RETAIN_LINE = LONG_UNIT_BYTES * RETAIN_REPS;
constexpr uint64_t RETAIN_COLS = 40;
constexpr uint64_t SNAP_CAP = 256;

static void append_retain_line(ByteBuffer* out) {
    append_repeated(out, "word \xE6\x97\xA5\t", (uint32_t)RETAIN_REPS);
}

static void retain_fixture(Fixture* fx, const char* const* parts, uint32_t n) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    for (uint32_t i = 0; i < n; i += 1U) {
        if (parts[i][0] == 0) {
            continue;
        }
        if (parts[i][0] == '@') {
            append_retain_line(text);
        } else {
            TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(parts[i])) == STATUS_OK);
        }
    }
    fixture_init(fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
    LayoutEnv env = env_for(fx, u16_from_u64(RETAIN_COLS));
    warm_all_lines(&env);
}

static uint64_t snapshot_cache(const Fixture* fx, LayoutTestCheckpoint* out) {
    uint64_t count = layout_test_checkpoint_count(fx->cache);
    TEST_ASSERT(count <= SNAP_CAP);
    return layout_test_checkpoints_copy(fx->cache, out, SNAP_CAP);
}

static uint64_t count_for_line(const Fixture* fx, uint64_t line_start) {
    uint64_t count = layout_test_checkpoint_count(fx->cache);
    uint64_t found = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx->cache, i);
        found += item.line_start == line_start ? 1U : 0U;
    }
    return found;
}

static bool has_checkpoint(const Fixture* fx, LayoutTestCheckpoint want) {
    uint64_t count = layout_test_checkpoint_count(fx->cache);
    for (uint64_t i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx->cache, i);
        if (item.line_start == want.line_start && item.byte_in_line == want.byte_in_line
            && item.visual_row == want.visual_row && item.visual_col == want.visual_col) {
            return true;
        }
    }
    return false;
}

static void check_cache_sound(Fixture* fx, uint16_t cols) {
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env_for(fx, cols);
    fresh.cache = fresh_cache;
    uint64_t count = layout_test_checkpoint_count(fx->cache);
    for (uint64_t i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx->cache, i);
        uint64_t idx = 0;
        uint64_t begin = 0;
        TEST_ASSERT(buffer_byte_to_line(fx->buf, item.line_start, &idx, &begin) == STATUS_OK);
        TEST_ASSERT(begin == item.line_start);
        VisualPos p =
            layout_byte_to_visual(&fresh, item.line_start, item.line_start + item.byte_in_line);
        TEST_ASSERT(p.row == item.visual_row && p.col == item.visual_col);
    }
    layout_cache_destroy(fresh_cache);
}

static void compare_lines_quick(Fixture* fx, uint16_t cols) {
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv env = env_for(fx, cols);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    uint64_t lines = buffer_line_count(fx->buf);
    for (uint64_t idx = 0; idx < lines; idx += 1U) {
        uint64_t start = 0;
        uint64_t end = 0;
        TEST_ASSERT(buffer_line_range(fx->buf, idx, &start, &end) == STATUS_OK);
        uint64_t rows = layout_count_visual_rows(&env, start);
        TEST_ASSERT(rows == layout_count_visual_rows(&fresh, start));
        VisualPos a = layout_byte_to_visual(&env, start, end);
        VisualPos b = layout_byte_to_visual(&fresh, start, end);
        TEST_ASSERT(a.row == b.row && a.col == b.col);
        uint64_t mid = layout_visual_to_byte(&env, start, a.row / 2U, 3);
        TEST_ASSERT(mid == layout_visual_to_byte(&fresh, start, a.row / 2U, 3));
    }
    layout_cache_destroy(fresh_cache);
}

static void check_equals_fresh(Fixture* fx) {
    check_cache_sound(fx, u16_from_u64(RETAIN_COLS));
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv env = env_for(fx, u16_from_u64(RETAIN_COLS));
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    compare_all_lines(&env, &fresh);
    layout_cache_destroy(fresh_cache);
}

static void test_cache_retains_lines_between_edits(void) {
    const char* parts[] = { "a\n", "@", "\nmid\n", "@", "\nend\n" };
    Fixture fx = { 0 };
    retain_fixture(&fx, parts, 5);
    LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
    uint64_t n = snapshot_cache(&fx, before);
    uint64_t first = 2;
    uint64_t second = first + RETAIN_LINE + 5U;
    uint64_t end = second + RETAIN_LINE + 1U;
    TEST_ASSERT(n == 2U);
    TEST_ASSERT(before[0].line_start == first && before[1].line_start == second);

    const EditSpec edits[] = { { 1, 0, "XY" }, { end + 1U, 1, "" } };
    apply_edits_and_remap(&fx, edits, 2);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == 2U);
    for (uint64_t i = 0; i < n; i += 1U) {
        LayoutTestCheckpoint want = before[i];
        want.line_start += 2U;
        TEST_ASSERT(has_checkpoint(&fx, want));
    }
    check_equals_fresh(&fx);
    fixture_destroy(&fx);
}

static void test_cache_lf_at_line_end_retains_line(void) {
    const char* parts[] = { "@", "\n", "@", "\n" };
    Fixture fx = { 0 };
    retain_fixture(&fx, parts, 4);
    LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
    uint64_t n = snapshot_cache(&fx, before);
    TEST_ASSERT(n == 2U);
    TEST_ASSERT(before[0].byte_in_line + 4U * RETAIN_COLS + 256U > RETAIN_LINE);

    const EditSpec edits[] = { { RETAIN_LINE, 0, "\n" } };
    apply_edits_and_remap(&fx, edits, 1);
    TEST_ASSERT(has_checkpoint(&fx, before[0]));
    LayoutTestCheckpoint moved = before[1];
    moved.line_start += 1U;
    TEST_ASSERT(has_checkpoint(&fx, moved));
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == 2U);
    check_equals_fresh(&fx);
    fixture_destroy(&fx);
}

typedef struct {
    const char* name;
    uint64_t pos;
    uint64_t del;
    const char* ins;
    bool keep[3];
} BoundaryCase;

constexpr uint64_t LINE_B = RETAIN_LINE + 1U;
constexpr uint64_t LINE_B_END = LINE_B + RETAIN_LINE;
constexpr uint64_t LINE_C = LINE_B_END + 1U;

static void run_boundary_case(const BoundaryCase* bc, bool trailing_lf) {
    const char* parts[] = { "@", "\n", "@", "\n", "@", trailing_lf ? "\n" : "" };
    Fixture fx = { 0 };
    retain_fixture(&fx, parts, 6);
    LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
    uint64_t n = snapshot_cache(&fx, before);
    TEST_ASSERT(n == 3U);
    const uint64_t starts[3] = { 0, LINE_B, LINE_C };
    EditSpec edit = { bc->pos, bc->del, bc->ins };
    apply_edits_and_remap(&fx, &edit, 1);
    uint64_t ins_len = (uint64_t)strlen(bc->ins);
    for (uint32_t i = 0; i < 3U; i += 1U) {
        bool before_edit = bc->pos + bc->del <= starts[i];
        uint64_t shifted = before_edit ? starts[i] + ins_len - bc->del : starts[i];
        if (bc->keep[i]) {
            LayoutTestCheckpoint want = before[i];
            want.line_start = shifted;
            TEST_ASSERT(has_checkpoint(&fx, want));
        } else {
            TEST_ASSERT(count_for_line(&fx, shifted) == 0);
        }
    }
    check_cache_sound(&fx, u16_from_u64(RETAIN_COLS));
    compare_lines_quick(&fx, u16_from_u64(RETAIN_COLS));
    fixture_destroy(&fx);
}

static void test_cache_boundary_inserts(void) {
    const BoundaryCase cases[] = {
        { "insert at line start", LINE_B, 0, "x", { true, false, true } },
        { "insert at line start ending in LF", LINE_B, 0, "x\n", { true, true, true } },
        { "insert at first line start", 0, 0, "x", { false, true, true } },
        { "insert before LF", LINE_B_END, 0, "x", { true, false, true } },
        { "insert before LF ending in LF", LINE_B_END, 0, "x\n", { true, false, true } },
        { "insert LF before LF", LINE_B_END, 0, "\n", { true, true, true } },
        { "insert LF then text before LF", LINE_B_END, 0, "\nx", { true, true, true } },
    };
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i += 1U) {
        run_boundary_case(&cases[i], true);
    }
}

static void test_cache_boundary_after_lf_and_deletes(void) {
    const BoundaryCase cases[] = {
        { "insert right after LF", LINE_C, 0, "x", { true, true, false } },
        { "insert right after LF ending in LF", LINE_C, 0, "x\n", { true, true, true } },
        { "delete own LF", LINE_B_END, 1, "", { true, false, false } },
        { "delete previous LF", LINE_B - 1U, 1, "", { false, false, true } },
        { "delete line tail", LINE_B_END - 1U, 1, "", { true, false, true } },
        { "insert inside line", LINE_B + 2000U, 0, "x", { true, false, true } },
        { "split line with LF", LINE_B + 2000U, 0, "\n", { true, false, true } },
        { "replace own LF by text", LINE_B_END, 1, "x", { true, false, false } },
    };
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i += 1U) {
        run_boundary_case(&cases[i], true);
    }
}

static void test_cache_last_line_without_lf(void) {
    const BoundaryCase cases[] = {
        { "append LF at end", LINE_C + RETAIN_LINE, 0, "\n", { true, true, true } },
        { "append text at end", LINE_C + RETAIN_LINE, 0, "x", { true, true, false } },
        { "append LF then text at end", LINE_C + RETAIN_LINE, 0, "\nx", { true, true, true } },
        { "append text then LF at end", LINE_C + RETAIN_LINE, 0, "x\n", { true, true, false } },
    };
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i += 1U) {
        run_boundary_case(&cases[i], false);
    }
}

static uint64_t text_line_end(const ByteBuffer* text, uint64_t start) {
    const uint8_t* bytes = byte_buffer_data(text);
    uint64_t len = byte_buffer_length(text);
    uint64_t end = start;
    while (end < len && bytes[end] != '\n') {
        end += 1U;
    }
    return end;
}

static bool oracle_untouched(
    const ByteBuffer* old_text,
    const ByteBuffer* new_text,
    const Change* edits,
    uint64_t n,
    uint64_t start
) {
    uint64_t old_len = byte_buffer_length(old_text);
    uint64_t new_len = byte_buffer_length(new_text);
    uint64_t end = text_line_end(old_text, start);
    uint64_t extent_end = end < old_len ? end + 1U : end;
    uint64_t shifted = start;
    for (uint64_t i = 0; i < n; i += 1U) {
        const Change* e = &edits[i];
        if (e->deleted_len > 0 && e->pos < extent_end && e->pos + e->deleted_len > start) {
            return false;
        }
        if (e->deleted_len == 0 && e->pos > start && e->pos < end) {
            return false;
        }
        if (e->pos + e->deleted_len <= start) {
            shifted = shifted + e->inserted_len - e->deleted_len;
        }
    }
    const uint8_t* bytes = byte_buffer_data(new_text);
    if (shifted > 0 && bytes[shifted - 1U] != '\n') {
        return false;
    }
    uint64_t new_end = shifted + (end - start);
    return new_end == new_len || (new_end < new_len && bytes[new_end] == '\n');
}

static void read_all(const Buffer* buf, ByteBuffer* out) {
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

static void build_random_lines(ByteBuffer* text, uint32_t* rng) {
    uint32_t lines = 5U + rng_next(rng) % 4U;
    for (uint32_t i = 0; i < lines; i += 1U) {
        if (rng_next(rng) % 2U == 0U) {
            append_repeated(text, "word \xE6\x97\xA5\t", 470U + rng_next(rng) % 20U);
        } else {
            uint32_t len = rng_next(rng) % 12U;
            for (uint32_t k = 0; k < len; k += 1U) {
                append_random_piece(text, rng);
            }
        }
        if (i + 1U < lines || rng_next(rng) % 2U == 0U) {
            TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\n")) == STATUS_OK);
        }
    }
}

static uint32_t build_random_edits(
    const ByteBuffer* text,
    uint32_t* rng,
    EditSpec* edits,
    uint32_t cap
) {
    static const char* const inserts[] = { "", "x", "\n", "x\n", "\n\n", "\nx", "ab" };
    const uint8_t* bytes = byte_buffer_data(text);
    uint64_t text_len = byte_buffer_length(text);
    uint64_t picks[4] = { 0 };
    uint32_t want = 1U + rng_next(rng) % cap;
    for (uint32_t i = 0; i < want; i += 1U) {
        uint64_t anchor = rng_next(rng) % (text_len + 1U);
        uint64_t line_end = text_line_end(text, anchor);
        uint32_t mode = rng_next(rng) % 5U;
        uint64_t line_start = anchor;
        while (line_start > 0 && bytes[line_start - 1U] != '\n') {
            line_start -= 1U;
        }
        picks[i] = mode == 0U
                       ? line_start
                       : (mode == 1U ? line_end
                                     : (mode == 2U ? min_u64(line_end + 1U, text_len) : anchor));
    }
    for (uint32_t i = 1; i < want; i += 1U) {
        for (uint32_t j = i; j > 0 && picks[j - 1U] > picks[j]; j -= 1U) {
            uint64_t tmp = picks[j];
            picks[j] = picks[j - 1U];
            picks[j - 1U] = tmp;
        }
    }
    uint32_t count = 0;
    uint64_t floor = 0;
    for (uint32_t i = 0; i < want; i += 1U) {
        uint64_t del = rng_next(rng) % 3U == 0U ? 1U + rng_next(rng) % 3U : 0U;
        del = min_u64(del, text_len - picks[i]);
        const char* ins = inserts[rng_next(rng) % (sizeof(inserts) / sizeof(inserts[0]))];
        bool fresh = count == 0 || picks[i] > floor;
        if (fresh && (del > 0 || ins[0] != 0)) {
            edits[count] = (EditSpec){ picks[i], del, ins };
            floor = picks[i] + del;
            count += 1U;
        }
    }
    return count;
}

static void run_random_retention(uint32_t seed, uint32_t iterations) {
    static const uint16_t cols_list[4] = { 40, 23, 40, 40 };
    uint32_t rng = seed;
    uint32_t retained_checks = 0;
    for (uint32_t iter = 0; iter < iterations; iter += 1U) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
        build_random_lines(text, &rng);
        Fixture fx = { 0 };
        fixture_init(&fx, byte_buffer_slice(text));
        fx.cfg.wrap = iter % 4U != 3U;
        fx.cfg.wordwrap = iter % 2U == 1U;
        LayoutEnv env = env_for(&fx, cols_list[iter % 4U]);
        warm_all_lines(&env);
        LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
        uint64_t n = snapshot_cache(&fx, before);

        EditSpec edits[4] = { 0 };
        uint32_t count = build_random_edits(text, &rng, edits, 4);
        ChangeSet* cs = nullptr;
        if (count > 0) {
            apply_edits_collect(&fx, edits, count, &cs);
        } else {
            TEST_ASSERT(change_set_create(allocator_heap(), &cs) == STATUS_OK);
        }
        const Change* actual = change_set_items(cs);
        uint64_t actual_count = change_set_count(cs);
        ByteBuffer* after_text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &after_text) == STATUS_OK);
        read_all(fx.buf, after_text);

        for (uint64_t i = 0; i < n; i += 1U) {
            uint64_t at = before[i].line_start;
            if (actual_count == 0
                || !oracle_untouched(text, after_text, actual, actual_count, at)) {
                continue;
            }
            LayoutTestCheckpoint want = before[i];
            for (uint64_t k = 0; k < actual_count; k += 1U) {
                if (actual[k].pos + actual[k].deleted_len <= at) {
                    want.line_start += actual[k].inserted_len - actual[k].deleted_len;
                }
            }
            TEST_ASSERT(has_checkpoint(&fx, want));
            retained_checks += 1U;
        }
        check_cache_sound(&fx, cols_list[iter % 4U]);
        compare_lines_quick(&fx, cols_list[iter % 4U]);
        change_set_destroy(cs);
        byte_buffer_destroy(after_text);
        byte_buffer_destroy(text);
        fixture_destroy(&fx);
    }
    TEST_ASSERT(retained_checks >= 5U);
}

static void test_cache_random_retention_a(void) {
    run_random_retention(4242U, 8);
}

static void test_cache_random_retention_b(void) {
    run_random_retention(8675309U, 8);
}

static void test_cache_random_retention_c(void) {
    run_random_retention(271828U, 8);
}

static void test_cache_key_change_and_nowrap_cache(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    for (uint32_t i = 0; i < 10000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("ab\t")) == STATUS_OK);
    }
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 20);
    VisualPos p = layout_byte_to_visual(&env, 0, 30000);
    TEST_ASSERT(p.col == 10000U * 4U);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) > 0);
    TEST_ASSERT(layout_visual_to_byte(&env, 0, 0, 20000) == 15000);
    fx.cfg.tabstop = 8;
    env = env_for(&fx, 20);
    p = layout_byte_to_visual(&env, 0, 30000);
    TEST_ASSERT(p.col == 10000U * 8U);
    fx.cfg.wrap = true;
    env = env_for(&fx, 20);
    p = layout_byte_to_visual(&env, 0, 30000);
    uint64_t rows = layout_count_visual_rows(&env, 0);
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(allocator_heap(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    VisualPos q = layout_byte_to_visual(&fresh, 0, 30000);
    TEST_ASSERT(p.row == q.row && p.col == q.col);
    TEST_ASSERT(rows == layout_count_visual_rows(&fresh, 0));
    layout_cache_invalidate_all(fx.cache);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == 0);
    p = layout_byte_to_visual(&env, 0, 30000);
    TEST_ASSERT(p.row == q.row && p.col == q.col);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

static void test_ensure_visible_lines(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    for (uint32_t i = 0; i < 100U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("line\n")) == STATUS_OK);
    }
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    LayoutEnv env = env_for(&fx, 20);
    ScrollAnchor anchor = { 0 };
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 5U * 9U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 5U * 10U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5 && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 5U * 50U + 2U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 41U);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 5U * 45U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 41U);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 5U * 20U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 20U && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 0) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 10, &anchor, 500) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 91U);
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

static void test_ensure_visible_within_wrapped_line(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    for (uint32_t i = 0; i < 1000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("x")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\nnext\n")) == STATUS_OK);
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    LayoutEnv env = env_for(&fx, 10);
    TEST_ASSERT(layout_count_visual_rows(&env, 0) == 100);
    ScrollAnchor anchor = { 0 };
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 500) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 46);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 480) == STATUS_OK);
    TEST_ASSERT(anchor.top_visual_row == 46);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 100) == STATUS_OK);
    TEST_ASSERT(anchor.top_visual_row == 10);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 999) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 95);
    TEST_ASSERT(layout_ensure_cursor_visible(&env, 5, &anchor, 1001 + 2) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 96);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 5, 10, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 10, .h = 5 };
    RenderCursor rc = { 0 };
    anchor = (ScrollAnchor){ .top_line_byte = 0, .top_visual_row = 46 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 500 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(rc.visible && rc.row == 4 && rc.col == 0);
    TEST_ASSERT(cell_is_str(grid, 0, 0, "x"));
    TEST_ASSERT(cell_is_str(grid, 4, 9, "x"));
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

static void test_wordwrap_wide_and_tabs(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab " FAMILY "\xE6\x97\xA5 x\ty");
    fx.cfg.wordwrap = true;
    LayoutEnv env = env_for(&fx, 4);
    VisualPos p = layout_byte_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 1 && p.col == 0 && p.width == 2);
    p = layout_byte_to_visual(&env, 0, 3 + FAMILY_LEN);
    TEST_ASSERT(p.row == 1 && p.col == 2 && p.width == 2);
    p = layout_byte_to_visual(&env, 0, 6 + FAMILY_LEN);
    TEST_ASSERT(p.row == 2 && p.col == 0);
    uint64_t total = buffer_total_bytes(fx.buf);
    uint64_t rows = layout_count_visual_rows(&env, 0);
    for (uint64_t b = 0; b <= total; b += 1U) {
        uint8_t c = 0;
        if (b < total) {
            TEST_ASSERT(buffer_read(fx.buf, b, 1, &c) == STATUS_OK);
        }
        if (c >= 0x80U) {
            continue;
        }
        p = layout_byte_to_visual(&env, 0, b);
        TEST_ASSERT(p.row < rows);
        TEST_ASSERT(layout_visual_to_byte(&env, 0, p.row, p.col) == b);
    }
    fixture_destroy(&fx);
}

static void test_render_nowrap_right_clip(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab\xE6\x97\xA5z");
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 3);
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 1, 3, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 3, .h = 1 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 0, 0, "a"));
    TEST_ASSERT(cell_is_str(grid, 0, 1, "b"));
    TEST_ASSERT(cell_is_str(grid, 0, 2, " "));
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 0);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void test_render_gutter_and_cursor(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(
        &fx, "one\ntwo\tx\n\xE6\x97\xA5"
             "b\nlast"
    );
    fx.cfg.show_line_numbers = true;
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 8, 30, &grid) == STATUS_OK);
    ViewRect rect = { .x = 3, .y = 1, .w = 20, .h = 6 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(layout_gutter_width(fx.buf, &fx.cfg, 20) == 4);
    TEST_ASSERT(env.text_cols == 16);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid,
            &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 4U + 4U }, &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 1, 5, "1"));
    TEST_ASSERT(cell_is_str(grid, 2, 5, "2"));
    TEST_ASSERT(cell_is_str(grid, 4, 5, "4"));
    TEST_ASSERT(cell_is_str(grid, 1, 6, " "));
    TEST_ASSERT(cell_is_str(grid, 1, 7, "o"));
    TEST_ASSERT(cell_is_str(grid, 2, 7, "t"));
    TEST_ASSERT(cell_is_str(grid, 2, 11, "x"));
    TEST_ASSERT(cell_is_str(grid, 3, 7, "\xE6\x97\xA5"));
    TEST_ASSERT(cell_grid_at(grid, 3, 7)->width == 2);
    TEST_ASSERT(cell_is_str(grid, 3, 9, "b"));
    TEST_ASSERT(cell_is_str(grid, 5, 7, " "));
    TEST_ASSERT(cell_is_str(grid, 0, 7, " "));
    TEST_ASSERT(rc.visible && rc.row == 2 && rc.col == 11);

    TEST_ASSERT(cell_grid_at(grid, 1, 5)->attrs == CELL_ATTR_DIM);
    TEST_ASSERT(cell_grid_at(grid, 2, 5)->attrs == 0);

    fx.cfg.relative_line_numbers = true;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 4 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 1, 5, "1"));
    TEST_ASSERT(cell_is_str(grid, 2, 5, "2"));
    TEST_ASSERT(cell_is_str(grid, 3, 5, "1"));
    TEST_ASSERT(cell_is_str(grid, 4, 5, "2"));

    anchor = (ScrollAnchor){ .top_line_byte = 4U };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 4 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 1, 7, "t"));
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 7);

    fx.cfg.show_line_numbers = false;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    anchor = (ScrollAnchor){ 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 1, 3, "o"));
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 6);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static bool cell_bg_is(const CellGrid* grid, uint16_t row, uint16_t col, CellColor bg) {
    return color_eq(cell_grid_at(grid, row, col)->bg, bg);
}

static void test_render_styled_spans(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab\tc\n\nz");
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 4, 12, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 12, .h = 4 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    CellColor red = color_rgb(200, 0, 0);
    CellColor blue = color_rgb(0, 0, 200);
    CellColor white = color_rgb(255, 255, 255);
    LayoutSpan spans[] = {
        { .start = 1, .end = 3, .bg = red, .attrs = CELL_ATTR_BOLD },
        { .start = 4, .end = 5, .fg = white, .bg = blue },
        { .start = 5, .end = 5, .bg = red },
        { .start = 6, .end = 6, .bg = blue },
        { .start = 7, .end = 7, .bg = blue },
    };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid,
            &(
                LayoutRenderSpec
            ){ .rect = rect, .anchor = &anchor, .cursor_byte = 0, .spans = spans, .span_count = 5 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_bg_is(grid, 0, 0, color_default()));
    TEST_ASSERT(cell_bg_is(grid, 0, 1, red));
    TEST_ASSERT((cell_grid_at(grid, 0, 1)->attrs & CELL_ATTR_BOLD) != 0);
    TEST_ASSERT(cell_bg_is(grid, 0, 2, red));
    TEST_ASSERT(cell_bg_is(grid, 0, 3, red));
    TEST_ASSERT(cell_is_str(grid, 0, 4, "c"));
    TEST_ASSERT(cell_bg_is(grid, 0, 4, color_default()));
    TEST_ASSERT(cell_bg_is(grid, 0, 5, blue));
    TEST_ASSERT(color_eq(cell_grid_at(grid, 0, 5)->fg, white));
    TEST_ASSERT(cell_bg_is(grid, 1, 0, red));
    TEST_ASSERT(cell_is_str(grid, 2, 0, "z"));
    TEST_ASSERT(cell_bg_is(grid, 2, 0, color_default()));
    TEST_ASSERT(cell_bg_is(grid, 2, 1, blue));
    TEST_ASSERT(cell_bg_is(grid, 3, 0, color_default()));

    fx.cfg.wrap = false;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid,
            &(
                LayoutRenderSpec
            ){ .rect = rect, .anchor = &anchor, .cursor_byte = 0, .spans = spans, .span_count = 5 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_bg_is(grid, 0, 5, blue));
    TEST_ASSERT(cell_bg_is(grid, 1, 0, red));
    TEST_ASSERT(cell_bg_is(grid, 2, 1, blue));
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static void test_render_wrapped_cursor_and_end(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "abcdefghij\nz");
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(allocator_heap(), 4, 4, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 4, .h = 4 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 9 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(rc.visible && rc.row == 2 && rc.col == 1);
    TEST_ASSERT(cell_is_str(grid, 2, 1, "j"));
    TEST_ASSERT(cell_is_str(grid, 3, 0, "z"));
    TEST_ASSERT(
        layout_render_buffer_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 12 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(rc.visible && rc.row == 3 && rc.col == 1);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

int main(void) {
    const TestCase cases[] = {
        { "tab_expansion", test_tab_expansion },
        { "wide_and_zwj", test_wide_and_zwj },
        { "invalid_bytes", test_invalid_bytes },
        { "raw_token_wrap_atomic", test_raw_token_wrap_atomic },
        { "raw_token_render", test_raw_token_render },
        { "raw_token_nowrap_clip", test_raw_token_nowrap_clip },
        { "control_token_wrap_atomic", test_control_token_wrap_atomic },
        { "control_token_render", test_control_token_render },
        { "control_token_nowrap_clip", test_control_token_nowrap_clip },
        { "wrap_rows_and_wordwrap", test_wrap_rows_and_wordwrap },
        { "nowrap_horizontal", test_nowrap_horizontal },
        { "roundtrip", test_roundtrip },
        { "hinted_long_line_checkpoints", test_hinted_long_line_uses_checkpoints },
        { "hinted_seek_bounded", test_hinted_line_seek_is_bounded_by_the_checkpoint_gap },
        { "long_line_wrap_before", test_long_line_wrap_before },
        { "long_line_wrap_inside", test_long_line_wrap_inside },
        { "long_line_wrap_after", test_long_line_wrap_after },
        { "long_line_word_before", test_long_line_word_before },
        { "long_line_word_inside", test_long_line_word_inside },
        { "long_line_word_after", test_long_line_word_after },
        { "long_line_nowrap_before", test_long_line_nowrap_before },
        { "long_line_nowrap_inside", test_long_line_nowrap_inside },
        { "long_line_nowrap_after", test_long_line_nowrap_after },
        { "randomized_remap_a", test_randomized_remap_a },
        { "randomized_remap_b", test_randomized_remap_b },
        { "randomized_remap_c", test_randomized_remap_c },
        { "randomized_remap_d", test_randomized_remap_d },
        { "multi_change_set_merge_split_plain", test_multi_change_set_merge_split_plain },
        { "multi_change_set_merge_split_word", test_multi_change_set_merge_split_word },
        { "multi_change_set_retains_earlier_line_plain",
          test_multi_change_set_retains_earlier_line_plain },
        { "multi_change_set_retains_earlier_line_word",
          test_multi_change_set_retains_earlier_line_word },
        { "cache_checkpoints_shifted", test_cache_checkpoints_shifted },
        { "cache_retains_lines_between_edits", test_cache_retains_lines_between_edits },
        { "cache_lf_at_line_end_retains_line", test_cache_lf_at_line_end_retains_line },
        { "cache_boundary_inserts", test_cache_boundary_inserts },
        { "cache_boundary_after_lf_and_deletes", test_cache_boundary_after_lf_and_deletes },
        { "cache_last_line_without_lf", test_cache_last_line_without_lf },
        { "cache_random_retention_a", test_cache_random_retention_a },
        { "cache_random_retention_b", test_cache_random_retention_b },
        { "cache_random_retention_c", test_cache_random_retention_c },
        { "cache_key_change_and_nowrap_cache", test_cache_key_change_and_nowrap_cache },
        { "ensure_visible_lines", test_ensure_visible_lines },
        { "ensure_visible_within_wrapped_line", test_ensure_visible_within_wrapped_line },
        { "wordwrap_wide_and_tabs", test_wordwrap_wide_and_tabs },
        { "render_nowrap_right_clip", test_render_nowrap_right_clip },
        { "render_gutter_and_cursor", test_render_gutter_and_cursor },
        { "render_styled_spans", test_render_styled_spans },
        { "render_wrapped_cursor_and_end", test_render_wrapped_cursor_and_end },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
