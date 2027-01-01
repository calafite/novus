/*
 * author: Walter Linhares
 * created: 2026-09-23
 * modified: 2026-12-31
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

#include <string.h>

#define FAMILY \
    "\xF0\x9F\x91\xA8" \
    "\xE2\x80\x8D" \
    "\xF0\x9F\x91\xA9" \
    "\xE2\x80\x8D" \
    "\xF0\x9F\x91\xA7"

constexpr u64 FAMILY_LEN = 18;

typedef struct {
    Buffer* buf;
    LayoutCache* cache;
    LayoutConfig cfg;
} Fixture;

/** initialize a layout fixture with buffer text and default test config. */
static void fixture_init(Fixture* fx, ByteSlice text) {
    TEST_ASSERT(buffer_create_empty(test_allocator(), &fx->buf) == STATUS_OK);
    if (text.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = text }, nullptr) == STATUS_OK
        );
    }
    TEST_ASSERT(layout_cache_create(test_allocator(), &fx->cache) == STATUS_OK);
    fx->cfg = layout_config_default();
    fx->cfg.show_line_numbers = false;
    fx->cfg.wordwrap = false;
}

/** initialize a layout fixture from a null-terminated string. */
static void fixture_init_cstr(Fixture* fx, const char* text) {
    fixture_init(fx, slice_from_cstr(text));
}

/** destroy the layout cache and buffer owned by fx. */
static void fixture_destroy(Fixture* fx) {
    layout_cache_destroy(fx->cache);
    buffer_destroy(fx->buf);
}

/** construct a layout environment for fx spanning cols by 10 rows. */
static LayoutEnv env_for(Fixture* fx, u16 cols) {
    ViewRect rect = { .x = 0, .y = 0, .w = cols, .h = 10 };
    return layout_env_make(fx->cache, fx->buf, &fx->cfg, rect);
}

/** return true when the grid cell at row and column equals expect. */
static bool cell_is(const CellGrid* grid, u16 row, u16 column, ByteSlice expect) {
    const Cell* cell = cell_grid_at(grid, row, column);
    return slice_eq(cell_grid_cell_bytes(grid, cell), expect);
}

/** return true when the grid cell at row and column equals c-string expect. */
static bool cell_is_str(const CellGrid* grid, u16 row, u16 column, const char* expect) {
    return cell_is(grid, row, column, slice_from_cstr(expect));
}

/** verify tab stop expansion, reverse mapping, and rendering. */
static void test_tab_expansion(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab\tc\t\td");
    LayoutEnv env = env_for(&fx, 40);
    VisualPos p = layout_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 0 && p.col == 2);
    p = layout_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 0 && p.col == 4);
    p = layout_to_visual(&env, 0, 4);
    TEST_ASSERT(p.row == 0 && p.col == 5);
    p = layout_to_visual(&env, 0, 5);
    TEST_ASSERT(p.row == 0 && p.col == 8);
    p = layout_to_visual(&env, 0, 6);
    TEST_ASSERT(p.row == 0 && p.col == 12);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 3) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 4) == 3);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 6) == 4);

    fx.cfg.tabstop = 8;
    env = env_for(&fx, 40);
    p = layout_to_visual(&env, 0, 3);
    TEST_ASSERT(p.col == 8);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 2, 20, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 20, .h = 2 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    fx.cfg.tabstop = 4;
    env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(
        layout_render_view(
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

/** verify wrapping and rendering for wide cjk characters and zwj emoji. */
static void test_wide_and_zwj(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
    LayoutEnv env = env_for(&fx, 5);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    VisualPos p = layout_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 0 && p.col == 2 && p.width == 2);
    p = layout_to_visual(&env, 0, 6);
    TEST_ASSERT(p.row == 1 && p.col == 0 && p.width == 2);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "abcd\xE6\x97\xA5");
    env = env_for(&fx, 5);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    p = layout_to_visual(&env, 0, 4);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "ab" FAMILY "c");
    env = env_for(&fx, 3);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    p = layout_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 1 && p.col == 0 && p.width == 2);
    p = layout_to_visual(&env, 0, 2 + FAMILY_LEN);
    TEST_ASSERT(p.row == 1 && p.col == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 1) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 2) == 2 + FAMILY_LEN);

    env = env_for(&fx, 2);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 3);
    p = layout_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    p = layout_to_visual(&env, 0, 2 + FAMILY_LEN);
    TEST_ASSERT(p.row == 2 && p.col == 0);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 3, 2, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 2, .h = 3 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        cell_is(grid, 1, 0, slice_from_parts(reinterpret_cast(const u8*, FAMILY), FAMILY_LEN))
    );
    TEST_ASSERT(cell_grid_at(grid, 1, 0)->width == 2);
    TEST_ASSERT(cell_is_str(grid, 2, 0, "c"));
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

/** verify invalid utf-8 byte placeholder width and rendering. */
static void test_invalid_bytes(void) {
    Fixture fx = { 0 };
    u8 raw[] = { 'a', 0xFF, 'b', 0xC3 };
    fixture_init(&fx, slice_from_parts(raw, 4));
    LayoutEnv env = env_for(&fx, 20);
    VisualPos p = layout_to_visual(&env, 0, 1);
    TEST_ASSERT(p.col == 1);
    p = layout_to_visual(&env, 0, 2);
    TEST_ASSERT(p.col == 5);
    p = layout_to_visual(&env, 0, 3);
    TEST_ASSERT(p.col == 6);
    p = layout_to_visual(&env, 0, 4);
    TEST_ASSERT(p.col == 10);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 20, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 20, .h = 1 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    const char* expect = "a<FF>b<C3>";
    for (u16 i = 0; i < 10U; i += 1U) {
        char one[2] = { expect[i], 0 };
        TEST_ASSERT(cell_is_str(grid, 0, i, one));
    }
    cell_grid_destroy(grid);

    env = env_for(&fx, 6);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    p = layout_to_visual(&env, 0, 2);
    TEST_ASSERT(p.row == 0 && p.col == 5);
    p = layout_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    fixture_destroy(&fx);
}

/** assert consecutive grid cells on row match each character in expect. */
static void check_cells(const CellGrid* grid, u16 row, const char* expect) {
    for (u16 i = 0; expect[i] != 0; i += 1U) {
        char one[2] = { expect[i], 0 };
        TEST_ASSERT(cell_is_str(grid, row, i, one));
    }
}

/** assert four consecutive cells starting at first carry CELL_ATTR_DIM. */
static void check_raw_dim(const CellGrid* grid, u16 row, u16 first) {
    for (u16 i = 0; i < 4U; i += 1U) {
        TEST_ASSERT(cell_grid_at(grid, row, first + i)->attrs == CELL_ATTR_DIM);
    }
}

/** verify layout positions for invalid-byte raw token wrapping at cols. */
static void check_raw_case(u16 cols, u64 rows, const VisualPos* expect, bool wordwrap) {
    u8 raw[] = { 'a', 'b', 0xFF, 'c', 'd' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 5));
    fx.cfg.wordwrap = wordwrap;
    LayoutEnv env = env_for(&fx, cols);
    TEST_ASSERT(layout_visual_rows(&env, 0) == rows);
    for (u64 b = 0; b <= 5U; b += 1U) {
        VisualPos p = layout_to_visual(&env, 0, b);
        TEST_ASSERT(p.row == expect[b].row && p.col == expect[b].col);
        TEST_ASSERT(layout_to_byte(&env, 0, p.row, p.col) == b);
    }
    fixture_destroy(&fx);
}

/** verify raw invalid-byte tokens wrap atomically at narrow widths. */
static void test_raw_wrap_atomic(void) {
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
    for (u32 ww = 0; ww < 2U; ww += 1U) {
        check_raw_case(7, 2, w7, ww == 1U);
        check_raw_case(5, 3, w5, ww == 1U);
        check_raw_case(4, 3, w4, ww == 1U);
        check_raw_case(3, 2, w3, ww == 1U);
    }

    u8 raw[] = { 'a', 'b', 0xFF, 'c', 'd' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 5));
    LayoutEnv env = env_for(&fx, 5);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 0) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 1) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 3) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 4) == 3);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 4) == 1);
    fixture_destroy(&fx);
}

/** render fixture into grid at width cols with cursor at cursor_byte. */
static RenderCursor render_at(Fixture* fx, CellGrid* grid, u16 cols, u64 cursor_byte) {
    ViewRect rect = { .x = 0, .y = 0, .w = cols, .h = cell_grid_rows(grid) };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    LayoutEnv env = layout_env_make(fx->cache, fx->buf, &fx->cfg, rect);
    TEST_ASSERT(
        layout_render_view(
            &env, grid,
            &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = cursor_byte }, &rc
        )
        == STATUS_OK
    );
    return rc;
}

/** verify rendering of two adjacent invalid utf-8 bytes. */
static void check_raw_twin_render(CellGrid* grid) {
    u8 twin[] = { 0xC3, 0xC3 };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(twin, 2));
    ViewRect rect = { .x = 0, .y = 0, .w = 7, .h = 4 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    static_cast(void, render_at(&fx, grid, 7, 0));
    check_cells(grid, 0, "<C3>   ");
    check_cells(grid, 1, "<C3>");
    fixture_destroy(&fx);
}

/** verify raw invalid-byte token rendering and dim attributes across widths. */
static void test_raw_token_render(void) {
    u8 raw[] = { 'a', 'b', 0xFF, 'c', 'd' };
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 4, 7, &grid) == STATUS_OK);
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 5));

    RenderCursor rc = render_at(&fx, grid, 7, 2);
    check_cells(grid, 0, "ab<FF>c");
    check_raw_dim(grid, 0, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 0)->attrs == 0);
    TEST_ASSERT(cell_grid_at(grid, 0, 6)->attrs == 0);
    check_cells(grid, 1, "d");
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 2);

    rc = render_at(&fx, grid, 5, 2);
    check_cells(grid, 0, "ab   ");
    check_cells(grid, 1, "<FF>c");
    check_raw_dim(grid, 1, 0);
    check_cells(grid, 2, "d");
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);

    rc = render_at(&fx, grid, 4, 3);
    check_cells(grid, 0, "ab  ");
    check_cells(grid, 1, "<FF>");
    check_cells(grid, 2, "cd  ");
    TEST_ASSERT(rc.visible && rc.row == 2 && rc.col == 0);

    rc = render_at(&fx, grid, 3, 3);
    check_cells(grid, 0, "ab ");
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->attrs == 0);
    check_cells(grid, 1, "cd ");
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);
    fixture_destroy(&fx);

    check_raw_twin_render(grid);
    cell_grid_destroy(grid);
}

/** verify horizontal clipping of raw invalid-byte tokens when wrap is off. */
static void test_raw_nowrap_clip(void) {
    u8 raw[] = { 'a', 0xFF, 'b' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(raw, 3));
    fx.cfg.wrap = false;
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 4, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 4, .h = 1 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { .horiz_col = 3 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "F>b ");
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

typedef struct {
    const u64* bounds;
    const VisualPos* expect;
    u32 count;
} CtlCheck;

/** verify layout positions for control-byte token wrapping cases. */
static void check_ctl_case(
    ByteSlice text,
    u16 cols,
    u64 rows,
    const CtlCheck* check,
    bool wordwrap
) {
    Fixture fx = { 0 };
    fixture_init(&fx, text);
    fx.cfg.wordwrap = wordwrap;
    LayoutEnv env = env_for(&fx, cols);
    TEST_ASSERT(layout_visual_rows(&env, 0) == rows);
    for (u32 i = 0; i < check->count; i += 1U) {
        VisualPos p = layout_to_visual(&env, 0, check->bounds[i]);
        TEST_ASSERT(p.row == check->expect[i].row && p.col == check->expect[i].col);
        TEST_ASSERT(p.width == check->expect[i].width);
        TEST_ASSERT(layout_to_byte(&env, 0, p.row, p.col) == check->bounds[i]);
    }
    fixture_destroy(&fx);
}

/** verify c0 and c1 control tokens wrap atomically across widths. */
static void test_ctl_wrap_atomic(void) {
    const u8 caret[] = { 'a', 'b', 0x01, 'c', 'd' };
    const u64 cb[] = { 0, 1, 2, 3, 4, 5 };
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
    const u8 c1text[] = { 'a', 0xC2, 0x85, 'b' };
    const u64 c1b[] = { 0, 1, 3, 4 };
    const VisualPos k6[] = { { 0, 0, 1 }, { 0, 1, 4 }, { 0, 5, 1 }, { 0, 6, 0 } };
    const VisualPos k5[] = { { 0, 0, 1 }, { 0, 1, 4 }, { 1, 0, 1 }, { 1, 1, 0 } };
    const VisualPos k4[] = { { 0, 0, 1 }, { 1, 0, 4 }, { 2, 0, 1 }, { 2, 1, 0 } };
    const VisualPos k3[] = { { 0, 0, 1 }, { 0, 1, 1 }, { 0, 2, 1 }, { 0, 3, 0 } };
    ByteSlice ctext = slice_from_parts(caret, 5);
    ByteSlice ktext = slice_from_parts(c1text, 4);
    for (u32 ww = 0; ww < 2U; ww += 1U) {
        bool wordwrap = ww == 1U;
        check_ctl_case(ctext, 7, 1, &(CtlCheck){ cb, c7, 6 }, wordwrap);
        check_ctl_case(ctext, 3, 3, &(CtlCheck){ cb, c3, 6 }, wordwrap);
        check_ctl_case(ctext, 2, 3, &(CtlCheck){ cb, c2, 6 }, wordwrap);
        check_ctl_case(ctext, 1, 5, &(CtlCheck){ cb, c1, 6 }, wordwrap);
        check_ctl_case(ktext, 6, 1, &(CtlCheck){ c1b, k6, 4 }, wordwrap);
        check_ctl_case(ktext, 5, 2, &(CtlCheck){ c1b, k5, 4 }, wordwrap);
        check_ctl_case(ktext, 4, 3, &(CtlCheck){ c1b, k4, 4 }, wordwrap);
        check_ctl_case(ktext, 3, 1, &(CtlCheck){ c1b, k3, 4 }, wordwrap);
    }

    Fixture fx = { 0 };
    fixture_init(&fx, ctext);
    LayoutEnv env = env_for(&fx, 7);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 2) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 3) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 4) == 3);
    fx.cfg.wrap = false;
    env = env_for(&fx, 7);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 2) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 3) == 2);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 4) == 3);
    VisualPos p = layout_to_visual(&env, 0, 2);
    TEST_ASSERT(p.col == 2 && p.width == 2);
    fixture_destroy(&fx);
}

/** assert count consecutive cells starting at first carry CELL_ATTR_DIM. */
static void check_dim_span(const CellGrid* grid, u16 row, u16 first, u16 count) {
    for (u16 i = 0; i < count; i += 1U) {
        TEST_ASSERT(cell_grid_at(grid, row, first + i)->attrs == CELL_ATTR_DIM);
    }
}

/** verify rendering of a c1 control character token and dim span. */
static void check_ctl_c1_render(CellGrid* grid) {
    const u8 c1[] = { 'a', 0xC2, 0x9F, 'b' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(c1, 4));
    RenderCursor rc = render_at(&fx, grid, 5, 1);
    check_cells(grid, 0, "a[9F]");
    check_cells(grid, 1, "b");
    check_dim_span(grid, 0, 1, 4);
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 1);
    fixture_destroy(&fx);
}

/** verify rendering and dim attributes for c0 and c1 control tokens. */
static void test_control_token_render(void) {
    const u8 text[] = { 'a', 0x01, 'b', 0x7F, 'c', '\r', 'd' };
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 8, 9, &grid) == STATUS_OK);
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(text, 7));

    RenderCursor rc = render_at(&fx, grid, 9, 3);
    check_cells(grid, 0, "a^Ab^?c^M");
    check_cells(grid, 1, "d");
    TEST_ASSERT(cell_grid_at(grid, 1, 0)->attrs == 0);
    TEST_ASSERT(cell_grid_at(grid, 0, 0)->attrs == 0);
    check_dim_span(grid, 0, 1, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 3)->attrs == 0);
    check_dim_span(grid, 0, 4, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 6)->attrs == 0);
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 4);

    rc = render_at(&fx, grid, 5, 3);
    check_cells(grid, 0, "a^Ab ");
    check_cells(grid, 1, "^?c^M");
    check_cells(grid, 2, "d");
    TEST_ASSERT(cell_grid_at(grid, 0, 4)->attrs == 0);
    check_dim_span(grid, 1, 0, 2);
    check_dim_span(grid, 1, 3, 2);
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);

    ViewRect rect = { .x = 0, .y = 0, .w = 1, .h = 8 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 7);
    rc = render_at(&fx, grid, 1, 1);
    check_cells(grid, 0, "a");
    check_cells(grid, 1, " ");
    check_cells(grid, 2, "b");
    check_cells(grid, 3, " ");
    TEST_ASSERT(cell_grid_at(grid, 1, 0)->attrs == 0);
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 0);
    fixture_destroy(&fx);

    check_ctl_c1_render(grid);
    cell_grid_destroy(grid);
}

/** verify horizontal clipping of c0 and c1 control tokens without wrapping. */
static void test_ctl_nowrap_clip(void) {
    const u8 caret[] = { 'a', 0x01, 'b' };
    const u8 c1[] = { 'a', 0xC2, 0x85, 'b' };
    Fixture fx = { 0 };
    fixture_init(&fx, slice_from_parts(caret, 3));
    fx.cfg.wrap = false;
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 4, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 4, .h = 1 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { .horiz_col = 2 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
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
        layout_render_view(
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
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 0 },
            &rc
        )
        == STATUS_OK
    );
    check_cells(grid, 0, "5]b ");
    check_dim_span(grid, 0, 0, 2);
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->attrs == 0);
    VisualPos p = layout_to_visual(&env, 0, 1);
    TEST_ASSERT(p.col == 1 && p.width == 4);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 3) == 1);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 4) == 1);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 5) == 3);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

/** verify soft wrap row counts and wordwrap break boundaries. */
static void test_wrap_wordwrap(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "xxxxxxxxxxxxxxxxxxxxxxxxx\nshort\n\n");
    LayoutEnv env = env_for(&fx, 10);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 3);
    TEST_ASSERT(layout_visual_rows(&env, 26) == 1);
    TEST_ASSERT(layout_visual_rows(&env, 32) == 1);
    VisualPos p = layout_to_visual(&env, 0, 24);
    TEST_ASSERT(p.row == 2 && p.col == 4);
    p = layout_to_visual(&env, 0, 10);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    p = layout_to_visual(&env, 0, 25);
    TEST_ASSERT(p.row == 2 && p.col == 5);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "aaaa bbbbbb");
    env = env_for(&fx, 8);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    p = layout_to_visual(&env, 0, 5);
    TEST_ASSERT(p.row == 0 && p.col == 5);
    p = layout_to_visual(&env, 0, 8);
    TEST_ASSERT(p.row == 1 && p.col == 0);

    fx.cfg.wordwrap = true;
    env = env_for(&fx, 8);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 2);
    p = layout_to_visual(&env, 0, 5);
    TEST_ASSERT(p.row == 1 && p.col == 0);
    p = layout_to_visual(&env, 0, 8);
    TEST_ASSERT(p.row == 1 && p.col == 3);
    TEST_ASSERT(layout_to_byte(&env, 0, 1, 0) == 5);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 4) == 4);
    fixture_destroy(&fx);

    fixture_init_cstr(&fx, "abcdefghijklmnop qrs");
    fx.cfg.wordwrap = true;
    env = env_for(&fx, 8);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 3);
    p = layout_to_visual(&env, 0, 16);
    TEST_ASSERT(p.row == 2 && p.col == 0);
    fixture_destroy(&fx);
}

/** verify horizontal scrolling clips wide glyphs cleanly on the left edge. */
static void check_nowrap_wide_clip(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(
        &fx, "a\xE6\x97\xA5"
             "b\xE6\x97\xA5"
             "c"
    );
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 4);
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 4, &grid) == STATUS_OK);
    ViewRect narrow = { .x = 0, .y = 0, .w = 4, .h = 1 };
    ScrollAnchor anchor = { .horiz_col = 2 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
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

/** verify horizontal scrolling, reveal, and rendering when wrap is disabled. */
static void test_nowrap_horizontal(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "0123456789012345678901234567890123456789\nab\n");
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 10);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 1);
    VisualPos p = layout_to_visual(&env, 0, 25);
    TEST_ASSERT(p.row == 0 && p.col == 25);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 17) == 17);

    ScrollAnchor anchor = { 0 };
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 25) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 16);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 20) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 16);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 3) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 3);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 12) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 3);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 13) == STATUS_OK);
    TEST_ASSERT(anchor.horiz_col == 4);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 3, 10, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 10, .h = 3 };
    anchor.horiz_col = 15;
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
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
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 2 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(!rc.visible);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);

    check_nowrap_wide_clip();
}

/** verify byte-to-visual and visual-to-byte roundtrip for each boundary. */
static void check_roundtrip(const LayoutEnv* env, const u64* bounds, u32 count) {
    for (u32 i = 0; i < count; i += 1U) {
        VisualPos p = layout_to_visual(env, 0, bounds[i]);
        u64 back = layout_to_byte(env, 0, p.row, p.col);
        TEST_ASSERT(back == bounds[i]);
    }
}

/** verify roundtrip mapping across mixed tabs, wide chars, zwj, and wrap modes. */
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
    const u64 bounds[] = { 0,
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
    u32 n = static_cast(u32, sizeof(bounds) / sizeof(bounds[0]));
    u16 widths[] = { 80, 12, 7, 5, 3, 2 };
    for (u32 w = 0; w < 6U; w += 1U) {
        for (u32 ww = 0; ww < 2U; ww += 1U) {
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

/** return the first ascii byte offset at or after from in buffer. */
static u64 next_ascii(const Buffer* buffer, u64 from) {
    u64 total = buffer_total_bytes(buffer);
    for (u64 b = from; b < total; b += 1U) {
        u8 c = 0;
        TEST_ASSERT(buffer_read(buffer, b, 1, &c) == STATUS_OK);
        if (c < 0x80U) {
            return b;
        }
    }
    return total;
}

/** assert two layout environments agree across sampled line positions. */
static void compare_envs(const LayoutEnv* first, const LayoutEnv* second, u64 line_len) {
    TEST_ASSERT(layout_visual_rows(first, 0) == layout_visual_rows(second, 0));
    u64 rows = layout_visual_rows(second, 0);
    for (u64 k = 0; k < 8U; k += 1U) {
        u64 cand = next_ascii(first->buf, (line_len * k) / 8U);
        if (cand >= line_len) {
            continue;
        }
        VisualPos pa = layout_to_visual(first, 0, cand);
        VisualPos pb = layout_to_visual(second, 0, cand);
        TEST_ASSERT(pa.row == pb.row && pa.col == pb.col && pa.width == pb.width);
        TEST_ASSERT(layout_to_byte(first, 0, pa.row, pa.col) == cand);
        u64 row = (rows * k) / 8U;
        TEST_ASSERT(layout_to_byte(first, 0, row, 3) == layout_to_byte(second, 0, row, 3));
    }
    VisualPos ea = layout_to_visual(first, 0, line_len);
    VisualPos eb = layout_to_visual(second, 0, line_len);
    TEST_ASSERT(ea.row == eb.row && ea.col == eb.col);
    TEST_ASSERT(ea.row + 1U == rows);
}

/** build a repeated multibyte long line followed by a short second line. */
static ByteBuffer* make_long_line(u64* out_line_len) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    ByteSlice unit_s = slice_from_cstr("word \xE6\x97\xA5\t");
    for (u32 i = 0; i < 7500U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, unit_s) == STATUS_OK);
    }
    *out_line_len = byte_buffer_length(text);
    TEST_ASSERT(*out_line_len > 65536U);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\nsecond\n")) == STATUS_OK);
    return text;
}

/** verify long-line checkpoint invalidation and equivalence after an edit. */
static void run_long_line_case(u32 wmode, u32 which) {
    u64 line_len = 0;
    ByteBuffer* text = make_long_line(&line_len);

    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
    fx.cfg.wrap = wmode != 2U;
    fx.cfg.wordwrap = wmode == 1U;
    u16 cols = 40U;
    if (wmode == 1U) {
        cols = 73U;
    }
    LayoutEnv env = env_for(&fx, cols);
    compare_envs(&env, &env, line_len);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= 3U);
    u64 before_len = layout_test_checkpoint_count(fx.cache);

    u64 pos = 9U * 7000U;
    if (which == 0U) {
        pos = 9U * 3U;
    } else if (which == 1U) {
        pos = 9U * 3500U + 5U;
    }
    u64 del = 0U;
    ByteSlice ins = slice_from_cstr("zz ");
    if (which == 1U) {
        del = 7U;
        ins = slice_from_cstr("q\t");
    }
    TEST_ASSERT(buffer_begin_edit(fx.buf, slice_empty()) == STATUS_OK);
    TEST_ASSERT(
        buffer_edit_replace(
            fx.buf, (BufferReplaceSpec){ .offset = pos, .delete_length = del, .text = ins }
        )
            .status
        == STATUS_OK
    );
    ChangeSet* cs = nullptr;
    TEST_ASSERT(change_set_clone(test_allocator(), buffer_open_changes(fx.buf), &cs) == STATUS_OK);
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
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    u64 new_len = line_len + ins.len - del;
    compare_envs(&env, &fresh, new_len);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
}

/** verify a long line with virtual text hints populates and reuses checkpoints. */
static void run_hinted_long_line(u32 wmode) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    const char* unit = "word \xE6\x97\xA5\t";
    ByteSlice unit_s = slice_from_cstr(unit);
    for (u32 i = 0; i < 7500U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, unit_s) == STATUS_OK);
    }
    u64 line_len = byte_buffer_length(text);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\nsecond\n")) == STATUS_OK);

    constexpr u32 HINTS = 60;
    LayoutVirtual virt[HINTS];
    u8 virt_text[HINTS * 4U];
    for (u32 i = 0; i < HINTS; i += 1U) {
        virt[i] = (LayoutVirtual){
            .byte = static_cast(u64, i) * 9U * 120U,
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
    u16 cols = 40U;
    if (wmode == 1U) {
        cols = 73U;
    }
    LayoutEnv env = env_for(&fx, cols);
    env.virt.items = virt;
    env.virt.text = virt_text;
    env.virt.count = HINTS;
    env.virt.epoch = 7;

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    compare_envs(&env, &env, line_len);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= 3U);

    u64 count = layout_test_checkpoint_count(fx.cache);
    bool past_hints = false;
    for (u64 i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx.cache, i);
        past_hints = past_hints || item.byte_in_line > static_cast(u64, HINTS) * 9U * 120U / 2U;
    }
    TEST_ASSERT(past_hints);

    compare_envs(&env, &fresh, line_len);
    u64 late = 9U * 7400U;
    VisualPos cached = layout_to_visual(&env, 0, late);
    VisualPos plain = layout_to_visual(&fresh, 0, late);
    TEST_ASSERT(cached.row == plain.row && cached.col == plain.col);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
}

/** verify hinted long lines record and match checkpoints across wrap modes. */
static void test_hinted_checkpoints(void) {
    run_hinted_long_line(0);
    run_hinted_long_line(1);
    run_hinted_long_line(2);
}

/** verify seeking in a hinted long line creates checkpoints near the target. */
static void test_hinted_seek_bound(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < 20000U; i += 1U) {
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
    env.virt.items = virt;
    env.virt.text = reinterpret_cast(const u8*, ": x: y");
    env.virt.count = 2;
    env.virt.epoch = 3;
    static_cast(void, layout_to_visual(&env, 0, 159000));
    u64 count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(count >= 30U);
    u64 newest = 0;
    for (u64 i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx.cache, i);
        newest = max_u64(newest, item.byte_in_line);
    }
    TEST_ASSERT(newest + 2U * 4096U + 64U > 159000U);
    fixture_destroy(&fx);
}

/** verify long-line wrap cache invalidation for edits before checkpoints. */
static void test_long_wrap_before(void) {
    run_long_line_case(0, 0);
}

/** verify long-line wrap cache invalidation for edits inside checkpoints. */
static void test_long_wrap_inside(void) {
    run_long_line_case(0, 1);
}

/** verify long-line wrap cache retention for edits after checkpoints. */
static void test_long_wrap_after(void) {
    run_long_line_case(0, 2);
}

/** verify long-line wordwrap cache invalidation for edits before checkpoints. */
static void test_long_word_before(void) {
    run_long_line_case(1, 0);
}

/** verify long-line wordwrap cache invalidation for edits inside checkpoints. */
static void test_long_word_inside(void) {
    run_long_line_case(1, 1);
}

/** verify long-line wordwrap cache retention for edits after checkpoints. */
static void test_long_word_after(void) {
    run_long_line_case(1, 2);
}

/** verify long-line nowrap cache invalidation for edits before checkpoints. */
static void test_long_nowrap_before(void) {
    run_long_line_case(2, 0);
}

/** verify long-line nowrap cache invalidation for edits inside checkpoints. */
static void test_long_nowrap_inside(void) {
    run_long_line_case(2, 1);
}

/** verify long-line nowrap cache retention for edits after checkpoints. */
static void test_long_nowrap_after(void) {
    run_long_line_case(2, 2);
}

/** advance the deterministic lcg test generator and return high bits. */
static u32 rng_next(u32* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state >> 8;
}

/** append one randomly chosen text fragment including multibyte and invalid bytes. */
static void append_random_piece(ByteBuffer* out, u32* rng) {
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
    u32 count = static_cast(u32, sizeof(pieces) / sizeof(pieces[0]));
    const char* piece = pieces[rng_next(rng) % count];
    TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(piece)) == STATUS_OK);
}

/** verify sampled ascii byte offsets roundtrip through layout queries. */
static void check_line_consistency(const LayoutEnv* env, u64 line_len) {
    u64 rows = layout_visual_rows(env, 0);
    u64 step = max_u64(line_len / 16U, 1U);
    for (u64 from = 0; from < line_len; from += step) {
        u64 b = next_ascii(env->buf, from);
        if (b >= line_len) {
            break;
        }
        VisualPos p = layout_to_visual(env, 0, b);
        TEST_ASSERT(p.row < rows);
        TEST_ASSERT(layout_to_byte(env, 0, p.row, p.col) == b);
    }
}

/** apply one random replace edit and remap fx->cache in place. */
static void apply_random_edit(Fixture* fx, u32* rng, u64* line_len) {
    ByteBuffer* ins = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &ins) == STATUS_OK);
    u32 pieces = 1U + rng_next(rng) % 40U;
    for (u32 k = 0; k < pieces; k += 1U) {
        append_random_piece(ins, rng);
    }
    u64 pos = rng_next(rng) % (*line_len + 1U);
    u64 del = 0U;
    if (rng_next(rng) % 3U == 0U) {
        del = rng_next(rng) % 400U;
    }
    del = min_u64(del, *line_len - pos);
    TEST_ASSERT(buffer_begin_edit(fx->buf, slice_empty()) == STATUS_OK);
    BufferReplaceResult replaced = buffer_edit_replace(
        fx->buf, (BufferReplaceSpec){
                     .offset = pos,
                     .delete_length = del,
                     .text = byte_buffer_slice(ins),
                 }
    );
    TEST_ASSERT(replaced.status == STATUS_OK);
    u64 actual_del = replaced.actual_delete;
    ChangeSet* cs = nullptr;
    TEST_ASSERT(change_set_clone(test_allocator(), buffer_open_changes(fx->buf), &cs) == STATUS_OK);
    TEST_ASSERT(buffer_commit_edit(fx->buf, slice_empty(), nullptr) == STATUS_OK);
    layout_cache_on_changes(fx->cache, fx->buf, cs);
    change_set_destroy(cs);
    *line_len = *line_len - actual_del + byte_buffer_length(ins);
    byte_buffer_destroy(ins);
}

/** run randomized edit and cache-remap equivalence checks across two configs. */
static void run_random_remap(u32 seed, u32 first_iter) {
    static const u16 cols_list[8] = { 17, 80, 300, 23, 17, 700, 80, 40 };
    static const bool wrap_list[8] = { true, true, true, false, true, true, false, true };
    static const bool word_list[8] = { true, false, true, true, false, true, false, true };
    static const u8 tab_list[8] = { 8, 4, 4, 8, 4, 8, 4, 4 };
    u32 rng = seed;
    for (u32 iter = first_iter; iter < first_iter + 2U; iter += 1U) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
        u32 target = 4500U + rng_next(&rng) % 2000U;
        while (byte_buffer_length(text) < target) {
            append_random_piece(text, &rng);
        }
        u64 line_len = byte_buffer_length(text);
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\ntail\n")) == STATUS_OK);
        Fixture fx = { 0 };
        fixture_init(&fx, byte_buffer_slice(text));
        byte_buffer_destroy(text);
        fx.cfg.wrap = wrap_list[iter];
        fx.cfg.wordwrap = word_list[iter];
        fx.cfg.tabstop = tab_list[iter];
        LayoutEnv env = env_for(&fx, cols_list[iter]);
        check_line_consistency(&env, line_len);

        for (u32 round = 0; round < 2U; round += 1U) {
            apply_random_edit(&fx, &rng, &line_len);
            LayoutCache* fresh_cache = nullptr;
            TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
            LayoutEnv fresh = env;
            fresh.cache = fresh_cache;
            compare_envs(&env, &fresh, line_len);
            check_line_consistency(&env, line_len);
            layout_cache_destroy(fresh_cache);
        }
        fixture_destroy(&fx);
    }
}

/** run randomized remap suite a. */
static void test_randomized_remap_a(void) {
    run_random_remap(12345U, 0);
}

/** run randomized remap suite b. */
static void test_randomized_remap_b(void) {
    run_random_remap(777U, 2);
}

/** run randomized remap suite c. */
static void test_randomized_remap_c(void) {
    run_random_remap(31337U, 4);
}

/** run randomized remap suite d. */
static void test_randomized_remap_d(void) {
    run_random_remap(99U, 6);
}

typedef struct {
    u64 pos;
    u64 del;
    const char* ins;
} EditSpec;

/** apply edits in reverse order, clone the changeset into out, and remap cache. */
static void apply_edits_collect(Fixture* fx, const EditSpec* edits, u32 count, ChangeSet** out) {
    TEST_ASSERT(buffer_begin_edit(fx->buf, slice_empty()) == STATUS_OK);
    for (u32 i = count; i > 0; i -= 1U) {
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
    TEST_ASSERT(change_set_clone(test_allocator(), buffer_open_changes(fx->buf), out) == STATUS_OK);
    TEST_ASSERT(buffer_commit_edit(fx->buf, slice_empty(), nullptr) == STATUS_OK);
    layout_cache_on_changes(fx->cache, fx->buf, *out);
}

/** apply count edits, verify changeset size, and remap the layout cache. */
static void apply_edits_and_remap(Fixture* fx, const EditSpec* edits, u32 count) {
    ChangeSet* cs = nullptr;
    apply_edits_collect(fx, edits, count, &cs);
    TEST_ASSERT(change_set_count(cs) == count);
    change_set_destroy(cs);
}

/** assert two layout environments match on sampled positions of one line. */
static void compare_line_at(
    const LayoutEnv* first,
    const LayoutEnv* second,
    u64 start,
    u64 length
) {
    TEST_ASSERT(layout_visual_rows(first, start) == layout_visual_rows(second, start));
    u64 rows = layout_visual_rows(second, start);
    for (u64 k = 0; k < 12U; k += 1U) {
        u64 cand = next_ascii(first->buf, start + (length * k) / 12U);
        if (cand >= start + length) {
            continue;
        }
        VisualPos pa = layout_to_visual(first, start, cand);
        VisualPos pb = layout_to_visual(second, start, cand);
        TEST_ASSERT(pa.row == pb.row && pa.col == pb.col && pa.width == pb.width);
        TEST_ASSERT(layout_to_byte(first, start, pa.row, pa.col) == cand);
        u64 row = (rows * k) / 12U;
        TEST_ASSERT(layout_to_byte(first, start, row, 3) == layout_to_byte(second, start, row, 3));
    }
    VisualPos ea = layout_to_visual(first, start, start + length);
    VisualPos eb = layout_to_visual(second, start, start + length);
    TEST_ASSERT(ea.row == eb.row && ea.col == eb.col);
    TEST_ASSERT(ea.row + 1U == rows);
}

/** assert two layout environments agree on every line in the buffer. */
static void compare_all_lines(const LayoutEnv* first, const LayoutEnv* second) {
    u64 lines = buffer_line_count(first->buf);
    u64 total = buffer_total_bytes(first->buf);
    for (u64 idx = 0; idx < lines; idx += 1U) {
        u64 start = 0;
        TEST_ASSERT(buffer_line_start(first->buf, idx, &start) == STATUS_OK);
        u64 end = total;
        if (idx + 1U < lines) {
            TEST_ASSERT(buffer_line_start(first->buf, idx + 1U, &end) == STATUS_OK);
            end -= 1U;
        }
        compare_line_at(first, second, start, end - start);
    }
}

/** populate layout cache entries for every line in env->buf. */
static void warm_all_lines(const LayoutEnv* env) {
    u64 lines = buffer_line_count(env->buf);
    for (u64 idx = 0; idx < lines; idx += 1U) {
        u64 start = 0;
        TEST_ASSERT(buffer_line_start(env->buf, idx, &start) == STATUS_OK);
        static_cast(void, layout_visual_rows(env, start));
    }
}

/** append reps copies of unit to out. */
static void append_repeated(ByteBuffer* out, const char* unit, u32 reps) {
    ByteSlice slice = slice_from_cstr(unit);
    for (u32 i = 0; i < reps; i += 1U) {
        TEST_ASSERT(byte_buffer_append(out, slice) == STATUS_OK);
    }
}

constexpr u64 LONG_UNIT_BYTES = 9;
constexpr u32 LONG_UNIT_REPS = 1500;
constexpr u64 LONG_LINE_BYTES = LONG_UNIT_BYTES * LONG_UNIT_REPS;

/** initialize a fixture containing two long lines framed by head, mid, and tail. */
static void fixture_init_long_lines(
    Fixture* fx,
    const char* head,
    const char* mid,
    const char* tail
) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    const char* unit = "word \xE6\x97\xA5\t";
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(head)) == STATUS_OK);
    append_repeated(text, unit, LONG_UNIT_REPS);
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(mid)) == STATUS_OK);
    append_repeated(text, unit, LONG_UNIT_REPS);
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(tail)) == STATUS_OK);
    fixture_init(fx, byte_buffer_slice(text));
    byte_buffer_destroy(text);
}

/** verify cache remapping across multi-edit line merges and splits. */
static void run_multi_change_case(bool wordwrap, u32 scenario) {
    Fixture fx = { 0 };
    fixture_init_long_lines(&fx, "head line zero\n", "\nmiddle\n", "\ntail end\n");
    fx.cfg.wordwrap = wordwrap;
    LayoutEnv env = env_for(&fx, 37);
    warm_all_lines(&env);
    u64 long1 = 15;
    u64 mid = long1 + LONG_LINE_BYTES + 1U;
    u64 long2 = mid + 7U;
    u64 tail = long2 + LONG_LINE_BYTES + 1U;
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
        u64 count = layout_test_checkpoint_count(fx.cache);
        bool saw_long1 = false;
        for (u64 i = 0; i < count; i += 1U) {
            LayoutTestCheckpoint item = layout_test_checkpoint_at(fx.cache, i);
            saw_long1 = saw_long1 || item.line_start == long1 + 1U;
        }
        TEST_ASSERT(saw_long1);
    }

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    compare_all_lines(&env, &fresh);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
}

/** verify multi-edit merge and split remapping without wordwrap. */
static void test_multi_merge_plain(void) {
    run_multi_change_case(false, 0);
}

/** verify multi-edit merge and split remapping with wordwrap. */
static void test_multi_merge_word(void) {
    run_multi_change_case(true, 0);
}

/** verify multi-edit remapping retains earlier long-line checkpoints without wordwrap. */
static void test_multi_retain_plain(void) {
    run_multi_change_case(false, 1);
}

/** verify multi-edit remapping retains earlier long-line checkpoints with wordwrap. */
static void test_multi_retain_word(void) {
    run_multi_change_case(true, 1);
}

/** verify cached checkpoints shift accurately after edits before cached lines. */
static void test_cache_ckpt_shifted(void) {
    Fixture fx = { 0 };
    fixture_init_long_lines(&fx, "head\n", "\n", "\ntail\n");
    LayoutEnv env = env_for(&fx, 40);
    warm_all_lines(&env);
    u64 before_count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(before_count >= 6U && before_count <= 64U);
    LayoutTestCheckpoint before[64] = { 0 };
    TEST_ASSERT(layout_test_checkpoints_copy(fx.cache, before, 64U) == before_count);
    TEST_ASSERT(before[0].line_start == 5U);

    const EditSpec head_edit[] = { { 2, 0, "XYZ" } };
    apply_edits_and_remap(&fx, head_edit, 1);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == before_count);
    for (u64 i = 0; i < before_count; i += 1U) {
        LayoutTestCheckpoint after = layout_test_checkpoint_at(fx.cache, i);
        TEST_ASSERT(after.line_start == before[i].line_start + 3U);
        TEST_ASSERT(after.byte_in_line == before[i].byte_in_line);
        TEST_ASSERT(after.visual_row == before[i].visual_row);
        TEST_ASSERT(after.visual_col == before[i].visual_col);
    }

    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    u64 kept_len = layout_test_checkpoint_count(fx.cache);
    compare_all_lines(&env, &fresh);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) >= kept_len);
    layout_cache_destroy(fresh_cache);

    u64 long2 = 8U + LONG_LINE_BYTES + 1U;
    u64 pivot = 6000;
    const EditSpec second_edit[] = { { long2 + pivot, 1, "" } };
    before_count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(layout_test_checkpoints_copy(fx.cache, before, 64U) == before_count);
    apply_edits_and_remap(&fx, second_edit, 1);
    u64 after_count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(after_count < before_count);
    u64 long1_kept = 0;
    u64 long2_kept = 0;
    for (u64 i = 0; i < after_count; i += 1U) {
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

constexpr u64 RETAIN_REPS = 480;
constexpr u64 RETAIN_LINE = LONG_UNIT_BYTES * RETAIN_REPS;
constexpr u64 RETAIN_COLS = 40;
constexpr u64 SNAP_CAP = 256;

/** append one retained-line pattern block to out. */
static void append_retain_line(ByteBuffer* out) {
    append_repeated(out, "word \xE6\x97\xA5\t", static_cast(u32, RETAIN_REPS));
}

/** initialize a fixture built from count parts, expanding "@" to a retain line. */
static void retain_fixture(Fixture* fx, const char* const* parts, u32 count) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < count; i += 1U) {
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

/** copy all checkpoints from fx->cache into out and return the count. */
static u64 snapshot_cache(const Fixture* fx, LayoutTestCheckpoint* out) {
    u64 count = layout_test_checkpoint_count(fx->cache);
    TEST_ASSERT(count <= SNAP_CAP);
    return layout_test_checkpoints_copy(fx->cache, out, SNAP_CAP);
}

/** count how many cached checkpoints belong to line_start. */
static u64 count_for_line(const Fixture* fx, u64 line_start) {
    u64 count = layout_test_checkpoint_count(fx->cache);
    u64 found = 0;
    for (u64 i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx->cache, i);
        if (item.line_start == line_start) {
            found += 1U;
        }
    }
    return found;
}

/** return true when two checkpoint structs hold identical coordinates. */
static bool checkpoint_eq(LayoutTestCheckpoint first, LayoutTestCheckpoint second) {
    if (first.line_start != second.line_start) {
        return false;
    }
    if (first.byte_in_line != second.byte_in_line) {
        return false;
    }
    if (first.visual_row != second.visual_row) {
        return false;
    }
    return first.visual_col == second.visual_col;
}

/** return true when fx->cache contains an entry matching want. */
static bool has_checkpoint(const Fixture* fx, LayoutTestCheckpoint want) {
    u64 count = layout_test_checkpoint_count(fx->cache);
    for (u64 i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx->cache, i);
        if (checkpoint_eq(item, want)) {
            return true;
        }
    }
    return false;
}

/** verify every cached checkpoint matches a fresh uncached layout computation. */
static void check_cache_sound(Fixture* fx, u16 cols) {
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env_for(fx, cols);
    fresh.cache = fresh_cache;
    u64 count = layout_test_checkpoint_count(fx->cache);
    for (u64 i = 0; i < count; i += 1U) {
        LayoutTestCheckpoint item = layout_test_checkpoint_at(fx->cache, i);
        u64 idx = 0;
        u64 begin = 0;
        TEST_ASSERT(buffer_line_at(fx->buf, item.line_start, &idx, &begin) == STATUS_OK);
        TEST_ASSERT(begin == item.line_start);
        VisualPos p =
            layout_to_visual(&fresh, item.line_start, item.line_start + item.byte_in_line);
        TEST_ASSERT(p.row == item.visual_row && p.col == item.visual_col);
    }
    layout_cache_destroy(fresh_cache);
}

/** compare row counts, line ends, and mid-row lookups against a fresh cache. */
static void compare_lines_quick(Fixture* fx, u16 cols) {
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv env = env_for(fx, cols);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    u64 lines = buffer_line_count(fx->buf);
    for (u64 idx = 0; idx < lines; idx += 1U) {
        u64 start = 0;
        u64 end = 0;
        TEST_ASSERT(buffer_line_range(fx->buf, idx, &start, &end) == STATUS_OK);
        u64 rows = layout_visual_rows(&env, start);
        TEST_ASSERT(rows == layout_visual_rows(&fresh, start));
        VisualPos a = layout_to_visual(&env, start, end);
        VisualPos b = layout_to_visual(&fresh, start, end);
        TEST_ASSERT(a.row == b.row && a.col == b.col);
        u64 mid = layout_to_byte(&env, start, a.row / 2U, 3);
        TEST_ASSERT(mid == layout_to_byte(&fresh, start, a.row / 2U, 3));
    }
    layout_cache_destroy(fresh_cache);
}

/** verify cached layout matches a fresh cache across all buffer lines. */
static void check_equals_fresh(Fixture* fx) {
    check_cache_sound(fx, u16_from_u64(RETAIN_COLS));
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv env = env_for(fx, u16_from_u64(RETAIN_COLS));
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    compare_all_lines(&env, &fresh);
    layout_cache_destroy(fresh_cache);
}

/** verify edits outside two cached lines retain and shift both entries. */
static void test_cache_retain_mid(void) {
    const char* parts[] = { "a\n", "@", "\nmid\n", "@", "\nend\n" };
    Fixture fx = { 0 };
    retain_fixture(&fx, parts, 5);
    LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
    u64 n = snapshot_cache(&fx, before);
    u64 first = 2;
    u64 second = first + RETAIN_LINE + 5U;
    u64 end = second + RETAIN_LINE + 1U;
    TEST_ASSERT(n == 2U);
    TEST_ASSERT(before[0].line_start == first && before[1].line_start == second);

    const EditSpec edits[] = { { 1, 0, "XY" }, { end + 1U, 1, "" } };
    apply_edits_and_remap(&fx, edits, 2);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == 2U);
    for (u64 i = 0; i < n; i += 1U) {
        LayoutTestCheckpoint want = before[i];
        want.line_start += 2U;
        TEST_ASSERT(has_checkpoint(&fx, want));
    }
    check_equals_fresh(&fx);
    fixture_destroy(&fx);
}

/** verify inserting a newline at line end retains adjacent cached lines. */
static void test_cache_retain_lf(void) {
    const char* parts[] = { "@", "\n", "@", "\n" };
    Fixture fx = { 0 };
    retain_fixture(&fx, parts, 4);
    LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
    u64 n = snapshot_cache(&fx, before);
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
    u64 pos;
    u64 del;
    const char* ins;
    bool keep[3];
} BoundaryCase;

constexpr u64 LINE_B = RETAIN_LINE + 1U;
constexpr u64 LINE_B_END = LINE_B + RETAIN_LINE;
constexpr u64 LINE_C = LINE_B_END + 1U;

/** execute one boundary edit retention test case. */
static void run_boundary_case(const BoundaryCase* bc, bool trailing_lf) {
    const char* tail = "";
    if (trailing_lf) {
        tail = "\n";
    }
    const char* parts[] = { "@", "\n", "@", "\n", "@", tail };
    Fixture fx = { 0 };
    retain_fixture(&fx, parts, 6);
    LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
    u64 n = snapshot_cache(&fx, before);
    TEST_ASSERT(n == 3U);
    const u64 starts[3] = { 0, LINE_B, LINE_C };
    EditSpec edit = { bc->pos, bc->del, bc->ins };
    apply_edits_and_remap(&fx, &edit, 1);
    u64 ins_len = static_cast(u64, strlen(bc->ins));
    for (u32 i = 0; i < 3U; i += 1U) {
        bool before_edit = bc->pos + bc->del <= starts[i];
        u64 shifted = starts[i];
        if (before_edit) {
            shifted = starts[i] + ins_len - bc->del;
        }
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

/** verify cache retention across inserts at line start and before newline. */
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
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i += 1U) {
        run_boundary_case(&cases[i], true);
    }
}

/** verify cache retention for inserts after newline and boundary deletes. */
static void test_cache_boundary_del(void) {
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
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i += 1U) {
        run_boundary_case(&cases[i], true);
    }
}

/** verify cache retention for appends at the end of a file without trailing lf. */
static void test_cache_last_line(void) {
    const BoundaryCase cases[] = {
        { "append LF at end", LINE_C + RETAIN_LINE, 0, "\n", { true, true, true } },
        { "append text at end", LINE_C + RETAIN_LINE, 0, "x", { true, true, false } },
        { "append LF then text at end", LINE_C + RETAIN_LINE, 0, "\nx", { true, true, true } },
        { "append text then LF at end", LINE_C + RETAIN_LINE, 0, "x\n", { true, true, false } },
    };
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i += 1U) {
        run_boundary_case(&cases[i], false);
    }
}

/** return the byte offset of the newline terminating the line at start. */
static u64 text_line_end(const ByteBuffer* text, u64 start) {
    const u8* bytes = byte_buffer_data(text);
    u64 len = byte_buffer_length(text);
    u64 end = start;
    while (end < len && bytes[end] != '\n') {
        end += 1U;
    }
    return end;
}

/** determine whether the line beginning at start was untouched by count edits. */
static bool oracle_untouched(
    const ByteBuffer* old_text,
    const ByteBuffer* new_text,
    const Change* edits,
    u64 count,
    u64 start
) {
    u64 old_len = byte_buffer_length(old_text);
    u64 new_len = byte_buffer_length(new_text);
    u64 end = text_line_end(old_text, start);
    u64 extent_end = end;
    if (end < old_len) {
        extent_end = end + 1U;
    }
    u64 shifted = start;
    for (u64 i = 0; i < count; i += 1U) {
        const Change* e = &edits[i];
        if (e->deleted_len > 0) {
            if (e->pos < extent_end && e->pos + e->deleted_len > start) {
                return false;
            }
        }
        if (e->deleted_len == 0) {
            if (e->pos > start && e->pos < end) {
                return false;
            }
        }
        if (e->pos + e->deleted_len <= start) {
            shifted = shifted + e->inserted_len - e->deleted_len;
        }
    }
    const u8* bytes = byte_buffer_data(new_text);
    if (shifted > 0 && bytes[shifted - 1U] != '\n') {
        return false;
    }
    u64 new_end = shifted + (end - start);
    if (new_end == new_len) {
        return true;
    }
    return new_end < new_len && bytes[new_end] == '\n';
}

/** read the entire contents of buffer into out. */
static void read_all(const Buffer* buffer, ByteBuffer* out) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(buffer, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/** build a mix of long repeatable lines and short random lines in text. */
static void build_random_lines(ByteBuffer* text, u32* rng) {
    u32 lines = 5U + rng_next(rng) % 4U;
    for (u32 i = 0; i < lines; i += 1U) {
        if (rng_next(rng) % 2U == 0U) {
            append_repeated(text, "word \xE6\x97\xA5\t", 470U + rng_next(rng) % 20U);
        } else {
            u32 len = rng_next(rng) % 12U;
            for (u32 k = 0; k < len; k += 1U) {
                append_random_piece(text, rng);
            }
        }
        if (i + 1U < lines || rng_next(rng) % 2U == 0U) {
            TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\n")) == STATUS_OK);
        }
    }
}

/** pick a sorted, non-overlapping batch of random edits within text. */
static u32 build_random_edits(const ByteBuffer* text, u32* rng, EditSpec* edits, u32 capacity) {
    static const char* const inserts[] = { "", "x", "\n", "x\n", "\n\n", "\nx", "ab" };
    const u8* bytes = byte_buffer_data(text);
    u64 text_len = byte_buffer_length(text);
    u64 picks[4] = { 0 };
    u32 want = 1U + rng_next(rng) % capacity;
    for (u32 i = 0; i < want; i += 1U) {
        u64 anchor = rng_next(rng) % (text_len + 1U);
        u64 line_end = text_line_end(text, anchor);
        u32 mode = rng_next(rng) % 5U;
        u64 line_start = anchor;
        while (line_start > 0 && bytes[line_start - 1U] != '\n') {
            line_start -= 1U;
        }
        if (mode == 0U) {
            picks[i] = line_start;
        } else if (mode == 1U) {
            picks[i] = line_end;
        } else if (mode == 2U) {
            picks[i] = min_u64(line_end + 1U, text_len);
        } else {
            picks[i] = anchor;
        }
    }
    for (u32 i = 1; i < want; i += 1U) {
        for (u32 j = i; j > 0 && picks[j - 1U] > picks[j]; j -= 1U) {
            u64 tmp = picks[j];
            picks[j] = picks[j - 1U];
            picks[j - 1U] = tmp;
        }
    }
    u32 count = 0;
    u64 floor = 0;
    for (u32 i = 0; i < want; i += 1U) {
        u64 del = 0U;
        if (rng_next(rng) % 3U == 0U) {
            del = 1U + rng_next(rng) % 3U;
        }
        del = min_u64(del, text_len - picks[i]);
        const char* ins = inserts[rng_next(rng) % (sizeof(inserts) / sizeof(inserts[0]))];
        bool fresh = count == 0 || picks[i] > floor;
        bool non_empty = del > 0 || ins[0] != 0;
        if (fresh && non_empty) {
            edits[count] = (EditSpec){ picks[i], del, ins };
            floor = picks[i] + del;
            count += 1U;
        }
    }
    return count;
}

/** run randomized multi-edit checkpoint retention checks against the oracle. */
static void run_random_retention(u32 seed, u32 iterations) {
    static const u16 cols_list[4] = { 40, 23, 40, 40 };
    u32 rng = seed;
    u32 retained_checks = 0;
    for (u32 iter = 0; iter < iterations; iter += 1U) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
        build_random_lines(text, &rng);
        Fixture fx = { 0 };
        fixture_init(&fx, byte_buffer_slice(text));
        fx.cfg.wrap = iter % 4U != 3U;
        fx.cfg.wordwrap = iter % 2U == 1U;
        LayoutEnv env = env_for(&fx, cols_list[iter % 4U]);
        warm_all_lines(&env);
        LayoutTestCheckpoint before[SNAP_CAP] = { 0 };
        u64 n = snapshot_cache(&fx, before);

        EditSpec edits[4] = { 0 };
        u32 count = build_random_edits(text, &rng, edits, 4);
        ChangeSet* cs = nullptr;
        if (count > 0) {
            apply_edits_collect(&fx, edits, count, &cs);
        } else {
            TEST_ASSERT(change_set_create(test_allocator(), &cs) == STATUS_OK);
        }
        const Change* actual = change_set_items(cs);
        u64 actual_count = change_set_count(cs);
        ByteBuffer* after_text = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &after_text) == STATUS_OK);
        read_all(fx.buf, after_text);

        for (u64 i = 0; i < n; i += 1U) {
            u64 at = before[i].line_start;
            if (actual_count == 0) {
                continue;
            }
            if (!oracle_untouched(text, after_text, actual, actual_count, at)) {
                continue;
            }
            LayoutTestCheckpoint want = before[i];
            for (u64 k = 0; k < actual_count; k += 1U) {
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

/** run randomized retention suite a. */
static void test_cache_rand_a(void) {
    run_random_retention(4242U, 8);
}

/** run randomized retention suite b. */
static void test_cache_rand_b(void) {
    run_random_retention(8675309U, 8);
}

/** run randomized retention suite c. */
static void test_cache_rand_c(void) {
    run_random_retention(271828U, 8);
}

/** verify cache invalidation on config key changes and nowrap caching. */
static void test_cache_key_nowrap(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < 10000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("ab\t")) == STATUS_OK);
    }
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 20);
    VisualPos p = layout_to_visual(&env, 0, 30000);
    TEST_ASSERT(p.col == 10000U * 4U);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) > 0);
    TEST_ASSERT(layout_to_byte(&env, 0, 0, 20000) == 15000);
    fx.cfg.tabstop = 8;
    env = env_for(&fx, 20);
    p = layout_to_visual(&env, 0, 30000);
    TEST_ASSERT(p.col == 10000U * 8U);
    fx.cfg.wrap = true;
    env = env_for(&fx, 20);
    p = layout_to_visual(&env, 0, 30000);
    u64 rows = layout_visual_rows(&env, 0);
    LayoutCache* fresh_cache = nullptr;
    TEST_ASSERT(layout_cache_create(test_allocator(), &fresh_cache) == STATUS_OK);
    LayoutEnv fresh = env;
    fresh.cache = fresh_cache;
    VisualPos q = layout_to_visual(&fresh, 0, 30000);
    TEST_ASSERT(p.row == q.row && p.col == q.col);
    TEST_ASSERT(rows == layout_visual_rows(&fresh, 0));
    layout_cache_invalidate_all(fx.cache);
    TEST_ASSERT(layout_test_checkpoint_count(fx.cache) == 0);
    p = layout_to_visual(&env, 0, 30000);
    TEST_ASSERT(p.row == q.row && p.col == q.col);
    layout_cache_destroy(fresh_cache);
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

/** verify vertical cursor reveal across short single-row lines. */
static void test_ensure_visible_lines(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < 100U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("line\n")) == STATUS_OK);
    }
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    LayoutEnv env = env_for(&fx, 20);
    ScrollAnchor anchor = { 0 };
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 5U * 9U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 5U * 10U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5 && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 5U * 50U + 2U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 41U);
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 5U * 45U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 41U);
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 5U * 20U) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 20U && anchor.top_visual_row == 0);
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 0) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0);
    TEST_ASSERT(layout_reveal_cursor(&env, 10, &anchor, 500) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 5U * 91U);
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

/** verify vertical cursor reveal and rendering within a long wrapped line. */
static void test_reveal_wrapped_line(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < 1000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("x")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\nnext\n")) == STATUS_OK);
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    LayoutEnv env = env_for(&fx, 10);
    TEST_ASSERT(layout_visual_rows(&env, 0) == 100);
    ScrollAnchor anchor = { 0 };
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 500) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 46);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 480) == STATUS_OK);
    TEST_ASSERT(anchor.top_visual_row == 46);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 100) == STATUS_OK);
    TEST_ASSERT(anchor.top_visual_row == 10);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 999) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 95);
    TEST_ASSERT(layout_reveal_cursor(&env, 5, &anchor, 1001 + 2) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == 0 && anchor.top_visual_row == 96);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 5, 10, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 10, .h = 5 };
    RenderCursor rc = { 0 };
    anchor = (ScrollAnchor){ .top_line_byte = 0, .top_visual_row = 46 };
    TEST_ASSERT(
        layout_render_view(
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

/** verify wordwrap roundtrip mapping with wide glyphs, zwj emoji, and tabs. */
static void test_wordwrap_wide_tabs(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab " FAMILY "\xE6\x97\xA5 x\ty");
    fx.cfg.wordwrap = true;
    LayoutEnv env = env_for(&fx, 4);
    VisualPos p = layout_to_visual(&env, 0, 3);
    TEST_ASSERT(p.row == 1 && p.col == 0 && p.width == 2);
    p = layout_to_visual(&env, 0, 3 + FAMILY_LEN);
    TEST_ASSERT(p.row == 1 && p.col == 2 && p.width == 2);
    p = layout_to_visual(&env, 0, 6 + FAMILY_LEN);
    TEST_ASSERT(p.row == 2 && p.col == 0);
    u64 total = buffer_total_bytes(fx.buf);
    u64 rows = layout_visual_rows(&env, 0);
    for (u64 b = 0; b <= total; b += 1U) {
        u8 c = 0;
        if (b < total) {
            TEST_ASSERT(buffer_read(fx.buf, b, 1, &c) == STATUS_OK);
        }
        if (c >= 0x80U) {
            continue;
        }
        p = layout_to_visual(&env, 0, b);
        TEST_ASSERT(p.row < rows);
        TEST_ASSERT(layout_to_byte(&env, 0, p.row, p.col) == b);
    }
    fixture_destroy(&fx);
}

/** verify right-edge wide-glyph clipping when horizontal wrap is off. */
static void test_render_right_clip(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab\xE6\x97\xA5z");
    fx.cfg.wrap = false;
    LayoutEnv env = env_for(&fx, 3);
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 3, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 3, .h = 1 };
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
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

/** verify relative line numbers and disabled gutter rendering. */
static void check_relative_gutter(Fixture* fx, CellGrid* grid, ViewRect rect) {
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    fx->cfg.relative_line_numbers = true;
    LayoutEnv env = layout_env_make(fx->cache, fx->buf, &fx->cfg, rect);
    TEST_ASSERT(
        layout_render_view(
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
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 4 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 1, 7, "t"));
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 7);

    fx->cfg.show_line_numbers = false;
    env = layout_env_make(fx->cache, fx->buf, &fx->cfg, rect);
    anchor = (ScrollAnchor){ 0 };
    TEST_ASSERT(
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 3 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_is_str(grid, 1, 3, "o"));
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 6);
}

/** verify absolute and relative line-number gutter rendering and cursor placement. */
static void test_render_gutter(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(
        &fx, "one\ntwo\tx\n\xE6\x97\xA5"
             "b\nlast"
    );
    fx.cfg.show_line_numbers = true;
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 8, 30, &grid) == STATUS_OK);
    ViewRect rect = { .x = 3, .y = 1, .w = 20, .h = 6 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    TEST_ASSERT(layout_gutter_width(fx.buf, &fx.cfg, 20) == 4);
    TEST_ASSERT(env.text_cols == 16);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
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

    check_relative_gutter(&fx, grid, rect);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

/** return true when the cell background at row and column matches background. */
static bool cell_bg_is(const CellGrid* grid, u16 row, u16 column, CellColor background) {
    return color_eq(cell_grid_at(grid, row, column)->bg, background);
}

/** verify rendering of styled byte spans including empty lines and trailing edges. */
static void test_render_styled_spans(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "ab\tc\n\nz");
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 4, 12, &grid) == STATUS_OK);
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
        layout_render_view(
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
        layout_render_view(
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

/** verify cursor placement on wrapped line tails and end of buffer. */
static void test_render_wrapped_end(void) {
    Fixture fx = { 0 };
    fixture_init_cstr(&fx, "abcdefghij\nz");
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 4, 4, &grid) == STATUS_OK);
    ViewRect rect = { .x = 0, .y = 0, .w = 4, .h = 4 };
    LayoutEnv env = layout_env_make(fx.cache, fx.buf, &fx.cfg, rect);
    ScrollAnchor anchor = { 0 };
    RenderCursor rc = { 0 };
    TEST_ASSERT(
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 9 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(rc.visible && rc.row == 2 && rc.col == 1);
    TEST_ASSERT(cell_is_str(grid, 2, 1, "j"));
    TEST_ASSERT(cell_is_str(grid, 3, 0, "z"));
    TEST_ASSERT(
        layout_render_view(
            &env, grid, &(LayoutRenderSpec){ .rect = rect, .anchor = &anchor, .cursor_byte = 12 },
            &rc
        )
        == STATUS_OK
    );
    TEST_ASSERT(rc.visible && rc.row == 3 && rc.col == 1);
    cell_grid_destroy(grid);
    fixture_destroy(&fx);
}

static constexpr u64 SPAN_LINE_BYTES = 5000U;
static constexpr u64 SPAN_LINES = 300U;

/** verify that revealing a far cursor lays out no line outside either viewport. */
static void test_reveal_bounded(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u64 line = 0; line < SPAN_LINES; line += 1U) {
        for (u64 index = 0; index < SPAN_LINE_BYTES; index += 1U) {
            TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("x")) == STATUS_OK);
        }
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\n")) == STATUS_OK);
    }
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    LayoutEnv env = env_for(&fx, 80);
    u64 stride = SPAN_LINE_BYTES + 1U;
    ScrollAnchor anchor = { 0 };
    u64 cursor = (SPAN_LINES - 1U) * stride;
    TEST_ASSERT(layout_reveal_cursor(&env, 100, &anchor, cursor) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == (SPAN_LINES - 3U) * stride);
    TEST_ASSERT(anchor.top_visual_row == 27U);

    u64 count = layout_test_checkpoint_count(fx.cache);
    TEST_ASSERT(count > 0U);
    for (u64 index = 0; index < count; index += 1U) {
        u64 line = layout_test_checkpoint_at(fx.cache, index).line_start / stride;
        TEST_ASSERT(line < 2U || line >= SPAN_LINES - 3U);
    }
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

static constexpr u64 PARITY_LINES = 16U;

typedef struct {
    u64 start[PARITY_LINES];
    u64 end[PARITY_LINES];
    u64 first_row[PARITY_LINES + 1U];
    u64 total;
} RowMap;

typedef struct {
    u64 line;
    u64 byte;
} CursorSpot;

static const char LONG_LINE[] =
    "a long wrapped line with many words that keeps going well past several rows of the view "
    "and then continues further still so that anchors can sit deep inside of it";

/**
 * append the parity document: empty, short, exact-width, wrapped, tabbed, and wide lines.
 *
 * @param text empty buffer receiving the document
 */
static void parity_text(ByteBuffer* text) {
    static const char* const LINES[PARITY_LINES] = {
        "",
        "abc",
        "one two three four five six seven eight nine ten eleven twelve",
        "",
        "123456789",
        "1234567890",
        "12345678901",
        "\tx\t\ty\tz",
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",
        "a",
        "b",
        "c",
        LONG_LINE,
        "d",
        "",
        "last",
    };
    for (u64 line = 0; line < PARITY_LINES; line += 1U) {
        if (line > 0U) {
            TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\n")) == STATUS_OK);
        }
        TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(LINES[line])) == STATUS_OK);
    }
}

/**
 * record line bounds and the flat visual row at which each logical line begins.
 *
 * @param map map to fill
 * @param env layout environment of the parity document
 * @param text document bytes
 */
static void row_map_init(RowMap* map, const LayoutEnv* env, ByteSlice text) {
    u64 line = 0U;
    map->total = text.len;
    map->start[0] = 0U;
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] != '\n') {
            continue;
        }
        map->end[line] = index;
        line += 1U;
        map->start[line] = index + 1U;
    }
    map->end[line] = text.len;
    TEST_ASSERT(line + 1U == PARITY_LINES);
    map->first_row[0] = 0U;
    for (u64 index = 0; index < PARITY_LINES; index += 1U) {
        u64 rows = layout_visual_rows(env, map->start[index]);
        map->first_row[index + 1U] = map->first_row[index] + rows;
    }
}

/**
 * return the logical line holding byte, clamping past the end to the last line.
 *
 * @param map line bounds and flat rows of the document
 * @param byte offset to locate
 * @return zero-based line index
 */
static u64 row_map_line(const RowMap* map, u64 byte) {
    u64 line = 0U;
    while (line + 1U < PARITY_LINES && map->start[line + 1U] <= byte) {
        line += 1U;
    }
    return line;
}

/**
 * place the anchor at a flat visual row of the document.
 *
 * @param map line bounds and flat rows of the document
 * @param row flat visual row below the document total
 * @param anchor anchor updated in place
 */
static void anchor_at_row(const RowMap* map, u64 row, ScrollAnchor* anchor) {
    u64 line = 0U;
    while (map->first_row[line + 1U] <= row) {
        line += 1U;
    }
    anchor->top_line_byte = map->start[line];
    anchor->top_visual_row = row - map->first_row[line];
}

/**
 * compute the expected wrapped anchor by treating the document as one flat list of rows.
 *
 * @param env layout environment of the parity document
 * @param map line bounds and flat rows of the document
 * @param view_rows viewport height in rows
 * @param anchor scroll anchor before the reveal
 * @param cursor clamped cursor byte and its logical line
 * @return expected anchor after the reveal
 */
static ScrollAnchor expect_wrapped(
    const LayoutEnv* env,
    const RowMap* map,
    u16 view_rows,
    ScrollAnchor anchor,
    CursorSpot cursor
) {
    u64 top_line = row_map_line(map, anchor.top_line_byte);
    u64 top_rows = map->first_row[top_line + 1U] - map->first_row[top_line];
    u64 top = map->first_row[top_line] + min_u64(anchor.top_visual_row, top_rows - 1U);
    VisualPos pos = layout_to_visual(env, map->start[cursor.line], cursor.byte);
    u64 row = map->first_row[cursor.line] + pos.row;
    ScrollAnchor expected = anchor;
    expected.horiz_col = 0U;
    if (row < top) {
        anchor_at_row(map, row, &expected);
    } else if (row - top >= view_rows) {
        anchor_at_row(map, row - (view_rows - 1U), &expected);
    } else {
        anchor_at_row(map, top, &expected);
    }
    return expected;
}

/**
 * compute the expected unwrapped anchor, including the horizontal scroll column.
 *
 * @param env layout environment of the parity document
 * @param map line bounds and flat rows of the document
 * @param view_rows viewport height in rows
 * @param anchor scroll anchor before the reveal
 * @param cursor clamped cursor byte and its logical line
 * @return expected anchor after the reveal
 */
static ScrollAnchor expect_unwrapped(
    const LayoutEnv* env,
    const RowMap* map,
    u16 view_rows,
    ScrollAnchor anchor,
    CursorSpot cursor
) {
    u64 top = row_map_line(map, anchor.top_line_byte);
    VisualPos pos = layout_to_visual(env, map->start[cursor.line], cursor.byte);
    u64 cell = max_u64(pos.width, 1U);
    ScrollAnchor expected = anchor;
    if (pos.col < anchor.horiz_col) {
        expected.horiz_col = pos.col;
    } else if (pos.col + cell > anchor.horiz_col + env->text_cols) {
        expected.horiz_col = pos.col + cell - env->text_cols;
    }
    if (cursor.line < top) {
        top = cursor.line;
    } else if (cursor.line - top >= view_rows) {
        top = cursor.line - (view_rows - 1U);
    }
    expected.top_line_byte = map->start[top];
    expected.top_visual_row = 0U;
    return expected;
}

/**
 * compare one reveal against the oracle for the active wrap mode.
 *
 * @param env layout environment of the parity document
 * @param map line bounds and flat rows of the document
 * @param view_rows viewport height in rows
 * @param anchor scroll anchor before the reveal
 * @param cursor_byte raw cursor offset, possibly past the end
 */
static void check_reveal(
    const LayoutEnv* env,
    const RowMap* map,
    u16 view_rows,
    ScrollAnchor anchor,
    u64 cursor_byte
) {
    u64 byte = min_u64(cursor_byte, map->total);
    CursorSpot cursor = { .line = row_map_line(map, byte), .byte = byte };
    ScrollAnchor expected = { 0 };
    if (env->cfg.wrap) {
        expected = expect_wrapped(env, map, view_rows, anchor, cursor);
    } else {
        expected = expect_unwrapped(env, map, view_rows, anchor, cursor);
    }
    TEST_ASSERT(layout_reveal_cursor(env, view_rows, &anchor, cursor_byte) == STATUS_OK);
    TEST_ASSERT(anchor.top_line_byte == expected.top_line_byte);
    TEST_ASSERT(anchor.top_visual_row == expected.top_visual_row);
    TEST_ASSERT(anchor.horiz_col == expected.horiz_col);
}

/**
 * sweep cursor positions on every line for one starting anchor and view height.
 *
 * @param env layout environment of the parity document
 * @param map line bounds and flat rows of the document
 * @param view_rows viewport height in rows
 * @param anchor scroll anchor before the reveal
 */
static void check_cursor_sweep(
    const LayoutEnv* env,
    const RowMap* map,
    u16 view_rows,
    ScrollAnchor anchor
) {
    for (u64 line = 0; line < PARITY_LINES; line += 1U) {
        u64 start = map->start[line];
        u64 end = map->end[line];
        u64 spots[] = { start, start + (end - start) / 3U, start + (end - start) / 2U, end };
        for (u64 index = 0; index < sizeof(spots) / sizeof(spots[0]); index += 1U) {
            u64 byte =
                text_source_snap_floor(buffer_text_source(env->buf), byte_offset(spots[index])).raw;
            check_reveal(env, map, view_rows, anchor, byte);
        }
    }
    check_reveal(env, map, view_rows, anchor, map->total + 7U);
}

/**
 * sweep view heights and anchors, including rows deep inside and past wrapped lines.
 *
 * @param env layout environment of the parity document
 * @param map line bounds and flat rows of the document
 */
static void check_anchor_sweep(const LayoutEnv* env, const RowMap* map) {
    static const u16 VIEWS[] = { 1U, 2U, 3U, 7U, 24U, 200U };
    static const u64 ROWS[] = { 0U, 1U, 5U, 1000U };
    for (u64 view = 0; view < sizeof(VIEWS) / sizeof(VIEWS[0]); view += 1U) {
        for (u64 line = 0; line < PARITY_LINES; line += 1U) {
            for (u64 row = 0; row < sizeof(ROWS) / sizeof(ROWS[0]); row += 1U) {
                ScrollAnchor anchor = {
                    .top_line_byte = map->start[line] + (map->end[line] - map->start[line]) % 2U,
                    .top_visual_row = ROWS[row],
                    .horiz_col = row * 3U,
                };
                check_cursor_sweep(env, map, VIEWS[view], anchor);
            }
        }
    }
}

/** verify reveal results match a flat-row oracle across wrap settings and widths. */
static void test_reveal_parity(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    parity_text(text);
    Fixture fx = { 0 };
    fixture_init(&fx, byte_buffer_slice(text));
    static const u16 WIDTHS[] = { 10U, 33U };
    static const bool WRAPS[] = { true, true, false };
    static const bool WORDS[] = { false, true, false };
    for (u64 width = 0; width < sizeof(WIDTHS) / sizeof(WIDTHS[0]); width += 1U) {
        for (u64 mode = 0; mode < sizeof(WRAPS) / sizeof(WRAPS[0]); mode += 1U) {
            fx.cfg.wrap = WRAPS[mode];
            fx.cfg.wordwrap = WORDS[mode];
            LayoutEnv env = env_for(&fx, WIDTHS[width]);
            RowMap map = { 0 };
            row_map_init(&map, &env, byte_buffer_slice(text));
            check_anchor_sweep(&env, &map);
        }
    }
    fixture_destroy(&fx);
    byte_buffer_destroy(text);
}

/** run all terminal layout engine unit tests. */
int main(void) {
    const TestCase cases[] = {
        { "tab_expansion", test_tab_expansion },
        { "wide_and_zwj", test_wide_and_zwj },
        { "invalid_bytes", test_invalid_bytes },
        { "raw_token_wrap_atomic", test_raw_wrap_atomic },
        { "raw_token_render", test_raw_token_render },
        { "raw_token_nowrap_clip", test_raw_nowrap_clip },
        { "control_token_wrap_atomic", test_ctl_wrap_atomic },
        { "control_token_render", test_control_token_render },
        { "control_token_nowrap_clip", test_ctl_nowrap_clip },
        { "wrap_rows_and_wordwrap", test_wrap_wordwrap },
        { "nowrap_horizontal", test_nowrap_horizontal },
        { "roundtrip", test_roundtrip },
        { "hinted_long_line_checkpoints", test_hinted_checkpoints },
        { "hinted_seek_bounded", test_hinted_seek_bound },
        { "long_line_wrap_before", test_long_wrap_before },
        { "long_line_wrap_inside", test_long_wrap_inside },
        { "long_line_wrap_after", test_long_wrap_after },
        { "long_line_word_before", test_long_word_before },
        { "long_line_word_inside", test_long_word_inside },
        { "long_line_word_after", test_long_word_after },
        { "long_line_nowrap_before", test_long_nowrap_before },
        { "long_line_nowrap_inside", test_long_nowrap_inside },
        { "long_line_nowrap_after", test_long_nowrap_after },
        { "randomized_remap_a", test_randomized_remap_a },
        { "randomized_remap_b", test_randomized_remap_b },
        { "randomized_remap_c", test_randomized_remap_c },
        { "randomized_remap_d", test_randomized_remap_d },
        { "multi_change_set_merge_split_plain", test_multi_merge_plain },
        { "multi_change_set_merge_split_word", test_multi_merge_word },
        { "multi_change_set_retains_earlier_line_plain", test_multi_retain_plain },
        { "multi_change_set_retains_earlier_line_word", test_multi_retain_word },
        { "cache_checkpoints_shifted", test_cache_ckpt_shifted },
        { "cache_retains_lines_between_edits", test_cache_retain_mid },
        { "cache_lf_at_line_end_retains_line", test_cache_retain_lf },
        { "cache_boundary_inserts", test_cache_boundary_inserts },
        { "cache_boundary_after_lf_and_deletes", test_cache_boundary_del },
        { "cache_last_line_without_lf", test_cache_last_line },
        { "cache_random_retention_a", test_cache_rand_a },
        { "cache_random_retention_b", test_cache_rand_b },
        { "cache_random_retention_c", test_cache_rand_c },
        { "cache_key_change_and_nowrap_cache", test_cache_key_nowrap },
        { "reveal_bounded_walk", test_reveal_bounded },
        { "reveal_parity", test_reveal_parity },
        { "ensure_visible_lines", test_ensure_visible_lines },
        { "ensure_visible_within_wrapped_line", test_reveal_wrapped_line },
        { "wordwrap_wide_and_tabs", test_wordwrap_wide_tabs },
        { "render_nowrap_right_clip", test_render_right_clip },
        { "render_gutter_and_cursor", test_render_gutter },
        { "render_styled_spans", test_render_styled_spans },
        { "render_wrapped_cursor_and_end", test_render_wrapped_end },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
