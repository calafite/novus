/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "complete.h"
#include "snippet.h"
#include "ex.h"
#include "ui/file_tree.h"
#include "mouse.h"
#include "picker.h"
#include "render.h"
#include "ui/theme.h"
#include "tree.h"
#include "lsp_test_internal.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp/overlay.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/tty.h"
#include "ui/ui_options.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

constexpr u16 TALL = 12;
constexpr u32 WIDTHS[] = { 40, 80, 140 };
constexpr u32 WIDTH_COUNT = 3;
constexpr u64 CLICK_GAP_NS = 1000000000ULL;

typedef struct {
    u16 column;
    u16 row;
} MousePoint;

/**
 * construct a mouse position from its grid coordinates.
 */
static MousePoint mouse_point(u16 column, u16 row) {
    return (MousePoint){ .column = column, .row = row };
}

typedef struct {
    char dir[128];
} TmpDir;

/**
 * create an isolated temporary directory for fixture files.
 */
static void tmp_make(TmpDir* directory) {
    test_fmt(directory->dir, sizeof(directory->dir), "/tmp/novus-mouse-XXXXXX");
    TEST_ASSERT(mkdtemp(directory->dir) != nullptr);
}

/**
 * remove the temporary directory created by a fixture.
 */
static void tmp_remove(const TmpDir* directory) {
    char cmd[300];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", directory->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/**
 * write fixture text to a file in the temporary directory.
 */
static void tmp_write(const TmpDir* directory, const char* name, const char* text) {
    char path[300];
    test_fmt(path, sizeof(path), "%s/%s", directory->dir, name);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

/**
 * create a child directory inside the temporary directory.
 */
static void tmp_mkdir(const TmpDir* directory, const char* name) {
    char path[300];
    test_fmt(path, sizeof(path), "%s/%s", directory->dir, name);
    TEST_ASSERT(mkdir(path, 0755) == 0);
}

/**
 * open a named fixture file through the editor command line.
 */
static void open_in(Fx* fx, const TmpDir* directory, const char* name) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), ":e %s/%s<CR>", directory->dir, name);
    keys(fx, cmd);
}

/**
 * reset fixture display options and apply the requested icon setting.
 */
static void modern_look(Fx* fx, bool icons) {
    fx->ws->options.ui = ui_options_default();
    fx->ws->options.ui.icons = icons;
    fx->ws->options.ui.cursorline = false;
    fx->ws->options.ui.indent_guides = false;
    fx->ws->options.ui.clock = false;
    theme_reset_default(fx->ws->theme);
    ws_relayout(fx->ws);
}

/**
 * initialize and render a fixture with mouse input enabled.
 */
static void mouse_fixture(Fx* fx, const char* text, u16 rows, u16 columns) {
    fx_init_sized(fx, text, rows, columns);
    fx->ws->options.ui.mouse = true;
    fx_render(fx);
}

/**
 * deliver one mouse event at the supplied grid coordinates.
 */
static void ev(Fx* fx, MouseAction action, MouseButton button, u8 mods, MousePoint point) {
    fx_send(
        fx, (InputEvent){
                .kind = INPUT_EVENT_MOUSE,
                .as.mouse = {
                    .action = action,
                    .button = button,
                    .mods = mods,
                    .column = point.column,
                    .row = point.row,
                },
            }
    );
}

/**
 * send a left-button press with the requested modifiers.
 */
static void press_at(Fx* fx, u8 mods, u16 column, u16 row) {
    ev(fx, MOUSE_PRESS, MOUSE_BUTTON_LEFT, mods, mouse_point(column, row));
}

/**
 * send a left-button drag to the target grid cell.
 */
static void drag_to(Fx* fx, u16 column, u16 row) {
    ev(fx, MOUSE_DRAG, MOUSE_BUTTON_LEFT, 0, mouse_point(column, row));
}

/**
 * send a left-button release at the target grid cell.
 */
static void release_at(Fx* fx, u16 column, u16 row) {
    ev(fx, MOUSE_RELEASE, MOUSE_BUTTON_LEFT, 0, mouse_point(column, row));
}

/**
 * send and render one click at the target grid cell.
 */
static void click_at(Fx* fx, u8 mods, u16 column, u16 row) {
    fx->now += CLICK_GAP_NS;
    press_at(fx, mods, column, row);
    release_at(fx, column, row);
    fx_render(fx);
}

/**
 * send and render a double click at the target grid cell.
 */
static void double_click_at(Fx* fx, u16 column, u16 row) {
    fx->now += CLICK_GAP_NS;
    press_at(fx, 0, column, row);
    release_at(fx, column, row);
    fx->now += CLICK_GAP_NS / 10U;
    press_at(fx, 0, column, row);
    release_at(fx, column, row);
    fx_render(fx);
}

/**
 * send and render one vertical wheel event at the target cell.
 */
static void wheel_at(Fx* fx, bool down, u16 column, u16 row) {
    MouseAction action = MOUSE_WHEEL_UP;
    if (down) {
        action = MOUSE_WHEEL_DOWN;
    }
    ev(fx, action, MOUSE_BUTTON_NONE, 0, mouse_point(column, row));
    fx_render(fx);
}

/**
 * copy rendered cell bytes from one row into a terminated buffer.
 */
static u64 row_text(const Fx* fx, u16 row, char* out, u64 capacity) {
    u64 len = 0;
    for (u16 c = 0; c < cell_grid_cols(fx->grid); c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        for (u64 i = 0; i < b.len && len + 1U < capacity; i += 1U) {
            out[len] = static_cast(char, b.ptr[i]);
            len += 1U;
        }
    }
    out[len] = 0;
    return len;
}

/**
 * check whether rendered row text contains the requested string.
 */
static bool row_has(const Fx* fx, u16 row, const char* needle) {
    char buf[1024];
    row_text(fx, row, buf, sizeof(buf));
    return strstr(buf, needle) != nullptr;
}

/**
 * return the first rendered column containing the requested string.
 */
static i32 find_column(const Fx* fx, u16 row, const char* needle) {
    char buf[1024];
    row_text(fx, row, buf, sizeof(buf));
    const char* at = strstr(buf, needle);
    if (at == nullptr) {
        return -1;
    }
    return i32_from_i64(static_cast(i64, at - buf));
}

/**
 * check the active buffer path suffix.
 */
static bool file_path_ends_with(Fx* fx, const char* suffix) {
    ByteSlice path = buffer_file_path(fx_buf(fx));
    return slice_ends_with(path, slice_from_cstr(suffix));
}

/**
 * return the primary selection from the fixture view.
 */
static Selection primary_sel(const Fx* fx) {
    return sel_set_primary(fx_view_c(fx)->sel);
}

/**
 * parse one input event from a byte sequence using the test allocator.
 */
static InputEvent parse_one(const char* bytes, u64 input_len, bool* got) {
    InputParser* parser = nullptr;
    TEST_ASSERT(input_parser_create(test_allocator(), &parser) == STATUS_OK);
    ByteSlice input = slice_from_parts(reinterpret_cast(const u8*, bytes), input_len);
    TEST_ASSERT(input_parser_push(parser, input) == STATUS_OK);
    InputEvent out = { 0 };
    TEST_ASSERT(input_parser_next(parser, &out, got) == STATUS_OK);
    input_parser_destroy(parser);
    return out;
}

/**
 * assert that one parsed event matches the requested mouse fields.
 */
static void expect_mouse(
    const char* seq,
    MouseAction action,
    MouseButton button,
    u8 mods,
    MousePoint point
) {
    bool got = false;
    InputEvent e = parse_one(seq, strlen(seq), &got);
    TEST_ASSERT(got && e.kind == INPUT_EVENT_MOUSE);
    TEST_ASSERT(
        e.as.mouse.action == action && e.as.mouse.button == button && e.as.mouse.mods == mods
    );
    TEST_ASSERT(e.as.mouse.column == point.column && e.as.mouse.row == point.row);
}

/**
 * assert that parsing does not produce a mouse event.
 */
static void expect_dropped(const char* seq) {
    bool got = false;
    InputEvent e = parse_one(seq, strlen(seq), &got);
    TEST_ASSERT(!got || e.kind != INPUT_EVENT_MOUSE);
}

/**
 * verify SGR mouse actions, buttons, modifiers, and coordinates decode.
 */
static void test_sgr_decode(void) {
    expect_mouse("\x1b[<0;1;1M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, 0, mouse_point(0, 0));
    expect_mouse("\x1b[<0;12;7m", MOUSE_RELEASE, MOUSE_BUTTON_LEFT, 0, mouse_point(11, 6));
    expect_mouse("\x1b[<1;3;4M", MOUSE_PRESS, MOUSE_BUTTON_MIDDLE, 0, mouse_point(2, 3));
    expect_mouse("\x1b[<2;3;4M", MOUSE_PRESS, MOUSE_BUTTON_RIGHT, 0, mouse_point(2, 3));
    expect_mouse("\x1b[<32;9;9M", MOUSE_DRAG, MOUSE_BUTTON_LEFT, 0, mouse_point(8, 8));
    expect_mouse("\x1b[<34;9;9M", MOUSE_DRAG, MOUSE_BUTTON_RIGHT, 0, mouse_point(8, 8));
    expect_mouse("\x1b[<35;9;9M", MOUSE_MOVE, MOUSE_BUTTON_NONE, 0, mouse_point(8, 8));
    expect_mouse("\x1b[<64;5;5M", MOUSE_WHEEL_UP, MOUSE_BUTTON_NONE, 0, mouse_point(4, 4));
    expect_mouse("\x1b[<65;5;5M", MOUSE_WHEEL_DOWN, MOUSE_BUTTON_NONE, 0, mouse_point(4, 4));
    expect_mouse("\x1b[<66;5;5M", MOUSE_WHEEL_LEFT, MOUSE_BUTTON_NONE, 0, mouse_point(4, 4));
    expect_mouse("\x1b[<67;5;5M", MOUSE_WHEEL_RIGHT, MOUSE_BUTTON_NONE, 0, mouse_point(4, 4));
    expect_mouse("\x1b[<4;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_SHIFT, mouse_point(1, 1));
    expect_mouse("\x1b[<8;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_ALT, mouse_point(1, 1));
    expect_mouse("\x1b[<16;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_CTRL, mouse_point(1, 1));
    expect_mouse(
        "\x1b[<28;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_SHIFT | KEY_MOD_ALT | KEY_MOD_CTRL,
        mouse_point(1, 1)
    );
    expect_mouse(
        "\x1b[<72;2;2M", MOUSE_WHEEL_UP, MOUSE_BUTTON_NONE, KEY_MOD_ALT, mouse_point(1, 1)
    );
    expect_mouse(
        "\x1b[<0;65536;65536M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, 0, mouse_point(65535, 65535)
    );
}

/**
 * verify malformed mouse sequences are rejected without losing later input.
 */
static void test_bad_mouse(void) {
    expect_dropped("\x1b[<0;0;1M");
    expect_dropped("\x1b[<0;1;0M");
    expect_dropped("\x1b[<0;65537;1M");
    expect_dropped("\x1b[<0;1;65537M");
    expect_dropped("\x1b[<0;1M");
    expect_dropped("\x1b[<0;1;2;3M");
    expect_dropped("\x1b[<M");
    expect_dropped("\x1b[<128;1;1M");
    expect_dropped("\x1b[<256;1;1M");
    expect_dropped("\x1b[<99999999999;1;1M");
    expect_dropped("\x1b[<3;1;1M");
    expect_dropped("\x1b[<64;1;1m");
    expect_dropped("\x1b[<0;1;1X");
    expect_dropped("\x1b[<0;a;1M");
    expect_dropped("\x1b[<-1;1;1M");
    expect_dropped("\x1b[<0;1;1;M");
    expect_dropped("\x1b[<0:1;1;1M");

    bool got = false;
    InputEvent e = parse_one("\x1b[<0;0;0Mx", 10, &got);
    TEST_ASSERT(got && e.kind == INPUT_EVENT_KEY && e.as.key.codepoint == 'x');

    InputParser* parser = nullptr;
    TEST_ASSERT(input_parser_create(test_allocator(), &parser) == STATUS_OK);
    TEST_ASSERT(input_parser_push(parser, slice_from_cstr("\x1b[<0;5")) == STATUS_OK);
    InputEvent out = { 0 };
    TEST_ASSERT(input_parser_next(parser, &out, &got) == STATUS_OK && !got);
    TEST_ASSERT(input_parser_push(parser, slice_from_cstr(";6M")) == STATUS_OK);
    TEST_ASSERT(input_parser_next(parser, &out, &got) == STATUS_OK && got);
    TEST_ASSERT(
        out.kind == INPUT_EVENT_MOUSE && out.as.mouse.column == 4U && out.as.mouse.row == 5U
    );
    TEST_ASSERT(input_parser_next(parser, &out, &got) == STATUS_OK && !got);
    input_parser_destroy(parser);
}

/**
 * advance the deterministic fuzz generator and return its next value.
 */
static u32 next_rand(u32* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state >> 8;
}

/**
 * exercise parser bounds with deterministic fragmented mouse input.
 */
static void test_parser_mouse_fuzz(void) {
    static const char SEEDS[][24] = {
        "\x1b[<0;10;5M",  "\x1b[<35;1;1M",    "\x1b[<64;99;99M", "\x1b[<0;0;0M",
        "\x1b[<999;1;1M", "\x1b[<0;70000;1M", "\x1b[<;;M",       "\x1b[<0;1;1;1;1;1;1;1;1;1M",
        "\x1b[<",         "\x1b[<0;",
    };
    u32 state = 12345U;
    InputParser* parser = nullptr;
    TEST_ASSERT(input_parser_create(test_allocator(), &parser) == STATUS_OK);
    u64 events = 0;
    for (u32 round = 0; round < 4000U; round += 1U) {
        u8 chunk[64];
        u32 len = 0;
        u32 pieces = 1U + next_rand(&state) % 3U;
        for (u32 p = 0; p < pieces && len + 24U < sizeof(chunk); p += 1U) {
            const char* seed = SEEDS[next_rand(&state) % (sizeof(SEEDS) / sizeof(SEEDS[0]))];
            u32 seed_len = u32_from_u64(strlen(seed));
            for (u32 i = 0; i < seed_len; i += 1U) {
                u8 b = static_cast(u8, seed[i]);
                if (next_rand(&state) % 11U == 0U) {
                    b = static_cast(u8, next_rand(&state));
                }
                chunk[len] = b;
                len += 1U;
            }
        }
        TEST_ASSERT(input_parser_push(parser, slice_from_parts(chunk, len)) == STATUS_OK);
        for (;;) {
            InputEvent out = { 0 };
            bool got = false;
            TEST_ASSERT(input_parser_next(parser, &out, &got) == STATUS_OK);
            if (!got) {
                break;
            }
            events += 1U;
            if (out.kind == INPUT_EVENT_MOUSE) {
                TEST_ASSERT(
                    out.as.mouse.column <= MOUSE_COORD_MAX && out.as.mouse.row <= MOUSE_COORD_MAX
                );
                TEST_ASSERT(out.as.mouse.action <= MOUSE_WHEEL_RIGHT);
                TEST_ASSERT(out.as.mouse.button <= MOUSE_BUTTON_NONE);
            }
        }
    }
    TEST_ASSERT(events > 0);
    input_parser_destroy(parser);
}

/**
 * verify out-of-grid and disabled mouse events leave selection unchanged.
 */
static void test_mouse_ignored(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "hello world\n", TALL, 40);
    FX_SELS(&fx, fwd(0, 1));
    press_at(&fx, 0, 5000, 3);
    press_at(&fx, 0, 3, 5000);
    press_at(&fx, 0, 40, 0);
    press_at(&fx, 0, 0, TALL);
    ev(&fx, MOUSE_WHEEL_DOWN, MOUSE_BUTTON_NONE, 0, mouse_point(65535, 65535));
    FX_SELS(&fx, fwd(0, 1));
    fx.ws->options.ui.mouse = false;
    click_at(&fx, 0, 6, 0);
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, ":set mouse<CR>");
    TEST_ASSERT(fx.ws->options.ui.mouse);
    fx_view(&fx)->cfg.show_line_numbers = false;
    fx_render(&fx);
    click_at(&fx, 0, 6, 0);
    FX_SELS(&fx, fwd(6, 7));
    keys(&fx, ":set nomouse<CR>");
    TEST_ASSERT(!fx.ws->options.ui.mouse);
    fx_destroy(&fx);
}

/**
 * verify clicks place the cursor at each supported grid width.
 */
static void test_click_cursor(void) {
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        Fx fx = { 0 };
        mouse_fixture(&fx, "hello world\nsecond line\n\nlast\n", TALL, u16_from_u32(WIDTHS[w]));
        click_at(&fx, 0, 6, 0);
        FX_SELS(&fx, fwd(6, 7));
        click_at(&fx, 0, 3, 1);
        FX_SELS(&fx, fwd(15, 16));
        click_at(&fx, 0, 30, 1);
        FX_SELS(&fx, fwd(23, 24));
        click_at(&fx, 0, 0, 2);
        FX_SELS(&fx, fwd(24, 25));
        click_at(&fx, 0, 2, 9);
        TEST_ASSERT(sel_end(primary_sel(&fx)) >= 29U);
        fx_destroy(&fx);
    }
}

/**
 * verify clicks account for line-number gutters and wide characters.
 */
static void test_click_gutter(void) {
    Fx fx = { 0 };
    mouse_fixture(
        &fx,
        "a\xE4\xB8\xAD"
        "b\nxyz\n",
        TALL, 40
    );
    fx_view(&fx)->cfg.show_line_numbers = true;
    fx_render(&fx);
    u16 gutter = layout_gutter_width(fx_buf(&fx), &fx_view(&fx)->cfg, 40);
    TEST_ASSERT(gutter > 0);
    click_at(&fx, 0, gutter, 0);
    FX_SELS(&fx, fwd(0, 1));
    click_at(&fx, 0, u16_from_u32(gutter + 1U), 0);
    FX_SELS(&fx, fwd(1, 4));
    click_at(&fx, 0, u16_from_u32(gutter + 2U), 0);
    FX_SELS(&fx, fwd(1, 4));
    click_at(&fx, 0, u16_from_u32(gutter + 3U), 0);
    FX_SELS(&fx, fwd(4, 5));
    click_at(&fx, 0, 0, 0);
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/**
 * verify dragging extends selections in both directions.
 */
static void test_drag_select(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "hello world\nsecond line\n", TALL, 40);
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 2, 0);
    drag_to(&fx, 8, 0);
    FX_SELS(&fx, fwd(2, 9));
    drag_to(&fx, 4, 1);
    FX_SELS(&fx, fwd(2, 17));
    drag_to(&fx, 0, 0);
    FX_SELS(&fx, bwd(0, 3));
    release_at(&fx, 0, 0);
    drag_to(&fx, 9, 1);
    FX_SELS(&fx, bwd(0, 3));
    fx_destroy(&fx);
}

/**
 * verify dragging left in insert mode leaves the cursor under the pointer.
 */
static void test_insert_drag(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "hello", TALL, 40);
    keys(&fx, "i");
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 4, 0);
    drag_to(&fx, 1, 0);
    FX_SELS(&fx, bwd(1, 4));
    drag_to(&fx, 5, 0);
    FX_SELS(&fx, fwd(4, 5));
    fx_destroy(&fx);
}

/**
 * verify a drag follows the text when typing shortened it after the press.
 */
static void test_drag_shrunk(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "hello", TALL, 40);
    keys(&fx, "i");
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 5, 0);
    keys(&fx, "<BS><BS><BS>");
    drag_to(&fx, 1, 0);
    FX_SELS(&fx, bwd(1, 2));
    fx_destroy(&fx);
}

/**
 * verify word selection and alternate-click cursor addition.
 */
static void test_double_alt(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "foo_bar baz  qux\nzed\n", TALL, 40);
    double_click_at(&fx, 2, 0);
    FX_SELS(&fx, fwd(0, 7));
    double_click_at(&fx, 8, 0);
    FX_SELS(&fx, fwd(8, 11));
    double_click_at(&fx, 11, 0);
    FX_SELS(&fx, fwd(11, 13));
    click_at(&fx, 0, 1, 0);
    click_at(&fx, KEY_MOD_ALT, 4, 1);
    TEST_ASSERT(sel_set_count(fx_view(&fx)->sel) == 2U);
    FX_SELS(&fx, fwd(1, 2), fwd(20, 21));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1U);
    click_at(&fx, KEY_MOD_ALT, 4, 0);
    TEST_ASSERT(sel_set_count(fx_view(&fx)->sel) == 3U);
    click_at(&fx, 0, 4, 0);
    TEST_ASSERT(sel_set_count(fx_view(&fx)->sel) == 1U);
    fx_destroy(&fx);
}

/**
 * verify an insert-mode click commits pending edits and moves the cursor.
 */
static void test_insert_click(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "hello\nworld\n", TALL, 40);
    keys(&fx, "ia");
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    click_at(&fx, 0, 3, 1);
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    FX_SELS(&fx, pt(10));
    keys(&fx, "b<Esc>");
    FX_TEXT(&fx, "ahello\nworbld\n");
    keys(&fx, "u");
    FX_TEXT(&fx, "ahello\nworld\n");
    keys(&fx, "u");
    FX_TEXT(&fx, "hello\nworld\n");
    fx_destroy(&fx);
}

/**
 * verify wheel scrolling preserves cursor position and reaches both ends.
 */
static void test_wheel_cursor(void) {
    Fx fx = { 0 };
    char text[600] = { 0 };
    for (u32 i = 0; i < 40U; i += 1U) {
        char line[16];
        test_fmt(line, sizeof(line), "line%02u\n", i);
        strcat(text, line);
    }
    mouse_fixture(&fx, text, 10, 40);
    TEST_ASSERT(row_has(&fx, 0, "line00"));
    wheel_at(&fx, true, 5, 2);
    TEST_ASSERT(row_has(&fx, 0, "line03"));
    TEST_ASSERT(sel_start(primary_sel(&fx)) >= 3U * 7U);
    wheel_at(&fx, true, 5, 2);
    TEST_ASSERT(row_has(&fx, 0, "line06"));
    wheel_at(&fx, false, 5, 2);
    wheel_at(&fx, false, 5, 2);
    TEST_ASSERT(row_has(&fx, 0, "line00"));
    wheel_at(&fx, false, 5, 2);
    TEST_ASSERT(row_has(&fx, 0, "line00"));
    for (u32 i = 0; i < 40U; i += 1U) {
        wheel_at(&fx, true, 5, 2);
    }
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte == buffer_total_bytes(fx_buf(&fx)));
    fx_destroy(&fx);
}

/**
 * verify wheel input scrolls wrapped text by visual rows.
 */
static void test_wheel_wrapped(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGH\nnext\n", 6, 8);
    TEST_ASSERT(row_has(&fx, 0, "abcdefgh"));
    wheel_at(&fx, true, 1, 1);
    TEST_ASSERT(row_has(&fx, 0, "yz012345"));
    u64 before = fx_view(&fx)->anchor.top_visual_row;
    TEST_ASSERT(before == 3U);
    wheel_at(&fx, false, 1, 1);
    TEST_ASSERT(fx_view(&fx)->anchor.top_visual_row == 0U);
    fx_destroy(&fx);
}

/**
 * verify wheel input scrolls the view under the pointer without focusing it.
 */
static void test_wheel_target(void) {
    Fx fx = { 0 };
    char text[600] = { 0 };
    for (u32 i = 0; i < 40U; i += 1U) {
        char line[16];
        test_fmt(line, sizeof(line), "line%02u\n", i);
        strcat(text, line);
    }
    mouse_fixture(&fx, text, 12, 41);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    ViewId focused = session_focus(fx.ws->session);
    ViewId other = ws_view_cycle(fx.ws, focused, true);
    TEST_ASSERT(!view_id_eq(focused, other));
    const View* ov = ws_view_const(fx.ws, other);
    u16 column = u16_from_u32(static_cast(u32, ov->rect.x) + 2U);
    wheel_at(&fx, true, column, 1);
    TEST_ASSERT(ws_view_const(fx.ws, other)->anchor.top_line_byte > 0);
    TEST_ASSERT(ws_view_const(fx.ws, focused)->anchor.top_line_byte == 0);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), focused));
    fx_destroy(&fx);
}

/**
 * verify clicking a split view transfers focus and places its cursor.
 */
static void test_click_focus(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "one two\nthree\n", TALL, 41);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    ViewId first = session_focus(fx.ws->session);
    ViewId second = ws_view_cycle(fx.ws, first, true);
    const View* sv = ws_view_const(fx.ws, second);
    click_at(&fx, 0, u16_from_u32(static_cast(u32, sv->rect.x) + 4U), 0);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), second));
    FX_SELS(&fx, fwd(4, 5));
    const View* fv = ws_view_const(fx.ws, first);
    click_at(&fx, 0, u16_from_u32(static_cast(u32, fv->rect.x) + 1U), 1);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), first));
    FX_SELS(&fx, fwd(9, 10));
    fx_destroy(&fx);
}

/**
 * verify dragging a vertical split border resizes both views.
 */
static void test_border_drag(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "one\n", TALL, 41);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    SplitId root = session_root(fx.ws->session);
    const SplitNode* node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->kind == SPLIT_VERTICAL && node->has_border);
    u16 border = node->border_x;
    TEST_ASSERT(border == 20U);
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, border, 3);
    drag_to(&fx, 12, 3);
    node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->border_x == 12U);
    drag_to(&fx, 30, 5);
    node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->border_x == 30U);
    drag_to(&fx, 0, 5);
    node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->border_x == WS_MIN_VIEW_COLS);
    release_at(&fx, 0, 5);
    drag_to(&fx, 25, 5);
    TEST_ASSERT(ws_split_node_const(fx.ws, root)->border_x == WS_MIN_VIEW_COLS);
    fx_render(&fx);
    TEST_ASSERT(fx_cell_is(&fx, 3, WS_MIN_VIEW_COLS, "\xE2\x94\x82"));
    fx_destroy(&fx);
}

/**
 * verify dragging a horizontal split edge resizes its views.
 */
static void test_edge_drag(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "one\n", 20, 40);
    keys(&fx, ":sp<CR>");
    fx_render(&fx);
    SplitId root = session_root(fx.ws->session);
    const SplitNode* node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->kind == SPLIT_HORIZONTAL);
    const SplitNode* first = ws_split_node_const(fx.ws, node->first);
    u16 status_row = u16_from_u32(static_cast(u32, first->rect.y) + first->rect.h - 1U);
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 10, status_row);
    drag_to(&fx, 10, 5);
    first = ws_split_node_const(fx.ws, ws_split_node_const(fx.ws, root)->first);
    TEST_ASSERT(first->rect.h == 6U);
    release_at(&fx, 10, 5);
    fx_destroy(&fx);
}

/**
 * verify picker clicks select an item and double-click accepts it.
 */
static void test_picker_click(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "alpha.txt", "a\n");
    tmp_write(&t, "beta.txt", "b\n");
    tmp_write(&t, "gamma.txt", "g\n");
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        Fx fx = { 0 };
        mouse_fixture(&fx, "", 24, u16_from_u32(WIDTHS[w]));
        TEST_ASSERT(picker_open_files(fx.ws, fx.frame, slice_from_cstr(t.dir)) == STATUS_OK);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
        fx_render(&fx);
        u32 matches = picker_match_count(&fx.ws->picker);
        TEST_ASSERT(matches == 3U);
        i32 at = -1;
        u16 target_row = 0;
        for (u16 r = 0; r < 24U && at < 0; r += 1U) {
            if (find_column(&fx, r, "beta.txt") >= 0) {
                at = find_column(&fx, r, "beta.txt");
                target_row = r;
            }
        }
        TEST_ASSERT(at >= 0);
        fx.now += CLICK_GAP_NS;
        press_at(&fx, 0, u16_from_u32(static_cast(u32, at) + 2U), target_row);
        release_at(&fx, 0, target_row);
        fx_render(&fx);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
        TEST_ASSERT(fx.ws->picker.selected == 1U);
        press_at(&fx, 0, 0, 0);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER && fx.ws->picker.selected == 1U);
        double_click_at(&fx, u16_from_u32(static_cast(u32, at) + 2U), target_row);
        TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
        TEST_ASSERT(file_path_ends_with(&fx, "beta.txt"));
        fx_destroy(&fx);
    }
    tmp_remove(&t);
}

/**
 * verify tabline clicks focus tabs and close the targeted buffer.
 */
static void test_tabline_click(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "one.rs", "1\n");
    tmp_write(&t, "two.rs", "2\n");
    tmp_write(&t, "three.rs", "3\n");
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        for (u32 icons = 0; icons < 2U; icons += 1U) {
            Fx fx = { 0 };
            mouse_fixture(&fx, "", TALL, u16_from_u32(WIDTHS[w]));
            modern_look(&fx, icons != 0);
            open_in(&fx, &t, "one.rs");
            open_in(&fx, &t, "two.rs");
            open_in(&fx, &t, "three.rs");
            fx_render(&fx);
            TEST_ASSERT(fx.ws->view_dims.top_rows == 1U);
            if (WIDTHS[w] >= 80U) {
                i32 column = find_column(&fx, 0, "one.rs");
                TEST_ASSERT(column >= 0);
                click_at(&fx, 0, u16_from_u32(static_cast(u32, column) + 1U), 0);
                TEST_ASSERT(file_path_ends_with(&fx, "one.rs"));
                column = find_column(&fx, 0, "two.rs");
                TEST_ASSERT(column >= 0);
                click_at(&fx, 0, u16_from_u32(static_cast(u32, column) + 1U), 0);
                TEST_ASSERT(file_path_ends_with(&fx, "two.rs"));
            }
            u32 before = ws_buffer_count(fx.ws);
            u64 count = hit_map_count(fx.ws->mouse.hits);
            u32 closes = 0;
            for (u64 i = 0; i < count; i += 1U) {
                HitRegion region = { 0 };
                TEST_ASSERT(hit_map_at(fx.ws->mouse.hits, i, &region));
                if (region.kind == HIT_TAB_CLOSE) {
                    closes += 1U;
                }
            }
            TEST_ASSERT(closes >= 1U);
            ViewRect close = { 0 };
            u32 target = 0;
            for (u64 i = 0; i < count; i += 1U) {
                HitRegion region = { 0 };
                TEST_ASSERT(hit_map_at(fx.ws->mouse.hits, i, &region));
                if (region.kind == HIT_TAB_CLOSE) {
                    close = region.rect;
                    target = region.index;
                }
            }
            click_at(&fx, 0, close.x, 0);
            TEST_ASSERT(ws_buffer_count(fx.ws) == before - 1U);
            TEST_ASSERT(!session_buffer_live(fx.ws->session, target));
            fx_destroy(&fx);
        }
    }
    tmp_remove(&t);
}

/**
 * verify tree clicks expand directories and open files.
 */
static void test_tree_click(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_mkdir(&t, "sub");
    tmp_write(&t, "sub/inner.txt", "inner\n");
    tmp_write(&t, "top.txt", "top\n");
    Fx fx = { 0 };
    mouse_fixture(&fx, "", 20, 100);
    modern_look(&fx, false);
    fx.ws->options.ui.tabline = TABLINE_NEVER;
    ws_relayout(fx.ws);
    TEST_ASSERT(tree_set_root(fx.ws, fx.frame, slice_from_cstr(t.dir)) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(fx.ws->view_dims.tree_cols > 0);
    i32 sub_row = -1;
    i32 top_row = -1;
    for (u16 r = 0; r < 20U; r += 1U) {
        char buf[256];
        row_text(&fx, r, buf, sizeof(buf));
        if (strstr(buf, "sub") != nullptr && sub_row < 0) {
            sub_row = r;
        }
        if (strstr(buf, "top.txt") != nullptr && top_row < 0) {
            top_row = r;
        }
    }
    TEST_ASSERT(sub_row >= 0 && top_row >= 0);
    click_at(&fx, 0, 4, u16_from_u32(static_cast(u32, sub_row)));
    TEST_ASSERT(fx.ws->tree.focused);
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 3U);
    fx_render(&fx);
    i32 inner_row = -1;
    for (u16 r = 0; r < 20U; r += 1U) {
        if (row_has(&fx, r, "inner.txt")) {
            inner_row = r;
        }
    }
    TEST_ASSERT(inner_row == sub_row + 1);
    click_at(&fx, 0, 4, u16_from_u32(static_cast(u32, inner_row)));
    TEST_ASSERT(file_path_ends_with(&fx, "inner.txt"));
    TEST_ASSERT(!fx.ws->tree.focused);
    wheel_at(&fx, true, 3, 5);
    click_at(&fx, 0, 50, 3);
    TEST_ASSERT(!fx.ws->tree.focused);
    fx_destroy(&fx);
    tmp_remove(&t);
}

/**
 * verify opening a file from the tree ends the insert in the buffer it replaces.
 */
static void test_tree_insert(void) {
    TmpDir directory = { 0 };
    tmp_make(&directory);
    tmp_write(&directory, "top.txt", "top\n");
    Fx fx = { 0 };
    mouse_fixture(&fx, "", 20, 100);
    modern_look(&fx, false);
    TEST_ASSERT(tree_set_root(fx.ws, fx.frame, slice_from_cstr(directory.dir)) == STATUS_OK);
    fx_render(&fx);
    u16 row = 0;
    while (row < 20U && !row_has(&fx, row, "top.txt")) {
        row += 1U;
    }
    TEST_ASSERT(row < 20U);
    BufferId edited = fx_view(&fx)->buffer;
    fx.ws->tree.focused = false;
    keys(&fx, "ix");
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    click_at(&fx, 0, 4, row);
    TEST_ASSERT(file_path_ends_with(&fx, "top.txt"));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!ws_buffer_const(fx.ws, edited)->group_open);
    fx_destroy(&fx);
    tmp_remove(&directory);
}

/**
 * find the rectangle for a hit region matching its kind and index.
 */
static bool find_hit(const Fx* fx, HitKind kind, u32 index, ViewRect* out) {
    u64 count = hit_map_count(fx->ws->mouse.hits);
    for (u64 i = 0; i < count; i += 1U) {
        HitRegion region = { 0 };
        if (!hit_map_at(fx->ws->mouse.hits, i, &region)) {
            continue;
        }
        if (region.kind == kind && region.index == index) {
            *out = region.rect;
            return true;
        }
    }
    return false;
}

/**
 * verify completion popup clicks select and accept candidates.
 */
static void test_completion_click(void) {
    Fx fx = { 0 };
    fx_init(&fx, "foobar\nfoobaz\n");
    fx.ws->options.ui.mouse = true;
    fx.ws->options.auto_completion = true;
    FX_SET(&fx, 0, sel_point(buffer_total_bytes(fx_buf_c(&fx))));
    keys(&fx, "ofoob<C-x>");
    TEST_ASSERT(fx.ws->comp.open && comp_match_count(&fx.ws->comp) == 2U);
    fx_render(&fx);
    ViewRect row0 = { 0 };
    ViewRect row1 = { 0 };
    TEST_ASSERT(find_hit(&fx, HIT_POPUP_ITEM, 0, &row0));
    TEST_ASSERT(find_hit(&fx, HIT_POPUP_ITEM, 1, &row1));
    TEST_ASSERT(row1.y == row0.y + 1U);
    click_at(&fx, 0, row1.x + 2U, row1.y);
    TEST_ASSERT(fx.ws->comp.open && fx.ws->comp.selected == 1U);
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    double_click_at(&fx, row0.x + 2U, row0.y);
    TEST_ASSERT(!fx.ws->comp.open);
    TEST_ASSERT(buffer_total_bytes(fx_buf_c(&fx)) == strlen("foobar\nfoobaz\n\nfoobar"));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * expand one mouse-test snippet into fixed literal text.
 *
 * @param context unused provider context.
 * @param token unused provider token.
 * @param out caller-owned expansion buffer.
 * @return success status or an append failure.
 */
static ExecStatus mouse_snippet_expand(void* context, u32 token, SnipExpansion* out) {
    static_cast(void, context);
    static_cast(void, token);
    out->cursor = 4U;
    return byte_buffer_append(out->text, SLICE_LIT("done"));
}

/**
 * verify single click selects and double click accepts a snippet candidate.
 */
static void test_snip_click(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    fx.ws->options.ui.mouse = true;
    FX_SET(&fx, 0U, sel_point(2U));
    SnipSpec spec = {
        .name = SLICE_LIT("x"),
        .expand = mouse_snippet_expand,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(fx.ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    keys(&fx, "i");
    TEST_ASSERT(comp_open(fx.ws, true) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open);
    fx_render(&fx);
    ViewRect row = { 0 };
    TEST_ASSERT(find_hit(&fx, HIT_POPUP_ITEM, 0U, &row));
    click_at(&fx, 0U, row.x + 2U, row.y);
    TEST_ASSERT(fx.ws->comp.open);
    FX_TEXT(&fx, "@x");
    double_click_at(&fx, row.x + 2U, row.y);
    FX_TEXT(&fx, "done");
    TEST_ASSERT(!fx.ws->comp.open);
    fx_destroy(&fx);
}

/**
 * verify command prompt popup clicks select and accept candidates.
 */
static void test_prompt_click(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    fx.ws->options.ui.mouse = true;
    fx.ws->options.auto_completion = true;
    keys(&fx, ":w");
    fx_render(&fx);
    TEST_ASSERT(ex_popup_visible(fx.ws));
    ViewRect second = { 0 };
    TEST_ASSERT(fx.ws->prompt.cand_count >= 2U);
    TEST_ASSERT(find_hit(&fx, HIT_PROMPT_ITEM, 1, &second));
    click_at(&fx, 0, second.x + 2U, second.y);
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && fx.ws->prompt.completing);
    TEST_ASSERT(fx.ws->prompt.match_idx == 1U);
    u64 typed = byte_buffer_length(fx.ws->prompt.text);
    press_at(&fx, 0, 2, 0);
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && fx.ws->prompt.match_idx == 1U);
    FX_SELS(&fx, fwd(0, 1));
    double_click_at(&fx, second.x + 2U, second.y);
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && !fx.ws->prompt.completing);
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) >= typed);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * verify statusline diagnostic clicks open the diagnostic picker.
 */
static void test_diag_click(void) {
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        Fx fx = { 0 };
        mouse_fixture(&fx, "let x = 1;\nlet y = 2;\n", TALL, u16_from_u32(WIDTHS[w]));
        modern_look(&fx, false);
        BufferSlot* slot = fx_slot(&fx);
        ByteSlice msg = slice_from_cstr("careful");
        LspDiagSet* diags = lsp_doc_diags_mut(slot->lsp);
        TEST_ASSERT(lsp_diags_push(diags, 0, 3, LSP_SEV_WARNING, msg) == STATUS_OK);
        TEST_ASSERT(lsp_diags_push(diags, 11, 14, LSP_SEV_ERROR, msg) == STATUS_OK);
        TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
        fx_render(&fx);
        ViewRect diag = { 0 };
        bool shown = find_hit(&fx, HIT_STATUS_DIAG, session_focus(fx.ws->session).raw, &diag);
        TEST_ASSERT(shown == (WIDTHS[w] >= 80U));
        if (!shown) {
            fx_destroy(&fx);
            continue;
        }
        u16 status_row = u16_from_u32(static_cast(u32, TALL) - 1U);
        TEST_ASSERT(diag.y == status_row);
        click_at(&fx, 0, 1, status_row);
        TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
        click_at(&fx, 0, diag.x + 1U, diag.y);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
        TEST_ASSERT(fx.ws->picker.kind == PICKER_DIAGNOSTICS);
        TEST_ASSERT(picker_item_count(&fx.ws->picker) == 2U);
        keys(&fx, "<Esc>");
        fx_destroy(&fx);
    }
}

/**
 * verify dirty tab close protection and the second-click behavior.
 */
static void test_dirty_close(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "one.rs", "1\n");
    tmp_write(&t, "two.rs", "2\n");
    Fx fx = { 0 };
    mouse_fixture(&fx, "", TALL, 80);
    modern_look(&fx, false);
    open_in(&fx, &t, "one.rs");
    open_in(&fx, &t, "two.rs");
    keys(&fx, "ix<Esc>");
    fx_render(&fx);
    u32 before = ws_buffer_count(fx.ws);
    BufferId dirty = ws_focused_view_const(fx.ws)->buffer;
    ViewRect close = { 0 };
    TEST_ASSERT(find_hit(&fx, HIT_TAB_CLOSE, dirty.raw, &close));
    click_at(&fx, 0, close.x, 0);
    TEST_ASSERT(ws_buffer_count(fx.ws) == before);
    TEST_ASSERT(fx.ws->msg_log->message_is_error);
    ViewRect other = { 0 };
    BufferId first = ws_next_buffer(fx.ws, BUFFER_NULL);
    while (buffer_id_eq(first, dirty)) {
        first = ws_next_buffer(fx.ws, first);
    }
    TEST_ASSERT(find_hit(&fx, HIT_TAB, first.raw, &other));
    click_at(&fx, 0, close.x, 0);
    TEST_ASSERT(ws_buffer_count(fx.ws) == before - 1U);
    fx_destroy(&fx);

    mouse_fixture(&fx, "", TALL, 80);
    modern_look(&fx, false);
    open_in(&fx, &t, "one.rs");
    open_in(&fx, &t, "two.rs");
    keys(&fx, "ix<Esc>");
    fx_render(&fx);
    before = ws_buffer_count(fx.ws);
    dirty = ws_focused_view_const(fx.ws)->buffer;
    TEST_ASSERT(find_hit(&fx, HIT_TAB_CLOSE, dirty.raw, &close));
    click_at(&fx, 0, close.x, 0);
    first = ws_next_buffer(fx.ws, BUFFER_NULL);
    while (buffer_id_eq(first, dirty)) {
        first = ws_next_buffer(fx.ws, first);
    }
    TEST_ASSERT(find_hit(&fx, HIT_TAB, first.raw, &other));
    click_at(&fx, 0, other.x + 1U, 0);
    click_at(&fx, 0, close.x, 0);
    TEST_ASSERT(ws_buffer_count(fx.ws) == before);
    fx_destroy(&fx);
    tmp_remove(&t);
}

/**
 * identify rendered inlay-hint cells that should not receive clicks.
 */
static bool is_hint_cell(const Fx* fx, u16 row, u16 column) {
    const Cell* cell = cell_grid_at(fx->grid, row, column);
    return (cell->attrs & CELL_ATTR_ITALIC) != 0
           && color_eq(cell->fg, theme_role_color(fx->ws->theme, THEME_ROLE_INLAY_HINT_FG));
}

/**
 * assert that mouse hit-testing matches visible rendered glyphs.
 */
static void expect_clicks_match_render(Fx* fx, ViewId id, ViewRect text_area) {
    u32 checked = 0;
    const View* v = ws_view_const(fx->ws, id);
    u16 gutter = layout_gutter_width(ws_buffer_const(fx->ws, v->buffer)->buf, &v->cfg, text_area.w);
    for (u16 row = text_area.y; row < text_area.y + text_area.h; row += 1U) {
        for (u16 column = u16_from_u32(static_cast(u32, text_area.x) + gutter);
             column < text_area.x + text_area.w; column += 1U) {
            fx_render(fx);
            const Cell* cell = cell_grid_at(fx->grid, row, column);
            ByteSlice glyph = cell_grid_cell_bytes(fx->grid, cell);
            bool real_glyph = glyph.len > 0 && !slice_eq(glyph, slice_from_cstr(" "))
                              && !is_hint_cell(fx, row, column);
            if (!real_glyph) {
                continue;
            }
            click_at(fx, 0, column, row);
            TEST_ASSERT(fx->cursor.visible);
            bool same_cell = fx->cursor.row == row && fx->cursor.col == column;
            bool wide_second =
                column > text_area.x && fx->cursor.row == row && fx->cursor.col + 1U == column
                && cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, column)).len == 0;
            TEST_ASSERT(same_cell || wide_second);
            checked += 1U;
        }
    }
    TEST_ASSERT(checked > 0);
}

/**
 * append one inlay hint to the fixture document.
 */
static void add_hint(Fx* fx, u64 byte, const char* text) {
    LspHints* h = lsp_doc_hints_mut(fx_slot(fx)->lsp);
    TEST_ASSERT(lsp_hints_push(h, byte, slice_from_cstr(text)) == STATUS_OK);
}

/**
 * verify click hit-testing across wrapped, hinted, and wide rendered text.
 */
static void test_wrapped_render(void) {
    static const u32 SIZES[] = { 8, 13, 24, 40 };
    for (u32 w = 0; w < sizeof(SIZES) / sizeof(SIZES[0]); w += 1U) {
        Fx fx = { 0 };
        mouse_fixture(
            &fx,
            "let value = compute(a, b);\n\xE4\xB8\xAD\xE6\x96\x87 text \xE4\xB8\xAD\n\tindented "
            "tab\n",
            TALL, u16_from_u32(SIZES[w])
        );
        modern_look(&fx, false);
        fx.ws->options.ui.tabline = TABLINE_NEVER;
        fx.ws->options.ui.mouse = true;
        ws_relayout(fx.ws);
        fx_view(&fx)->cfg.show_line_numbers = (w % 2U) == 1U;
        add_hint(&fx, 9, ": i32");
        add_hint(&fx, 20, "arg:");
        add_hint(&fx, 26, "[w]");
        lsp_ui_stamp_hints(fx.ws->lspui, lsp_doc_hints_mut(fx_slot(&fx)->lsp));
        fx_render(&fx);
        ViewRect area = { 0, 0, u16_from_u32(SIZES[w]), u16_from_u32(static_cast(u32, TALL) - 2U) };
        expect_clicks_match_render(&fx, session_focus(fx.ws->session), area);
        fx_destroy(&fx);
    }
}

/**
 * verify rendered click targets with a tree and split views.
 */
static void test_split_render(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "a.txt", "a\n");
    Fx fx = { 0 };
    mouse_fixture(
        &fx, "alpha beta gamma delta epsilon zeta eta theta iota kappa\nsecond\n", TALL, 100
    );
    modern_look(&fx, false);
    fx.ws->options.ui.tabline = TABLINE_NEVER;
    fx.ws->options.ui.mouse = true;
    ws_relayout(fx.ws);
    TEST_ASSERT(tree_set_root(fx.ws, fx.frame, slice_from_cstr(t.dir)) == STATUS_OK);
    tree_leave_focus(fx.ws);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    TEST_ASSERT(fx.ws->view_dims.tree_cols > 0);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = ws_view_cycle(fx.ws, a, true);
    ViewId order[2] = { a, b };
    for (u32 i = 0; i < 2U; i += 1U) {
        const View* v = ws_view_const(fx.ws, order[i]);
        u16 height = u16_from_u32(static_cast(u32, v->rect.h) - 1U);
        ViewRect area = { v->rect.x, v->rect.y, v->rect.w, height };
        expect_clicks_match_render(&fx, order[i], area);
        TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), order[i]));
    }
    fx_destroy(&fx);
    tmp_remove(&t);
}

/**
 * verify dragging past the view edge auto-scrolls the selection.
 */
static void test_drag_scroll(void) {
    Fx fx = { 0 };
    char text[600] = { 0 };
    for (u32 i = 0; i < 40U; i += 1U) {
        char line[16];
        test_fmt(line, sizeof(line), "line%02u\n", i);
        strcat(text, line);
    }
    mouse_fixture(&fx, text, 10, 40);
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 2, 3);
    u64 before = fx_view(&fx)->anchor.top_line_byte;
    drag_to(&fx, 2, 9);
    fx_render(&fx);
    drag_to(&fx, 2, 9);
    fx_render(&fx);
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte > before);
    TEST_ASSERT(sel_end(primary_sel(&fx)) > 8U * 7U);
    TEST_ASSERT(sel_start(primary_sel(&fx)) == 3U * 7U + 2U);
    release_at(&fx, 2, 9);
    fx_destroy(&fx);
}

/**
 * verify wheel input selects picker items and is ignored by the prompt.
 */
static void test_modal_wheel(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "a.txt", "a\n");
    tmp_write(&t, "b.txt", "b\n");
    tmp_write(&t, "c.txt", "c\n");
    Fx fx = { 0 };
    mouse_fixture(&fx, "", 24, 80);
    TEST_ASSERT(picker_open_files(fx.ws, fx.frame, slice_from_cstr(t.dir)) == STATUS_OK);
    fx_render(&fx);
    ViewRect row = { 0 };
    TEST_ASSERT(find_hit(&fx, HIT_PICKER_ITEM, 0, &row));
    wheel_at(&fx, true, row.x + 1U, row.y);
    TEST_ASSERT(fx.ws->picker.selected == 1U);
    wheel_at(&fx, true, 0, 0);
    TEST_ASSERT(fx.ws->picker.selected == 1U);
    wheel_at(&fx, false, row.x + 1U, row.y);
    TEST_ASSERT(fx.ws->picker.selected == 0U);
    keys(&fx, "<Esc>:");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    click_at(&fx, 0, 3, 0);
    wheel_at(&fx, true, 3, 0);
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    fx_destroy(&fx);
    tmp_remove(&t);
}

/**
 * verify mouse focus changes leave only the focused view selection.
 */
static void test_focus_insert(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "alpha beta\ngamma\n", TALL, 41);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    keys(&fx, "ix<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    ViewId first = session_focus(fx.ws->session);
    ViewId second = ws_view_cycle(fx.ws, first, true);
    keys(&fx, "i");
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    const View* sv = ws_view_const(fx.ws, second);
    click_at(&fx, 0, u16_from_u32(static_cast(u32, sv->rect.x) + 2U), 0);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), second));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!fx_slot(&fx)->group_open);
    fx_destroy(&fx);
}

typedef struct {
    i32 master;
} Pty;

typedef struct {
    u64 length;
    i32 status;
    bool skipped;
} PtyResult;

/**
 * open a pseudo-terminal pair and return its slave path.
 */
static bool pty_open(Pty* pty, char* slave_name, u64 capacity) {
    pty->master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (pty->master < 0) {
        return false;
    }
    i32 unlock = 0;
    u32 number = 0;
    if (ioctl(pty->master, TIOCSPTLCK, &unlock) != 0) {
        close(pty->master);
        return false;
    }
    if (ioctl(pty->master, TIOCGPTN, &number) != 0) {
        close(pty->master);
        return false;
    }
    test_fmt(slave_name, capacity, "/dev/pts/%u", number);
    return true;
}

typedef enum : u8 {
    PTY_SCENARIO_EXIT = 0,
    PTY_SCENARIO_SUSPEND,
    PTY_SCENARIO_CRASH,
    PTY_SCENARIO_TOGGLE,
} PtyScenario;

/**
 * run one terminal mouse-mode lifecycle in the child process.
 */
static void pty_child(const char* slave_name, PtyScenario scenario) {
    TEST_ASSERT(setsid() > 0);
    i32 slave = open(slave_name, O_RDWR);
    TEST_ASSERT(slave >= 0);
    TEST_ASSERT(ioctl(slave, TIOCSCTTY, 0) == 0);
    TtySession* tty = nullptr;
    if (tty_create(test_allocator(), &tty) != STATUS_OK) {
        tty_destroy(tty);
        _exit(10);
    }
    if (tty_open(tty) != STATUS_OK) {
        tty_destroy(tty);
        _exit(10);
    }
    if (tty_set_mouse(tty, true) != STATUS_OK) {
        tty_destroy(tty);
        _exit(10);
    }
    switch (scenario) {
    case PTY_SCENARIO_EXIT:
        tty_destroy(tty);
        _exit(0);
    case PTY_SCENARIO_SUSPEND:
        if (tty_suspend(tty) != STATUS_OK) {
            tty_destroy(tty);
            _exit(11);
        }
        tty_destroy(tty);
        _exit(0);
    case PTY_SCENARIO_CRASH:
        raise(SIGSEGV);
        _exit(12);
    case PTY_SCENARIO_TOGGLE:
        if (tty_set_mouse(tty, false) != STATUS_OK) {
            tty_destroy(tty);
            _exit(13);
        }
        if (tty_set_mouse(tty, false) != STATUS_OK) {
            tty_destroy(tty);
            _exit(13);
        }
        if (tty_set_mouse(tty, true) != STATUS_OK) {
            tty_destroy(tty);
            _exit(13);
        }
        tty_destroy(tty);
        _exit(0);
    }
    _exit(14);
}

/**
 * collect terminal output while observing child completion.
 */
static u64 pty_collect(const Pty* pty, pid_t child, char* out, u64 capacity) {
    u64 len = 0;
    i32 status = 0;
    bool done = false;
    for (u32 spin = 0; spin < 400U && !done; spin += 1U) {
        pid_t waited = waitpid(child, &status, WNOHANG | WUNTRACED);
        if (waited == child && WIFSTOPPED(status)) {
            kill(child, SIGCONT);
        } else if (waited == child) {
            done = true;
        }
        i64 n = 0;
        i32 flags = fcntl(pty->master, F_GETFL, 0);
        fcntl(pty->master, F_SETFL, flags | O_NONBLOCK);
        while ((n = read(pty->master, out + len, capacity - len - 1U)) > 0) {
            len += static_cast(u64, n);
        }
        if (!done) {
            struct timespec nap = { .tv_sec = 0, .tv_nsec = 5000000 };
            nanosleep(&nap, nullptr);
        }
    }
    TEST_ASSERT(done);
    out[len] = 0;
    return len;
}

/**
 * find the requested occurrence of a byte sequence in captured output.
 */
static const char* find_seq(const char* hay, u64 length, const char* needle, u32 nth) {
    u64 n = strlen(needle);
    u32 seen = 0;
    for (u64 i = 0; i + n <= length; i += 1U) {
        if (memcmp(hay + i, needle, n) == 0) {
            if (seen == nth) {
                return hay + i;
            }
            seen += 1U;
        }
    }
    return nullptr;
}

/**
 * run one isolated terminal lifecycle and collect its output.
 */
static void run_pty_scenario(PtyScenario scenario, char* out, u64 capacity, PtyResult* result) {
    Pty pty = { 0 };
    char slave_name[64];
    result->skipped = !pty_open(&pty, slave_name, sizeof(slave_name));
    if (result->skipped) {
        return;
    }
    pid_t child = fork();
    TEST_ASSERT(child >= 0);
    if (child == 0) {
        pty_child(slave_name, scenario);
    }
    result->length = pty_collect(&pty, child, out, capacity);
    i32 status = 0;
    waitpid(child, &status, WNOHANG);
    result->status = status;
    close(pty.master);
}

/**
 * capture terminal output for one scenario or report that no pseudo-terminal exists.
 */
static bool pty_capture(PtyScenario scenario, char* out, u64 capacity, PtyResult* result) {
    run_pty_scenario(scenario, out, capacity, result);
    if (result->skipped) {
        fprintf(stderr, "SKIP: no pseudo-terminal available\n");
        return false;
    }
    return true;
}

/**
 * verify terminal mouse modes are disabled before leaving the alternate screen.
 */
static void test_terminal_exit(void) {
    char out[4096];
    PtyResult result = { 0 };
    if (!pty_capture(PTY_SCENARIO_EXIT, out, sizeof(out), &result)) {
        return;
    }
    const char* on = find_seq(out, result.length, "\x1b[?1000h\x1b[?1002h\x1b[?1006h", 0);
    const char* off = find_seq(out, result.length, "\x1b[?1006l\x1b[?1002l\x1b[?1000l", 0);
    TEST_ASSERT(on != nullptr && off != nullptr && on < off);
    const char* leave = find_seq(out, result.length, "\x1b[?1049l", 0);
    TEST_ASSERT(leave != nullptr && off < leave);
}

/**
 * verify suspend and resume restore terminal mouse modes in order.
 */
static void test_terminal_suspend(void) {
    char out[4096];
    PtyResult result = { 0 };
    if (!pty_capture(PTY_SCENARIO_SUSPEND, out, sizeof(out), &result)) {
        return;
    }
    const char* on = find_seq(out, result.length, "\x1b[?1006h", 0);
    const char* suspend_off = find_seq(out, result.length, "\x1b[?1006l", 0);
    const char* resume_on = find_seq(out, result.length, "\x1b[?1006h", 1);
    const char* final_off = find_seq(out, result.length, "\x1b[?1006l", 1);
    TEST_ASSERT(on != nullptr && suspend_off != nullptr && resume_on != nullptr);
    TEST_ASSERT(on < suspend_off && suspend_off < resume_on && resume_on < final_off);
}

/**
 * verify a crash restores terminal mouse modes.
 */
static void test_terminal_crash(void) {
    char out[4096];
    PtyResult result = { 0 };
    if (!pty_capture(PTY_SCENARIO_CRASH, out, sizeof(out), &result)) {
        return;
    }
    const char* on = find_seq(out, result.length, "\x1b[?1006h", 0);
    const char* off = find_seq(out, result.length, "\x1b[?1006l\x1b[?1002l\x1b[?1000l", 0);
    TEST_ASSERT(on != nullptr && off != nullptr && on < off);
}

/**
 * verify toggling terminal mouse modes emits each enable and disable once.
 */
static void test_terminal_toggle(void) {
    char out[4096];
    PtyResult result = { 0 };
    if (!pty_capture(PTY_SCENARIO_TOGGLE, out, sizeof(out), &result)) {
        return;
    }
    TEST_ASSERT(find_seq(out, result.length, "\x1b[?1000h", 0) != nullptr);
    TEST_ASSERT(find_seq(out, result.length, "\x1b[?1000l", 0) != nullptr);
    TEST_ASSERT(find_seq(out, result.length, "\x1b[?1000h", 1) != nullptr);
    TEST_ASSERT(find_seq(out, result.length, "\x1b[?1000l", 1) != nullptr);
    TEST_ASSERT(find_seq(out, result.length, "\x1b[?1000h", 2) == nullptr);
}

/**
 * register and run the mouse conformance cases.
 */
int main(void) {
    const TestCase cases[] = {
        { "parser_decodes_sgr_mouse", test_sgr_decode },
        { "parser_drops_malformed_mouse", test_bad_mouse },
        { "parser_mouse_fuzz", test_parser_mouse_fuzz },
        { "ignored_out_of_grid_or_disabled", test_mouse_ignored },
        { "click_places_cursor", test_click_cursor },
        { "click_gutter_wide", test_click_gutter },
        { "drag_extends", test_drag_select },
        { "insert_drag", test_insert_drag },
        { "drag_shrunk", test_drag_shrunk },
        { "double_click_and_alt_click", test_double_alt },
        { "click_in_insert", test_insert_click },
        { "wheel_scrolls", test_wheel_cursor },
        { "wheel_wrapped", test_wheel_wrapped },
        { "wheel_other_view", test_wheel_target },
        { "click_focuses_view", test_click_focus },
        { "border_drag", test_border_drag },
        { "edge_drag", test_edge_drag },
        { "picker_click", test_picker_click },
        { "tabline_click", test_tabline_click },
        { "tree_click", test_tree_click },
        { "tree_insert", test_tree_insert },
        { "completion_popup_click", test_completion_click },
        { "snippet_click", test_snip_click },
        { "prompt_popup_click", test_prompt_click },
        { "statusline_diag_click", test_diag_click },
        { "dirty_tab_close", test_dirty_close },
        { "clicks_agree_with_render", test_wrapped_render },
        { "clicks_with_tree_and_splits", test_split_render },
        { "drag_autoscroll", test_drag_scroll },
        { "wheel_picker_prompt", test_modal_wheel },
        { "click_leaves_insert", test_focus_insert },
        { "terminal_exit", test_terminal_exit },
        { "terminal_suspend", test_terminal_suspend },
        { "terminal_crash", test_terminal_crash },
        { "terminal_toggle", test_terminal_toggle },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
