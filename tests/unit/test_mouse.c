/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/complete.h"
#include "editor/ex.h"
#include "ui/file_tree.h"
#include "editor/mouse.h"
#include "editor/picker.h"
#include "editor/render.h"
#include "ui/theme.h"
#include "editor/tree.h"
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

constexpr uint16_t TALL = 12;
constexpr uint32_t WIDTHS[] = { 40, 80, 140 };
constexpr uint32_t WIDTH_COUNT = 3;
constexpr uint64_t CLICK_GAP_NS = 1000000000ULL;

typedef struct {
    char dir[128];
} TmpDir;

static void tmp_make(TmpDir* t) {
    test_fmt(t->dir, sizeof(t->dir), "/tmp/novus-mouse-XXXXXX");
    TEST_ASSERT(mkdtemp(t->dir) != nullptr);
}

static void tmp_remove(const TmpDir* t) {
    char cmd[300];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static void tmp_write(const TmpDir* t, const char* name, const char* text) {
    char path[300];
    test_fmt(path, sizeof(path), "%s/%s", t->dir, name);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static void tmp_mkdir(const TmpDir* t, const char* name) {
    char path[300];
    test_fmt(path, sizeof(path), "%s/%s", t->dir, name);
    TEST_ASSERT(mkdir(path, 0755) == 0);
}

static void open_in(Fx* fx, const TmpDir* t, const char* name) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), ":e %s/%s<CR>", t->dir, name);
    keys(fx, cmd);
}

static void modern_look(Fx* fx, bool icons) {
    fx->ws->options.ui = ui_options_default();
    fx->ws->options.ui.icons = icons;
    fx->ws->options.ui.cursorline = false;
    fx->ws->options.ui.indent_guides = false;
    fx->ws->options.ui.clock = false;
    theme_reset_default(fx->ws->theme);
    ws_relayout(fx->ws);
}

static void mouse_fixture(Fx* fx, const char* text, uint16_t rows, uint16_t cols) {
    fx_init_sized(fx, text, rows, cols);
    fx->ws->options.ui.mouse = true;
    fx_render(fx);
}

static void ev(
    Fx* fx,
    MouseAction action,
    MouseButton button,
    uint8_t mods,
    uint16_t col,
    uint16_t row
) {
    fx_send(
        fx, (InputEvent){
                .kind = INPUT_EVENT_MOUSE,
                .as.mouse = {
                    .action = action,
                    .button = button,
                    .mods = mods,
                    .column = col,
                    .row = row,
                },
            }
    );
}

static void press_at(Fx* fx, uint8_t mods, uint16_t col, uint16_t row) {
    ev(fx, MOUSE_PRESS, MOUSE_BUTTON_LEFT, mods, col, row);
}

static void drag_to(Fx* fx, uint16_t col, uint16_t row) {
    ev(fx, MOUSE_DRAG, MOUSE_BUTTON_LEFT, 0, col, row);
}

static void release_at(Fx* fx, uint16_t col, uint16_t row) {
    ev(fx, MOUSE_RELEASE, MOUSE_BUTTON_LEFT, 0, col, row);
}

static void click_at(Fx* fx, uint8_t mods, uint16_t col, uint16_t row) {
    fx->now += CLICK_GAP_NS;
    press_at(fx, mods, col, row);
    release_at(fx, col, row);
    fx_render(fx);
}

static void double_click_at(Fx* fx, uint16_t col, uint16_t row) {
    fx->now += CLICK_GAP_NS;
    press_at(fx, 0, col, row);
    release_at(fx, col, row);
    fx->now += CLICK_GAP_NS / 10U;
    press_at(fx, 0, col, row);
    release_at(fx, col, row);
    fx_render(fx);
}

static void wheel_at(Fx* fx, bool down, uint16_t col, uint16_t row) {
    ev(fx, down ? MOUSE_WHEEL_DOWN : MOUSE_WHEEL_UP, MOUSE_BUTTON_NONE, 0, col, row);
    fx_render(fx);
}

static uint64_t row_text(const Fx* fx, uint16_t row, char* out, uint64_t cap) {
    uint64_t len = 0;
    for (uint16_t c = 0; c < cell_grid_cols(fx->grid); c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        for (uint64_t i = 0; i < b.len && len + 1U < cap; i += 1U) {
            out[len] = (char)b.ptr[i];
            len += 1U;
        }
    }
    out[len] = 0;
    return len;
}

static bool row_has(const Fx* fx, uint16_t row, const char* needle) {
    char buf[1024];
    (void)row_text(fx, row, buf, sizeof(buf));
    return strstr(buf, needle) != nullptr;
}

static int32_t find_col(const Fx* fx, uint16_t row, const char* needle) {
    char buf[1024];
    (void)row_text(fx, row, buf, sizeof(buf));
    const char* at = strstr(buf, needle);
    return at == nullptr ? -1 : (int32_t)(at - buf);
}

static bool file_path_ends_with(Fx* fx, const char* suffix) {
    ByteSlice path = buffer_file_path(fx_buf(fx));
    return slice_ends_with(path, slice_from_cstr(suffix));
}

static Selection primary_sel(const Fx* fx) {
    return sel_set_primary(fx_view_c(fx)->sel);
}

static InputEvent parse_one(const char* bytes, uint64_t len, bool* got) {
    InputParser* parser = nullptr;
    TEST_ASSERT(input_parser_create(allocator_heap(), &parser) == STATUS_OK);
    TEST_ASSERT(
        input_parser_push(parser, slice_from_parts((const uint8_t*)bytes, len)) == STATUS_OK
    );
    InputEvent out = { 0 };
    TEST_ASSERT(input_parser_next(parser, &out, got) == STATUS_OK);
    input_parser_destroy(parser);
    return out;
}

static void expect_mouse(
    const char* seq,
    MouseAction action,
    MouseButton button,
    uint8_t mods,
    uint32_t col,
    uint32_t row
) {
    bool got = false;
    InputEvent e = parse_one(seq, strlen(seq), &got);
    TEST_ASSERT(got && e.kind == INPUT_EVENT_MOUSE);
    TEST_ASSERT(
        e.as.mouse.action == action && e.as.mouse.button == button && e.as.mouse.mods == mods
    );
    TEST_ASSERT(e.as.mouse.column == col && e.as.mouse.row == row);
}

static void expect_dropped(const char* seq) {
    bool got = false;
    InputEvent e = parse_one(seq, strlen(seq), &got);
    TEST_ASSERT(!got || e.kind != INPUT_EVENT_MOUSE);
}

static void test_parser_decodes_sgr_mouse(void) {
    expect_mouse("\x1b[<0;1;1M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, 0, 0, 0);
    expect_mouse("\x1b[<0;12;7m", MOUSE_RELEASE, MOUSE_BUTTON_LEFT, 0, 11, 6);
    expect_mouse("\x1b[<1;3;4M", MOUSE_PRESS, MOUSE_BUTTON_MIDDLE, 0, 2, 3);
    expect_mouse("\x1b[<2;3;4M", MOUSE_PRESS, MOUSE_BUTTON_RIGHT, 0, 2, 3);
    expect_mouse("\x1b[<32;9;9M", MOUSE_DRAG, MOUSE_BUTTON_LEFT, 0, 8, 8);
    expect_mouse("\x1b[<34;9;9M", MOUSE_DRAG, MOUSE_BUTTON_RIGHT, 0, 8, 8);
    expect_mouse("\x1b[<35;9;9M", MOUSE_MOVE, MOUSE_BUTTON_NONE, 0, 8, 8);
    expect_mouse("\x1b[<64;5;5M", MOUSE_WHEEL_UP, MOUSE_BUTTON_NONE, 0, 4, 4);
    expect_mouse("\x1b[<65;5;5M", MOUSE_WHEEL_DOWN, MOUSE_BUTTON_NONE, 0, 4, 4);
    expect_mouse("\x1b[<66;5;5M", MOUSE_WHEEL_LEFT, MOUSE_BUTTON_NONE, 0, 4, 4);
    expect_mouse("\x1b[<67;5;5M", MOUSE_WHEEL_RIGHT, MOUSE_BUTTON_NONE, 0, 4, 4);
    expect_mouse("\x1b[<4;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_SHIFT, 1, 1);
    expect_mouse("\x1b[<8;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_ALT, 1, 1);
    expect_mouse("\x1b[<16;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_CTRL, 1, 1);
    expect_mouse(
        "\x1b[<28;2;2M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, KEY_MOD_SHIFT | KEY_MOD_ALT | KEY_MOD_CTRL,
        1, 1
    );
    expect_mouse("\x1b[<72;2;2M", MOUSE_WHEEL_UP, MOUSE_BUTTON_NONE, KEY_MOD_ALT, 1, 1);
    expect_mouse("\x1b[<0;65536;65536M", MOUSE_PRESS, MOUSE_BUTTON_LEFT, 0, 65535, 65535);
}

static void test_parser_drops_malformed_mouse(void) {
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
    TEST_ASSERT(input_parser_create(allocator_heap(), &parser) == STATUS_OK);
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

static uint32_t next_rand(uint32_t* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state >> 8;
}

static void test_parser_mouse_fuzz(void) {
    static const char SEEDS[][24] = {
        "\x1b[<0;10;5M",  "\x1b[<35;1;1M",    "\x1b[<64;99;99M", "\x1b[<0;0;0M",
        "\x1b[<999;1;1M", "\x1b[<0;70000;1M", "\x1b[<;;M",       "\x1b[<0;1;1;1;1;1;1;1;1;1M",
        "\x1b[<",         "\x1b[<0;",
    };
    uint32_t state = 12345U;
    InputParser* parser = nullptr;
    TEST_ASSERT(input_parser_create(allocator_heap(), &parser) == STATUS_OK);
    uint64_t events = 0;
    for (uint32_t round = 0; round < 4000U; round += 1U) {
        uint8_t chunk[64];
        uint32_t len = 0;
        uint32_t pieces = 1U + next_rand(&state) % 3U;
        for (uint32_t p = 0; p < pieces && len + 24U < sizeof(chunk); p += 1U) {
            const char* seed = SEEDS[next_rand(&state) % (sizeof(SEEDS) / sizeof(SEEDS[0]))];
            uint32_t seed_len = (uint32_t)strlen(seed);
            for (uint32_t i = 0; i < seed_len; i += 1U) {
                uint8_t b = (uint8_t)seed[i];
                if (next_rand(&state) % 11U == 0U) {
                    b = (uint8_t)next_rand(&state);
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

static void test_mouse_events_are_ignored_out_of_grid_or_disabled(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "hello world\n", TALL, 40);
    FX_SELS(&fx, fwd(0, 1));
    press_at(&fx, 0, 5000, 3);
    press_at(&fx, 0, 3, 5000);
    press_at(&fx, 0, 40, 0);
    press_at(&fx, 0, 0, TALL);
    ev(&fx, MOUSE_WHEEL_DOWN, MOUSE_BUTTON_NONE, 0, 65535, 65535);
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

static void test_click_places_cursor_at_every_width(void) {
    for (uint32_t w = 0; w < WIDTH_COUNT; w += 1U) {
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

static void test_click_with_line_numbers_and_wide_chars(void) {
    Fx fx = { 0 };
    mouse_fixture(
        &fx,
        "a\xE4\xB8\xAD"
        "b\nxyz\n",
        TALL, 40
    );
    fx_view(&fx)->cfg.show_line_numbers = true;
    fx_render(&fx);
    uint16_t gutter = layout_gutter_width(fx_buf(&fx), &fx_view(&fx)->cfg, 40);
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

static void test_drag_extends_selection_both_directions(void) {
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

static void test_double_click_selects_word_and_alt_click_adds_cursor(void) {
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

static void test_click_in_insert_mode_commits_and_moves(void) {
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

static void test_wheel_scrolls_without_losing_the_cursor(void) {
    Fx fx = { 0 };
    char text[600] = { 0 };
    for (uint32_t i = 0; i < 40U; i += 1U) {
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
    for (uint32_t i = 0; i < 40U; i += 1U) {
        wheel_at(&fx, true, 5, 2);
    }
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte == buffer_total_bytes(fx_buf(&fx)));
    fx_destroy(&fx);
}

static void test_wheel_scrolls_wrapped_lines_in_rows(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGH\nnext\n", 6, 8);
    TEST_ASSERT(row_has(&fx, 0, "abcdefgh"));
    wheel_at(&fx, true, 1, 1);
    TEST_ASSERT(row_has(&fx, 0, "yz012345"));
    uint64_t before = fx_view(&fx)->anchor.top_visual_row;
    TEST_ASSERT(before == 3U);
    wheel_at(&fx, false, 1, 1);
    TEST_ASSERT(fx_view(&fx)->anchor.top_visual_row == 0U);
    fx_destroy(&fx);
}

static void test_wheel_targets_the_view_under_the_pointer(void) {
    Fx fx = { 0 };
    char text[600] = { 0 };
    for (uint32_t i = 0; i < 40U; i += 1U) {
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
    uint16_t col = u16_from_u32((uint32_t)ov->rect.x + 2U);
    wheel_at(&fx, true, col, 1);
    TEST_ASSERT(ws_view_const(fx.ws, other)->anchor.top_line_byte > 0);
    TEST_ASSERT(ws_view_const(fx.ws, focused)->anchor.top_line_byte == 0);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), focused));
    fx_destroy(&fx);
}

static void test_click_focuses_the_view_under_the_pointer(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "one two\nthree\n", TALL, 41);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    ViewId first = session_focus(fx.ws->session);
    ViewId second = ws_view_cycle(fx.ws, first, true);
    const View* sv = ws_view_const(fx.ws, second);
    click_at(&fx, 0, u16_from_u32((uint32_t)sv->rect.x + 4U), 0);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), second));
    FX_SELS(&fx, fwd(4, 5));
    const View* fv = ws_view_const(fx.ws, first);
    click_at(&fx, 0, u16_from_u32((uint32_t)fv->rect.x + 1U), 1);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), first));
    FX_SELS(&fx, fwd(9, 10));
    fx_destroy(&fx);
}

static void test_split_border_drag_resizes(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "one\n", TALL, 41);
    keys(&fx, ":vs<CR>");
    fx_render(&fx);
    SplitId root = session_root(fx.ws->session);
    const SplitNode* node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->kind == SPLIT_VERTICAL && node->has_border);
    uint16_t border = node->border_x;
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

static void test_horizontal_split_edge_drag_resizes(void) {
    Fx fx = { 0 };
    mouse_fixture(&fx, "one\n", 20, 40);
    keys(&fx, ":sp<CR>");
    fx_render(&fx);
    SplitId root = session_root(fx.ws->session);
    const SplitNode* node = ws_split_node_const(fx.ws, root);
    TEST_ASSERT(node->kind == SPLIT_HORIZONTAL);
    const SplitNode* first = ws_split_node_const(fx.ws, node->first);
    uint16_t status_row = u16_from_u32((uint32_t)first->rect.y + first->rect.h - 1U);
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 10, status_row);
    drag_to(&fx, 10, 5);
    first = ws_split_node_const(fx.ws, ws_split_node_const(fx.ws, root)->first);
    TEST_ASSERT(first->rect.h == 6U);
    release_at(&fx, 10, 5);
    fx_destroy(&fx);
}

static void test_picker_click_selects_and_double_click_accepts(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "alpha.txt", "a\n");
    tmp_write(&t, "beta.txt", "b\n");
    tmp_write(&t, "gamma.txt", "g\n");
    for (uint32_t w = 0; w < WIDTH_COUNT; w += 1U) {
        Fx fx = { 0 };
        mouse_fixture(&fx, "", 24, u16_from_u32(WIDTHS[w]));
        TEST_ASSERT(picker_open_files(fx.ws, fx.frame, slice_from_cstr(t.dir)) == STATUS_OK);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
        fx_render(&fx);
        uint32_t matches = picker_match_count(&fx.ws->picker);
        TEST_ASSERT(matches == 3U);
        int32_t at = -1;
        uint16_t target_row = 0;
        for (uint16_t r = 0; r < 24U && at < 0; r += 1U) {
            if (find_col(&fx, r, "beta.txt") >= 0) {
                at = find_col(&fx, r, "beta.txt");
                target_row = r;
            }
        }
        TEST_ASSERT(at >= 0);
        fx.now += CLICK_GAP_NS;
        press_at(&fx, 0, u16_from_u32((uint32_t)at + 2U), target_row);
        release_at(&fx, 0, target_row);
        fx_render(&fx);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
        TEST_ASSERT(fx.ws->picker.selected == 1U);
        press_at(&fx, 0, 0, 0);
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER && fx.ws->picker.selected == 1U);
        double_click_at(&fx, u16_from_u32((uint32_t)at + 2U), target_row);
        TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
        TEST_ASSERT(file_path_ends_with(&fx, "beta.txt"));
        fx_destroy(&fx);
    }
    tmp_remove(&t);
}

static void test_tabline_click_focus_and_close(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "one.rs", "1\n");
    tmp_write(&t, "two.rs", "2\n");
    tmp_write(&t, "three.rs", "3\n");
    for (uint32_t w = 0; w < WIDTH_COUNT; w += 1U) {
        for (uint32_t icons = 0; icons < 2U; icons += 1U) {
            Fx fx = { 0 };
            mouse_fixture(&fx, "", TALL, u16_from_u32(WIDTHS[w]));
            modern_look(&fx, icons != 0);
            open_in(&fx, &t, "one.rs");
            open_in(&fx, &t, "two.rs");
            open_in(&fx, &t, "three.rs");
            fx_render(&fx);
            TEST_ASSERT(fx.ws->view_dims.top_rows == 1U);
            if (WIDTHS[w] >= 80U) {
                int32_t col = find_col(&fx, 0, "one.rs");
                TEST_ASSERT(col >= 0);
                click_at(&fx, 0, u16_from_u32((uint32_t)col + 1U), 0);
                TEST_ASSERT(file_path_ends_with(&fx, "one.rs"));
                col = find_col(&fx, 0, "two.rs");
                click_at(&fx, 0, u16_from_u32((uint32_t)col + 1U), 0);
                TEST_ASSERT(file_path_ends_with(&fx, "two.rs"));
            }
            uint32_t before = ws_buffer_count(fx.ws);
            u64 count = hit_map_count(fx.ws->mouse.hits);
            u32 closes = 0;
            for (u64 i = 0; i < count; i += 1U) {
                HitRegion region = { 0 };
                TEST_ASSERT(hit_map_at(fx.ws->mouse.hits, i, &region));
                closes += region.kind == HIT_TAB_CLOSE ? 1U : 0U;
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

static void test_tree_click_selects_and_opens(void) {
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
    int32_t sub_row = -1;
    int32_t top_row = -1;
    for (uint16_t r = 0; r < 20U; r += 1U) {
        char buf[256];
        (void)row_text(&fx, r, buf, sizeof(buf));
        if (strstr(buf, "sub") != nullptr && sub_row < 0) {
            sub_row = r;
        }
        if (strstr(buf, "top.txt") != nullptr && top_row < 0) {
            top_row = r;
        }
    }
    TEST_ASSERT(sub_row >= 0 && top_row >= 0);
    click_at(&fx, 0, 4, u16_from_u32((uint32_t)sub_row));
    TEST_ASSERT(fx.ws->tree.focused);
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 3U);
    fx_render(&fx);
    int32_t inner_row = -1;
    for (uint16_t r = 0; r < 20U; r += 1U) {
        if (row_has(&fx, r, "inner.txt")) {
            inner_row = r;
        }
    }
    TEST_ASSERT(inner_row == sub_row + 1);
    click_at(&fx, 0, 4, u16_from_u32((uint32_t)inner_row));
    TEST_ASSERT(file_path_ends_with(&fx, "inner.txt"));
    TEST_ASSERT(!fx.ws->tree.focused);
    wheel_at(&fx, true, 3, 5);
    click_at(&fx, 0, 50, 3);
    TEST_ASSERT(!fx.ws->tree.focused);
    fx_destroy(&fx);
    tmp_remove(&t);
}

static bool find_hit(const Fx* fx, HitKind kind, uint32_t index, ViewRect* out) {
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

static void test_completion_popup_click_selects_and_double_click_accepts(void) {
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

static void test_command_prompt_popup_click(void) {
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
    uint64_t typed = byte_buffer_length(fx.ws->prompt.text);
    press_at(&fx, 0, 2, 0);
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && fx.ws->prompt.match_idx == 1U);
    FX_SELS(&fx, fwd(0, 1));
    double_click_at(&fx, second.x + 2U, second.y);
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && !fx.ws->prompt.completing);
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) >= typed);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_statusline_diag_click_opens_diagnostics(void) {
    for (uint32_t w = 0; w < WIDTH_COUNT; w += 1U) {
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
        uint16_t status_row = u16_from_u32((uint32_t)TALL - 1U);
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

static void test_dirty_tab_close_needs_a_second_click(void) {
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
    uint32_t before = ws_buffer_count(fx.ws);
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

static bool is_hint_cell(const Fx* fx, uint16_t row, uint16_t col) {
    const Cell* cell = cell_grid_at(fx->grid, row, col);
    return (cell->attrs & CELL_ATTR_ITALIC) != 0
           && color_eq(cell->fg, theme_role_color(fx->ws->theme, THEME_ROLE_INLAY_HINT_FG));
}

static void expect_clicks_match_render(Fx* fx, ViewId id, ViewRect text_area) {
    uint32_t checked = 0;
    const View* v = ws_view_const(fx->ws, id);
    uint16_t gutter =
        layout_gutter_width(ws_buffer_const(fx->ws, v->buffer)->buf, &v->cfg, text_area.w);
    for (uint16_t row = text_area.y; row < text_area.y + text_area.h; row += 1U) {
        for (uint16_t col = u16_from_u32((uint32_t)text_area.x + gutter);
             col < text_area.x + text_area.w; col += 1U) {
            fx_render(fx);
            const Cell* cell = cell_grid_at(fx->grid, row, col);
            ByteSlice glyph = cell_grid_cell_bytes(fx->grid, cell);
            bool real_glyph = glyph.len > 0 && !slice_eq(glyph, slice_from_cstr(" "))
                              && !is_hint_cell(fx, row, col);
            if (!real_glyph) {
                continue;
            }
            click_at(fx, 0, col, row);
            TEST_ASSERT(fx->cursor.visible);
            bool same_cell = fx->cursor.row == row && fx->cursor.col == col;
            bool wide_second =
                col > text_area.x && fx->cursor.row == row && fx->cursor.col + 1U == col
                && cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, col)).len == 0;
            TEST_ASSERT(same_cell || wide_second);
            checked += 1U;
        }
    }
    TEST_ASSERT(checked > 0);
}

static void add_hint(Fx* fx, uint64_t byte, const char* text) {
    LspHints* h = lsp_doc_hints_mut(fx_slot(fx)->lsp);
    TEST_ASSERT(lsp_hints_push(h, byte, slice_from_cstr(text)) == STATUS_OK);
}

static void test_clicks_agree_with_render_on_wrapped_hinted_wide_text(void) {
    static const uint32_t SIZES[] = { 8, 13, 24, 40 };
    for (uint32_t w = 0; w < sizeof(SIZES) / sizeof(SIZES[0]); w += 1U) {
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
        ViewRect area = { 0, 0, u16_from_u32(SIZES[w]), u16_from_u32((uint32_t)TALL - 2U) };
        expect_clicks_match_render(&fx, session_focus(fx.ws->session), area);
        fx_destroy(&fx);
    }
}

static void test_clicks_agree_with_render_with_tree_and_splits(void) {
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
    for (uint32_t i = 0; i < 2U; i += 1U) {
        const View* v = ws_view_const(fx.ws, order[i]);
        ViewRect area = { v->rect.x, v->rect.y, v->rect.w, u16_from_u32((uint32_t)v->rect.h - 1U) };
        expect_clicks_match_render(&fx, order[i], area);
        TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), order[i]));
    }
    fx_destroy(&fx);
    tmp_remove(&t);
}

static void test_drag_past_the_edge_autoscrolls(void) {
    Fx fx = { 0 };
    char text[600] = { 0 };
    for (uint32_t i = 0; i < 40U; i += 1U) {
        char line[16];
        test_fmt(line, sizeof(line), "line%02u\n", i);
        strcat(text, line);
    }
    mouse_fixture(&fx, text, 10, 40);
    fx.now += CLICK_GAP_NS;
    press_at(&fx, 0, 2, 3);
    uint64_t before = fx_view(&fx)->anchor.top_line_byte;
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

static void test_wheel_in_picker_and_prompt_modes(void) {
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

static void test_mouse_keeps_only_the_focused_view_selection_in_normal_mode(void) {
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
    click_at(&fx, 0, u16_from_u32((uint32_t)sv->rect.x + 2U), 0);
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), second));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!fx_slot(&fx)->group_open);
    fx_destroy(&fx);
}

typedef struct {
    int32_t master;
} Pty;

static bool pty_open(Pty* pty, char* slave_name, uint64_t cap) {
    pty->master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (pty->master < 0) {
        return false;
    }
    int32_t unlock = 0;
    uint32_t number = 0;
    if (ioctl(pty->master, TIOCSPTLCK, &unlock) != 0
        || ioctl(pty->master, TIOCGPTN, &number) != 0) {
        close(pty->master);
        return false;
    }
    test_fmt(slave_name, cap, "/dev/pts/%u", number);
    return true;
}

typedef enum : uint8_t {
    PTY_SCENARIO_EXIT = 0,
    PTY_SCENARIO_SUSPEND,
    PTY_SCENARIO_CRASH,
    PTY_SCENARIO_TOGGLE,
} PtyScenario;

static void pty_child(const char* slave_name, PtyScenario scenario) {
    TEST_ASSERT(setsid() > 0);
    int32_t slave = open(slave_name, O_RDWR);
    TEST_ASSERT(slave >= 0);
    TEST_ASSERT(ioctl(slave, TIOCSCTTY, 0) == 0);
    TtySession* tty = nullptr;
    if (tty_create(allocator_heap(), &tty) != STATUS_OK || tty_open(tty) != STATUS_OK
        || tty_set_mouse(tty, true) != STATUS_OK) {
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
        if (tty_set_mouse(tty, false) != STATUS_OK || tty_set_mouse(tty, false) != STATUS_OK
            || tty_set_mouse(tty, true) != STATUS_OK) {
            tty_destroy(tty);
            _exit(13);
        }
        tty_destroy(tty);
        _exit(0);
    }
    _exit(14);
}

static uint64_t pty_collect(const Pty* pty, pid_t child, char* out, uint64_t cap) {
    uint64_t len = 0;
    int32_t status = 0;
    bool done = false;
    for (uint32_t spin = 0; spin < 400U && !done; spin += 1U) {
        pid_t waited = waitpid(child, &status, WNOHANG | WUNTRACED);
        if (waited == child && WIFSTOPPED(status)) {
            kill(child, SIGCONT);
        } else if (waited == child) {
            done = true;
        }
        int64_t n = 0;
        int32_t flags = fcntl(pty->master, F_GETFL, 0);
        fcntl(pty->master, F_SETFL, flags | O_NONBLOCK);
        while ((n = read(pty->master, out + len, cap - len - 1U)) > 0) {
            len += (uint64_t)n;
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

static const char* find_seq(const char* hay, uint64_t len, const char* needle, uint32_t nth) {
    uint64_t n = strlen(needle);
    uint32_t seen = 0;
    for (uint64_t i = 0; i + n <= len; i += 1U) {
        if (memcmp(hay + i, needle, n) == 0) {
            if (seen == nth) {
                return hay + i;
            }
            seen += 1U;
        }
    }
    return nullptr;
}

static void run_pty_scenario(
    PtyScenario scenario,
    char* out,
    uint64_t cap,
    uint64_t* out_len,
    int32_t* out_status,
    bool* out_skipped
) {
    Pty pty = { 0 };
    char slave_name[64];
    *out_skipped = !pty_open(&pty, slave_name, sizeof(slave_name));
    if (*out_skipped) {
        return;
    }
    pid_t child = fork();
    TEST_ASSERT(child >= 0);
    if (child == 0) {
        pty_child(slave_name, scenario);
    }
    *out_len = pty_collect(&pty, child, out, cap);
    int32_t status = 0;
    (void)waitpid(child, &status, WNOHANG);
    *out_status = status;
    close(pty.master);
}

static void test_terminal_mode_sequences_on_start_exit_suspend_crash(void) {
    char out[4096];
    uint64_t len = 0;
    int32_t status = 0;
    bool skipped = false;
    run_pty_scenario(PTY_SCENARIO_EXIT, out, sizeof(out), &len, &status, &skipped);
    if (skipped) {
        fprintf(stderr, "SKIP: no pseudo-terminal available\n");
        return;
    }
    const char* on = find_seq(out, len, "\x1b[?1000h\x1b[?1002h\x1b[?1006h", 0);
    const char* off = find_seq(out, len, "\x1b[?1006l\x1b[?1002l\x1b[?1000l", 0);
    TEST_ASSERT(on != nullptr && off != nullptr && on < off);
    const char* leave = find_seq(out, len, "\x1b[?1049l", 0);
    TEST_ASSERT(leave != nullptr && off < leave);

    run_pty_scenario(PTY_SCENARIO_SUSPEND, out, sizeof(out), &len, &status, &skipped);
    on = find_seq(out, len, "\x1b[?1006h", 0);
    const char* suspend_off = find_seq(out, len, "\x1b[?1006l", 0);
    const char* resume_on = find_seq(out, len, "\x1b[?1006h", 1);
    const char* final_off = find_seq(out, len, "\x1b[?1006l", 1);
    TEST_ASSERT(on != nullptr && suspend_off != nullptr && resume_on != nullptr);
    TEST_ASSERT(on < suspend_off && suspend_off < resume_on && resume_on < final_off);

    run_pty_scenario(PTY_SCENARIO_CRASH, out, sizeof(out), &len, &status, &skipped);
    on = find_seq(out, len, "\x1b[?1006h", 0);
    off = find_seq(out, len, "\x1b[?1006l\x1b[?1002l\x1b[?1000l", 0);
    TEST_ASSERT(on != nullptr && off != nullptr && on < off);

    run_pty_scenario(PTY_SCENARIO_TOGGLE, out, sizeof(out), &len, &status, &skipped);
    TEST_ASSERT(find_seq(out, len, "\x1b[?1000h", 0) != nullptr);
    TEST_ASSERT(find_seq(out, len, "\x1b[?1000l", 0) != nullptr);
    TEST_ASSERT(find_seq(out, len, "\x1b[?1000h", 1) != nullptr);
    TEST_ASSERT(find_seq(out, len, "\x1b[?1000l", 1) != nullptr);
    TEST_ASSERT(find_seq(out, len, "\x1b[?1000h", 2) == nullptr);
}

int main(void) {
    const TestCase cases[] = {
        { "parser_decodes_sgr_mouse", test_parser_decodes_sgr_mouse },
        { "parser_drops_malformed_mouse", test_parser_drops_malformed_mouse },
        { "parser_mouse_fuzz", test_parser_mouse_fuzz },
        { "ignored_out_of_grid_or_disabled",
          test_mouse_events_are_ignored_out_of_grid_or_disabled },
        { "click_places_cursor", test_click_places_cursor_at_every_width },
        { "click_gutter_wide", test_click_with_line_numbers_and_wide_chars },
        { "drag_extends", test_drag_extends_selection_both_directions },
        { "double_click_and_alt_click", test_double_click_selects_word_and_alt_click_adds_cursor },
        { "click_in_insert", test_click_in_insert_mode_commits_and_moves },
        { "wheel_scrolls", test_wheel_scrolls_without_losing_the_cursor },
        { "wheel_wrapped", test_wheel_scrolls_wrapped_lines_in_rows },
        { "wheel_other_view", test_wheel_targets_the_view_under_the_pointer },
        { "click_focuses_view", test_click_focuses_the_view_under_the_pointer },
        { "border_drag", test_split_border_drag_resizes },
        { "edge_drag", test_horizontal_split_edge_drag_resizes },
        { "picker_click", test_picker_click_selects_and_double_click_accepts },
        { "tabline_click", test_tabline_click_focus_and_close },
        { "tree_click", test_tree_click_selects_and_opens },
        { "completion_popup_click", test_completion_popup_click_selects_and_double_click_accepts },
        { "prompt_popup_click", test_command_prompt_popup_click },
        { "statusline_diag_click", test_statusline_diag_click_opens_diagnostics },
        { "dirty_tab_close", test_dirty_tab_close_needs_a_second_click },
        { "clicks_agree_with_render", test_clicks_agree_with_render_on_wrapped_hinted_wide_text },
        { "clicks_with_tree_and_splits", test_clicks_agree_with_render_with_tree_and_splits },
        { "drag_autoscroll", test_drag_past_the_edge_autoscrolls },
        { "wheel_picker_prompt", test_wheel_in_picker_and_prompt_modes },
        { "click_leaves_insert", test_mouse_keeps_only_the_focused_view_selection_in_normal_mode },
        { "terminal_mode_sequences", test_terminal_mode_sequences_on_start_exit_suspend_crash },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
