/*
 * author: Walter Linhares
 * created: 2026-10-25
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/keymap.h"
#include "editor/render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint16_t ROWS = 8;
constexpr uint16_t COLS = 41;

static bool region_contains(
    const Fx* fx,
    uint16_t row,
    uint16_t x0,
    uint16_t x1,
    const char* needle
) {
    uint8_t text[256];
    uint64_t len = 0;
    for (uint16_t c = x0; c < x1 && len < sizeof(text); c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        text[len] = b.len == 1 ? b.ptr[0] : '?';
        len += 1U;
    }
    ByteSlice hay = slice_from_parts(text, len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static uint32_t view_count(const Fx* fx) {
    return ws_view_count(fx->ws);
}

static void test_default_bindings_reserve_picker_keys(void) {
    Fx fx = { 0 };
    fx_init(&fx, "x");
    const Keymap* km = &fx.ws->keymap;
    KeyChord space = { KEY_CODEPOINT, 0, ' ' };
    KeyChord ctrl_w = { KEY_CODEPOINT, KEY_MOD_CTRL, 'w' };
    TEST_ASSERT(keymap_lookup(km, KEYMAP_NORMAL, space) == ACT_PREFIX_SPACE);
    TEST_ASSERT(keymap_lookup(km, KEYMAP_NORMAL, ctrl_w) == ACT_PREFIX_WINDOW);
    KeyChord f = { KEY_CODEPOINT, 0, 'f' };
    KeyChord b = { KEY_CODEPOINT, 0, 'b' };
    KeyChord w = { KEY_CODEPOINT, 0, 'w' };
    TEST_ASSERT(keymap_lookup(km, KEYMAP_SPACE, f) == ACT_PICKER_FILES);
    TEST_ASSERT(keymap_lookup(km, KEYMAP_SPACE, b) == ACT_PICKER_BUFFERS);
    TEST_ASSERT(keymap_lookup(km, KEYMAP_SPACE, w) == ACT_PREFIX_WINDOW);
    TEST_ASSERT(keymap_lookup(km, KEYMAP_WINDOW, w) == ACT_WIN_NEXT);
    fx_destroy(&fx);
}

static void test_window_split_commands(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nworld\n", ROWS, COLS);
    ViewId first = session_focus(fx.ws->session);
    keys(&fx, "<C-w>v");
    TEST_ASSERT(view_count(&fx) == 2 && !view_id_eq(session_focus(fx.ws->session), first));
    TEST_ASSERT(ws_split_node_const(fx.ws, session_root(fx.ws->session))->kind == SPLIT_VERTICAL);
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    keys(&fx, "<C-w>s");
    TEST_ASSERT(view_count(&fx) == 3);
    TEST_ASSERT(ws_buffer_count(fx.ws) == 1);
    keys(&fx, " wv");
    TEST_ASSERT(view_count(&fx) == 4);
    keys(&fx, " ws");
    TEST_ASSERT(view_count(&fx) == 5);
    keys(&fx, "<C-w><C-v>");
    TEST_ASSERT(view_count(&fx) == 6);
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE && fx.ws->modal.count == 0);
    fx_destroy(&fx);
}

static void test_window_focus_commands(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nworld\n", ROWS, COLS);
    ViewId a = session_focus(fx.ws->session);
    keys(&fx, "<C-w>v");
    ViewId b = session_focus(fx.ws->session);
    keys(&fx, "<C-w>s");
    ViewId c = session_focus(fx.ws->session);
    keys(&fx, "<C-w>h");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), a));
    keys(&fx, "<C-w>l");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), b));
    keys(&fx, "<C-w>j");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), c));
    keys(&fx, "<C-w>k");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), b));
    keys(&fx, "<C-w>k");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), b));
    keys(&fx, "<C-w>w");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), c));
    keys(&fx, "<C-w>w");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), a));
    keys(&fx, " wl");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), b));
    keys(&fx, " w<C-w>");
    TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), c));
    fx_destroy(&fx);
}

static void test_window_close_and_only(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "<C-w>v<C-w>s<C-w>v");
    TEST_ASSERT(view_count(&fx) == 4);
    keys(&fx, "<C-w>q");
    TEST_ASSERT(view_count(&fx) == 3 && !fx.ws->modal.quit_requested);
    keys(&fx, " wq");
    TEST_ASSERT(view_count(&fx) == 2);
    keys(&fx, "<C-w>o");
    TEST_ASSERT(view_count(&fx) == 1 && !fx.ws->modal.quit_requested);
    TEST_ASSERT(ws_split_node_const(fx.ws, session_root(fx.ws->session))->kind == SPLIT_LEAF);
    TEST_ASSERT(fx_view(&fx)->rect.x == 0 && fx_view(&fx)->rect.y == 0);
    TEST_ASSERT(fx_view(&fx)->rect.w == COLS && fx_view(&fx)->rect.h == ROWS);
    keys(&fx, "<C-w>q");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);
}

static void test_closing_a_view_of_a_dirty_buffer_does_not_quit(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "<C-w>vix<Esc><C-w>q");
    TEST_ASSERT(view_count(&fx) == 1 && !fx.ws->modal.quit_requested);
    TEST_ASSERT(ws_focused_dirty(fx.ws));
    fx_destroy(&fx);
}

static void test_closing_last_view_uses_dirty_confirmation(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, 80);
    keys(&fx, "ix<Esc><C-w>q");
    TEST_ASSERT(!fx.ws->modal.quit_requested);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "unsaved changes"));
    keys(&fx, "<C-w>q");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);

    fx_init_sized(&fx, "hello\n", ROWS, 80);
    keys(&fx, "ix<Esc><C-w>q");
    keys(&fx, "l");
    keys(&fx, "<C-w>q");
    TEST_ASSERT(!fx.ws->modal.quit_requested);
    keys(&fx, "<C-w>");
    keys(&fx, "<Esc>");
    keys(&fx, "<C-w>q");
    TEST_ASSERT(!fx.ws->modal.quit_requested);
    keys(&fx, "<C-w>q");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);

    fx_init_sized(&fx, "hello\n", ROWS, 80);
    keys(&fx, "ix<Esc><C-q><C-w>q");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);
}

static void test_unbound_and_cancelled_prefixes_leave_no_state(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, " z");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE && view_count(&fx) == 1);
    keys(&fx, " <Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    keys(&fx, "<C-w>z");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE && view_count(&fx) == 1);
    keys(&fx, " ");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_SPACE);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, " "));
    keys(&fx, "w");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_WINDOW);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    fx_destroy(&fx);
}

static void test_window_commands_are_ignored_in_insert_mode(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "i<C-w>v");
    TEST_ASSERT(view_count(&fx) == 1);
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    keys(&fx, "<Esc>");
    FX_TEXT(&fx, "vhello\n");
    fx_destroy(&fx);
}

static void test_focus_change_clears_pending_state(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "<C-w>v");
    keys(&fx, "3\"a");
    TEST_ASSERT(fx.ws->modal.count == 3 && fx.ws->modal.reg_char == 'a');
    keys(&fx, "<C-w>h");
    TEST_ASSERT(
        fx.ws->modal.count == 0 && fx.ws->modal.reg_char == 0
        && fx.ws->modal.pending == PENDING_NONE
    );
    fx_destroy(&fx);
}

static void test_selection_state_is_per_view(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "one two three\nfour\n", ROWS, COLS);
    keys(&fx, "<C-w>v");
    ViewId b = session_focus(fx.ws->session);
    keys(&fx, "wwj");
    keys(&fx, "<C-w>h");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "e");
    ViewId a = session_focus(fx.ws->session);
    TEST_ASSERT(sel_set_items(ws_view(fx.ws, b)->sel)[0].head > 4);
    TEST_ASSERT(sel_set_items(ws_view(fx.ws, a)->sel)[0].head < 4);
    fx_destroy(&fx);
}

static void test_vertical_split_renders_border_and_status_rows(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nworld\n", ROWS, COLS);
    keys(&fx, "<C-w>v");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    for (uint16_t r = 0; r < ROWS; r += 1U) {
        TEST_ASSERT(fx_cell_is(&fx, r, 20, "\xE2\x94\x82"));
        TEST_ASSERT(color_eq(
            cell_grid_at(fx.grid, r, 20)->fg, theme_role_color(theme, THEME_ROLE_BORDER_FG)
        ));
    }
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "hello"));
    TEST_ASSERT(fx_cell_is(&fx, 0, 21, "h") && fx_cell_is(&fx, 0, 22, "e"));
    TEST_ASSERT(fx_cell_is(&fx, 1, 21, "w"));

    uint16_t status = ROWS - 1U;
    TEST_ASSERT(region_contains(&fx, status, 0, 20, "[No Name]"));
    TEST_ASSERT(region_contains(&fx, status, 21, 41, "[No Name]"));
    TEST_ASSERT(region_contains(&fx, status, 21, 41, "NOR"));
    TEST_ASSERT(!region_contains(&fx, status, 0, 20, "NOR"));
    const Cell* focused = cell_grid_at(fx.grid, status, 25);
    const Cell* unfocused = cell_grid_at(fx.grid, status, 5);
    TEST_ASSERT((focused->attrs & CELL_ATTR_REVERSE) != 0);
    TEST_ASSERT(focused->attrs == theme_status_attrs(theme, true));
    TEST_ASSERT(color_eq(focused->bg, theme_role_color(theme, THEME_ROLE_STATUS_FOCUSED_BG)));
    TEST_ASSERT(unfocused->attrs == theme_status_attrs(theme, false));
    TEST_ASSERT(color_eq(unfocused->bg, theme_role_color(theme, THEME_ROLE_STATUS_UNFOCUSED_BG)));
    TEST_ASSERT(color_eq(unfocused->fg, theme_role_color(theme, THEME_ROLE_STATUS_UNFOCUSED_FG)));
    TEST_ASSERT(!color_eq(unfocused->bg, focused->bg));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.col >= 21 && fx.cursor.row == 0);

    keys(&fx, "<C-w>h");
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.col < 20 && fx.cursor.row == 0);
    TEST_ASSERT(region_contains(&fx, status, 0, 20, "NOR"));
    TEST_ASSERT(!region_contains(&fx, status, 21, 41, "NOR"));
    fx_destroy(&fx);
}

static void test_horizontal_split_renders_status_row_between_views(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "alpha\nbeta\n", 11, 20);
    keys(&fx, "<C-w>s");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "alpha"));
    TEST_ASSERT(fx_row_starts_with(&fx, 5, "alpha"));
    TEST_ASSERT(region_contains(&fx, 4, 0, 20, "[No Name]"));
    TEST_ASSERT(region_contains(&fx, 10, 0, 20, "[No Name]"));
    TEST_ASSERT(!region_contains(&fx, 4, 0, 20, "NOR"));
    TEST_ASSERT(region_contains(&fx, 10, 0, 20, "NOR"));
    TEST_ASSERT(color_eq(
        cell_grid_at(fx.grid, 4, 10)->bg, theme_role_color(theme, THEME_ROLE_STATUS_UNFOCUSED_BG)
    ));
    TEST_ASSERT(cell_grid_at(fx.grid, 10, 10)->attrs == theme_status_attrs(theme, true));
    TEST_ASSERT(!fx_cell_is(&fx, 3, 0, "\xE2\x94\x82"));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 5);
    fx_destroy(&fx);
}

static void test_unfocused_view_draws_selections_in_secondary_colors(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nworld\n", ROWS, COLS);
    keys(&fx, "<C-w>v");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(color_eq(
        cell_grid_at(fx.grid, 0, 0)->bg, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)
    ));
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 21)->bg, theme_role_color(theme, THEME_ROLE_CURSOR_BG))
    );
    fx_destroy(&fx);
}

static void test_edit_in_one_view_shows_in_the_other(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nworld\n", ROWS, COLS);
    keys(&fx, "<C-w>v<C-w>h");
    keys(&fx, "jiABC<Esc>");
    fx_render(&fx);
    TEST_ASSERT(fx_cell_is(&fx, 1, 0, "A"));
    TEST_ASSERT(fx_cell_is(&fx, 1, 21, "A") && fx_cell_is(&fx, 1, 22, "B"));
    TEST_ASSERT(region_contains(&fx, ROWS - 1U, 0, 20, "[+]"));
    TEST_ASSERT(region_contains(&fx, ROWS - 1U, 21, 41, "[+]"));
    TEST_ASSERT(color_eq(
        cell_grid_at(fx.grid, 0, 21)->bg,
        theme_role_color(fx.ws->theme, THEME_ROLE_SECONDARY_CURSOR_BG)
    ));
    fx_destroy(&fx);
}

static void test_each_view_scrolls_to_its_own_cursor(void) {
    char text[200];
    uint32_t n = 0;
    for (uint32_t i = 0; i < 30; i += 1U) {
        text[n++] = (char)('a' + (i % 26U));
        text[n++] = '\n';
    }
    text[n] = 0;
    Fx fx = { 0 };
    fx_init_sized(&fx, text, 6, 21);
    keys(&fx, "<C-w>v");
    keys(&fx, "20j");
    fx_render(&fx);
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte > 0);
    ViewId other = ws_view_cycle(fx.ws, session_focus(fx.ws->session), true);
    TEST_ASSERT(ws_view(fx.ws, other)->anchor.top_line_byte == 0);
    TEST_ASSERT(fx_cell_is(&fx, 0, 0, "a"));
    TEST_ASSERT(!fx_cell_is(&fx, 0, 11, "a"));
    fx_destroy(&fx);
}

static void test_resize_relayouts_and_renders(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "<C-w>v<C-w>s");
    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 12, 61);
    TEST_ASSERT(cell_grid_create(allocator_heap(), 12, 61, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(fx_cell_is(&fx, 0, 30, "\xE2\x94\x82"));
    TEST_ASSERT(fx_cell_is(&fx, 11, 30, "\xE2\x94\x82"));
    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 2, 7);
    TEST_ASSERT(cell_grid_create(allocator_heap(), 2, 7, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 1, 1);
    TEST_ASSERT(cell_grid_create(allocator_heap(), 1, 1, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(!fx.cursor.visible);
    fx_destroy(&fx);
}

static void test_multiple_files_open_as_buffers(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);
    const char* names[] = { "one.txt", "two.txt" };
    const char* bodies[] = { "first file\n", "second file\n" };
    ByteBuffer* paths[2] = { nullptr, nullptr };
    ByteSlice slices[2];
    for (uint32_t i = 0; i < 2; i += 1U) {
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &paths[i]) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(paths[i], byte_buffer_slice(dir)) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(paths[i], SLICE_LIT("/")) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(paths[i], slice_from_cstr(names[i])) == STATUS_OK);
        slices[i] = byte_buffer_slice(paths[i]);
        TEST_ASSERT(byte_buffer_append(paths[i], slice_from_parts((const u8*)"", 1)) == STATUS_OK);
        FILE* f = fopen((const char*)byte_buffer_data(paths[i]), "wb");
        TEST_ASSERT(f != nullptr && fputs(bodies[i], f) >= 0 && fclose(f) == 0);
    }

    Fx fx = { 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    TEST_ASSERT(
        ws_create(
            allocator_heap(), scratch,
            (WsOpenSpec){ .paths = slices, .count = 2, .rows = ROWS, .cols = 60 }, &fx.ws
        )
        == STATUS_OK
    );
    fx_pin_classic_look(fx.ws);
    TEST_ASSERT(cell_grid_create(allocator_heap(), ROWS, 60, &fx.grid) == STATUS_OK);
    fx.ws->options.layout.show_line_numbers = false;
    fx_view(&fx)->cfg.show_line_numbers = false;
    TEST_ASSERT(ws_buffer_count(fx.ws) == 2 && view_count(&fx) == 1);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "first file"));
    TEST_ASSERT(fx_status_contains(&fx, "one.txt"));

    BufferId second = ws_buffer_cycle(fx.ws, fx_view(&fx)->buffer, true);
    keys(&fx, "<C-w>v");
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), second) == STATUS_OK);
    keys(&fx, "ix<Esc>");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "first file"));
    TEST_ASSERT(fx_cell_is(&fx, 0, 30, "x") && fx_cell_is(&fx, 0, 31, "s"));
    TEST_ASSERT(region_contains(&fx, ROWS - 1U, 0, 29, "one.txt"));
    TEST_ASSERT(region_contains(&fx, ROWS - 1U, 30, 60, "two.txt"));
    TEST_ASSERT(region_contains(&fx, ROWS - 1U, 30, 60, "[+]"));
    TEST_ASSERT(!region_contains(&fx, ROWS - 1U, 0, 29, "[+]"));
    TEST_ASSERT(ws_dirty_count(fx.ws) == 1);

    keys(&fx, "<C-s>");
    TEST_ASSERT(ws_dirty_count(fx.ws) == 0);
    TEST_ASSERT(!ws_buffer_dirty(fx.ws, second));
    fx_destroy(&fx);
    for (uint32_t i = 0; i < 2; i += 1U) {
        TEST_ASSERT(fs_unlink(scratch, slices[i]) == STATUS_OK);
        byte_buffer_destroy(paths[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

int main(void) {
    static const TestCase cases[] = {
        { "default_bindings_reserve_picker_keys", test_default_bindings_reserve_picker_keys },
        { "window_split_commands", test_window_split_commands },
        { "window_focus_commands", test_window_focus_commands },
        { "window_close_and_only", test_window_close_and_only },
        { "closing_a_view_of_a_dirty_buffer_does_not_quit",
          test_closing_a_view_of_a_dirty_buffer_does_not_quit },
        { "closing_last_view_uses_dirty_confirmation",
          test_closing_last_view_uses_dirty_confirmation },
        { "unbound_and_cancelled_prefixes_leave_no_state",
          test_unbound_and_cancelled_prefixes_leave_no_state },
        { "window_commands_are_ignored_in_insert_mode",
          test_window_commands_are_ignored_in_insert_mode },
        { "focus_change_clears_pending_state", test_focus_change_clears_pending_state },
        { "selection_state_is_per_view", test_selection_state_is_per_view },
        { "vertical_split_renders_border_and_status_rows",
          test_vertical_split_renders_border_and_status_rows },
        { "horizontal_split_renders_status_row_between_views",
          test_horizontal_split_renders_status_row_between_views },
        { "unfocused_view_draws_selections_in_secondary_colors",
          test_unfocused_view_draws_selections_in_secondary_colors },
        { "edit_in_one_view_shows_in_the_other", test_edit_in_one_view_shows_in_the_other },
        { "each_view_scrolls_to_its_own_cursor", test_each_view_scrolls_to_its_own_cursor },
        { "resize_relayouts_and_renders", test_resize_relayouts_and_renders },
        { "multiple_files_open_as_buffers", test_multiple_files_open_as_buffers },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
