/*
 * author: Walter Linhares
 * created: 2026-10-25
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "keymap.h"
#include "render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>

constexpr u16 ROWS = 8;
constexpr u16 COLS = 41;

/**
 * find a text slice inside one rendered row region.
 *
 * @param fx workspace fixture containing the rendered grid
 * @param row rendered row to inspect
 * @param x0 first included column
 * @param x1 excluded end column
 * @param needle text to find
 * @return whether the rendered region contains the requested text
 */
static bool region_contains(const Fx* fx, u16 row, u16 x0, u16 x1, const char* needle) {
    u8 text[256];
    u64 used = 0;
    for (u16 col = x0; col < x1 && used < sizeof(text); col += 1U) {
        ByteSlice cell = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, col));
        if (cell.len == 1) {
            text[used] = cell.ptr[0];
        } else {
            text[used] = '?';
        }
        used += 1U;
    }
    ByteSlice hay = slice_from_parts(text, used);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 offset = 0; offset + want.len <= hay.len; offset += 1U) {
        if (slice_eq(slice_sub(hay, offset, offset + want.len), want)) {
            return true;
        }
    }
    return false;
}

/**
 * return the number of views in a workspace fixture.
 *
 * @param fx fixture whose workspace is counted
 * @return live workspace view count
 */
static u32 view_count(const Fx* fx) {
    return ws_view_count(fx->ws);
}

/** verify default prefixes reserve the picker and window key bindings. */
static void test_bindings(void) {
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

/** verify window prefixes create vertical and horizontal splits. */
static void test_split_keys(void) {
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

/** verify directional and cyclic window focus commands. */
static void test_focus_keys(void) {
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

/** verify close and only commands preserve the focused view. */
static void test_close_keys(void) {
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

/** verify closing a dirty buffer view does not quit the workspace. */
static void test_dirty_close(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "<C-w>vix<Esc><C-w>q");
    TEST_ASSERT(view_count(&fx) == 1 && !fx.ws->modal.quit_requested);
    TEST_ASSERT(ws_focused_dirty(fx.ws));
    fx_destroy(&fx);
}

/** verify closing the final dirty view requires confirmation. */
static void test_last_close(void) {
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

/** verify unbound and cancelled prefixes clear pending command state. */
static void test_cancel_prefix(void) {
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

/** verify window key commands do not act during insert mode. */
static void test_insert_keys(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "i<C-w>v");
    TEST_ASSERT(view_count(&fx) == 1);
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    keys(&fx, "<Esc>");
    FX_TEXT(&fx, "vhello\n");
    fx_destroy(&fx);
}

/** verify changing focus clears pending count and register state. */
static void test_focus_pending(void) {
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

/** verify each split view retains an independent selection. */
static void test_view_selection(void) {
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

/** verify vertical split borders and status rows render in both views. */
static void test_vertical_render(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nworld\n", ROWS, COLS);
    keys(&fx, "<C-w>v");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    for (u16 r = 0; r < ROWS; r += 1U) {
        TEST_ASSERT(fx_cell_is(&fx, r, 20, "\xE2\x94\x82"));
        TEST_ASSERT(color_eq(
            cell_grid_at(fx.grid, r, 20)->fg, theme_role_color(theme, THEME_ROLE_BORDER_FG)
        ));
    }
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "hello"));
    TEST_ASSERT(fx_cell_is(&fx, 0, 21, "h") && fx_cell_is(&fx, 0, 22, "e"));
    TEST_ASSERT(fx_cell_is(&fx, 1, 21, "w"));

    u16 status = ROWS - 1U;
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

/** verify horizontal splits render independent status rows. */
static void test_horizontal_render(void) {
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

/** verify unfocused selections use the secondary cursor color. */
static void test_secondary_colors(void) {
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

/** verify edits appear in both views with matching dirty status. */
static void test_edit_render(void) {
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

/** verify split views scroll independently to their own cursors. */
static void test_cursor_scroll(void) {
    char text[200];
    u32 used = 0;
    for (u32 line = 0; line < 30; line += 1U) {
        text[used] = static_cast(char, 'a' + (line % 26U));
        used += 1U;
        text[used] = '\n';
        used += 1U;
    }
    text[used] = 0;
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

/** verify rendering remains valid across terminal resize boundaries. */
static void test_resize_render(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", ROWS, COLS);
    keys(&fx, "<C-w>v<C-w>s");
    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 12, 61);
    TEST_ASSERT(cell_grid_create(test_allocator(), 12, 61, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(fx_cell_is(&fx, 0, 30, "\xE2\x94\x82"));
    TEST_ASSERT(fx_cell_is(&fx, 11, 30, "\xE2\x94\x82"));
    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 2, 7);
    TEST_ASSERT(cell_grid_create(test_allocator(), 2, 7, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 1, 1);
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 1, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(!fx.cursor.visible);
    fx_destroy(&fx);
}

/** verify opening multiple files creates named buffers with independent edits. */
static void test_file_buffers(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);
    const char* names[] = { "one.txt", "two.txt" };
    const char* bodies[] = { "first file\n", "second file\n" };
    ByteBuffer* paths[2] = { nullptr, nullptr };
    ByteSlice slices[2];
    for (u32 i = 0; i < 2; i += 1U) {
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &paths[i]) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(paths[i], byte_buffer_slice(dir)) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(paths[i], SLICE_LIT("/")) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(paths[i], slice_from_cstr(names[i])) == STATUS_OK);
        slices[i] = byte_buffer_slice(paths[i]);
        TEST_ASSERT(
            byte_buffer_append(paths[i], slice_from_parts(reinterpret_cast(const u8*, ""), 1))
            == STATUS_OK
        );
        FILE* f = fopen(reinterpret_cast(const char*, byte_buffer_data(paths[i])), "wb");
        TEST_ASSERT(f != nullptr && fputs(bodies[i], f) >= 0 && fclose(f) == 0);
    }

    Fx fx = { 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    TEST_ASSERT(
        ws_create(
            test_allocator(), scratch,
            (WsOpenSpec){ .paths = slices, .count = 2, .rows = ROWS, .cols = 60 }, &fx.ws
        )
        == STATUS_OK
    );
    fx_pin_classic_look(fx.ws);
    TEST_ASSERT(cell_grid_create(test_allocator(), ROWS, 60, &fx.grid) == STATUS_OK);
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
    for (u32 i = 0; i < 2; i += 1U) {
        TEST_ASSERT(fs_unlink(scratch, slices[i]) == STATUS_OK);
        byte_buffer_destroy(paths[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** run each registered workspace ui case once. */
int main(void) {
    static const TestCase cases[] = {
        { "default_bindings_reserve_picker_keys", test_bindings },
        { "window_split_commands", test_split_keys },
        { "window_focus_commands", test_focus_keys },
        { "window_close_and_only", test_close_keys },
        { "closing_a_view_of_a_dirty_buffer_does_not_quit", test_dirty_close },
        { "closing_last_view_uses_dirty_confirmation", test_last_close },
        { "unbound_and_cancelled_prefixes_leave_no_state", test_cancel_prefix },
        { "window_commands_are_ignored_in_insert_mode", test_insert_keys },
        { "focus_change_clears_pending_state", test_focus_pending },
        { "selection_state_is_per_view", test_view_selection },
        { "vertical_split_renders_border_and_status_rows", test_vertical_render },
        { "horizontal_split_renders_status_row_between_views", test_horizontal_render },
        { "unfocused_view_draws_selections_in_secondary_colors", test_secondary_colors },
        { "edit_in_one_view_shows_in_the_other", test_edit_render },
        { "each_view_scrolls_to_its_own_cursor", test_cursor_scroll },
        { "resize_relayouts_and_renders", test_resize_render },
        { "multiple_files_open_as_buffers", test_file_buffers },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
