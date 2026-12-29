/*
 * author: Walter Linhares
 * created: 2026-10-19
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "contract_test_util.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "highlight_composite.h"
#include "relex.h"
#include "render.h"
#include "ui/theme.h"
#include "selection/selection.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

constexpr u16 ROWS = 6;
constexpr u16 COLS = 64;
constexpr u16 WIDE_COLS = 40;

/** compare a rendered cell background with the expected theme color. */
static bool bg_is(const Fx* fx, u16 row, u16 column, CellColor color) {
    return color_eq(cell_grid_at(fx->grid, row, column)->bg, color);
}

/** compare a rendered cell foreground with the expected theme color. */
static bool fg_is(const Fx* fx, u16 row, u16 column, CellColor color) {
    return color_eq(cell_grid_at(fx->grid, row, column)->fg, color);
}

/** verify text cells, status content, and hardware cursor placement. */
static void test_text_status_cursor(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\nw\xEF\xBC\xA1z", ROWS, WIDE_COLS);
    keys(&fx, "jl");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "hello"));
    TEST_ASSERT(fx_cell_is(&fx, 1, 0, "w"));
    TEST_ASSERT(fx_cell_is(&fx, 1, 1, "\xEF\xBC\xA1"));
    TEST_ASSERT(cell_grid_at(fx.grid, 1, 1)->width == 2);
    TEST_ASSERT(fx_cell_is(&fx, 1, 3, "z"));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 1 && fx.cursor.col == 1);
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BLOCK_STEADY);
    TEST_ASSERT(fx_status_contains(&fx, "NOR"));
    TEST_ASSERT(fx_status_contains(&fx, "[No Name]"));
    TEST_ASSERT(fx_status_contains(&fx, "2:2"));
    TEST_ASSERT(fx_status_contains(&fx, "1 sel"));
    TEST_ASSERT(!fx_status_contains(&fx, "nowrap"));
    TEST_ASSERT(!fx_status_contains(&fx, "[+]"));
    const Cell* status = cell_grid_at(fx.grid, ROWS - 1U, 0);
    TEST_ASSERT((status->attrs & CELL_ATTR_REVERSE) != 0);
    fx_destroy(&fx);
}

/** verify cursor shape follows normal, selection, and insert modes. */
static void test_cursor_mode(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BLOCK_STEADY);
    keys(&fx, "v");
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BLOCK_STEADY);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "SEL"));
    keys(&fx, "<Esc>i");
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BAR_STEADY);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "INS"));
    keys(&fx, "<Esc>");
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BLOCK_STEADY);
    fx_destroy(&fx);
}

/** verify primary and secondary selections use their distinct theme roles. */
static void test_selection_roles(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello world");
    FX_SET(&fx, 0, fwd(0, 3), fwd(6, 8));
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(bg_is(&fx, 0, 0, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 1, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_CURSOR_BG)));
    TEST_ASSERT(fg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_CURSOR_FG)));
    TEST_ASSERT(bg_is(&fx, 0, 3, color_default()));
    TEST_ASSERT(bg_is(&fx, 0, 5, color_default()));
    TEST_ASSERT(bg_is(&fx, 0, 6, theme_role_color(theme, THEME_ROLE_SECONDARY_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 7, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 8, color_default()));
    TEST_ASSERT(!color_eq(
        theme_role_color(theme, THEME_ROLE_SELECTION_BG),
        theme_role_color(theme, THEME_ROLE_SECONDARY_SELECTION_BG)
    ));
    TEST_ASSERT(!color_eq(
        theme_role_color(theme, THEME_ROLE_CURSOR_BG),
        theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)
    ));
    TEST_ASSERT(fx_cell_is(&fx, 0, 2, "l"));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 0 && fx.cursor.col == 2);

    sel_set_set_primary(fx_view(&fx)->sel, 1);
    fx_render(&fx);
    TEST_ASSERT(bg_is(&fx, 0, 0, theme_role_color(theme, THEME_ROLE_SECONDARY_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 6, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 7, theme_role_color(theme, THEME_ROLE_CURSOR_BG)));
    TEST_ASSERT(fx.cursor.col == 7);
    fx_destroy(&fx);
}

/** verify backward selections and wide cells place the cursor correctly. */
static void test_reverse_wide(void) {
    Fx fx = { 0 };
    fx_init(
        &fx, "ab\xE6\x97\xA5"
             "cd"
    );
    FX_SET(&fx, 0, bwd(1, 5));
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(bg_is(&fx, 0, 0, color_default()));
    TEST_ASSERT(bg_is(&fx, 0, 1, theme_role_color(theme, THEME_ROLE_CURSOR_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 4, color_default()));
    TEST_ASSERT(fx.cursor.col == 1);

    FX_SET(&fx, 0, fwd(0, 5));
    fx_render(&fx);
    TEST_ASSERT(bg_is(&fx, 0, 1, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_CURSOR_BG)));
    TEST_ASSERT(cell_grid_at(fx.grid, 0, 2)->width == 2);
    TEST_ASSERT(fx.cursor.col == 2);
    fx_destroy(&fx);
}

/** verify newline and end-of-file positions render cursor cells. */
static void test_newline_eof(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\n\ncd");
    const Theme* theme = fx.ws->theme;
    FX_SET(&fx, 2, fwd(2, 3), fwd(3, 4), fwd(6, 6));
    fx_render(&fx);
    TEST_ASSERT(bg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)));
    TEST_ASSERT(bg_is(&fx, 1, 0, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)));
    TEST_ASSERT(bg_is(&fx, 2, 2, theme_role_color(theme, THEME_ROLE_CURSOR_BG)));
    TEST_ASSERT(fx.cursor.row == 2 && fx.cursor.col == 2);
    fx_destroy(&fx);
}

/** verify insert mode renders secondary cursors and the primary range. */
static void test_insert_cursors(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc\ndef");
    const Theme* theme = fx.ws->theme;
    keys(&fx, "Ci");
    fx_render(&fx);
    TEST_ASSERT(bg_is(&fx, 0, 0, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)));
    TEST_ASSERT(bg_is(&fx, 1, 0, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 1 && fx.cursor.col == 0);
    keys(&fx, "XY");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "XYabc"));
    TEST_ASSERT(bg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_SECONDARY_CURSOR_BG)));
    TEST_ASSERT(fx_cell_is(&fx, 1, 2, "d"));
    TEST_ASSERT(bg_is(&fx, 1, 2, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 1, 1, color_default()));
    TEST_ASSERT(fx.cursor.row == 1 && fx.cursor.col == 2);
    fx_destroy(&fx);
}

/** verify selections remain visible after scrolling and wrapping. */
static void test_selection_scroll(void) {
    Fx fx = { 0 };
    char text[400];
    for (u32 index = 0; index < sizeof(text) - 1U; index += 1U) {
        if ((index % 20U) == 19U) {
            text[index] = '\n';
        } else {
            text[index] = static_cast(char, 'a' + (index % 26U));
        }
    }
    text[sizeof(text) - 1U] = 0;
    fx_init_sized(&fx, text, 6, 10);
    const Theme* theme = fx.ws->theme;
    FX_SET(&fx, 1, fwd(0, 2), fwd(100, 130));
    fx_render(&fx);
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte > 0 || fx_view(&fx)->anchor.top_visual_row > 0);
    TEST_ASSERT(fx.cursor.visible);
    bool saw_selection = false;
    for (u16 row = 0; row < 5U; row += 1U) {
        for (u16 column = 0; column < 10U; column += 1U) {
            saw_selection =
                saw_selection
                || bg_is(&fx, row, column, theme_role_color(theme, THEME_ROLE_SELECTION_BG))
                || bg_is(&fx, row, column, theme_role_color(theme, THEME_ROLE_CURSOR_BG));
        }
    }
    TEST_ASSERT(saw_selection);
    TEST_ASSERT(!bg_is(&fx, 0, 0, theme_role_color(theme, THEME_ROLE_SECONDARY_SELECTION_BG)));
    fx_destroy(&fx);
}

/** verify pending commands and selection counts appear in the status row. */
static void test_status_pending(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "abc", ROWS, COLS);
    keys(&fx, "2\"a");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "2\"a"));
    keys(&fx, "g");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "2\"ag"));
    keys(&fx, "<Esc>");
    fx_render(&fx);
    TEST_ASSERT(!fx_status_contains(&fx, "2\"a"));
    keys(&fx, "mi");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "mi"));
    keys(&fx, "<Esc>y");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "yanked 1 selection"));
    keys(&fx, "CC");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "1 sel"));
    fx_destroy(&fx);

    fx_init_sized(&fx, "a\nb\nc", ROWS, COLS);
    keys(&fx, "CC");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "3 sels"));
    keys(&fx, "d");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "[+]"));
    fx_destroy(&fx);
}

/** verify an open insert group becomes dirty after a text edit. */
static void test_insert_dirty(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    keys(&fx, "i");
    fx_render(&fx);
    TEST_ASSERT(!fx_status_contains(&fx, "[+]"));
    keys(&fx, "x");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "[+]"));
    fx_destroy(&fx);
}

/** verify status columns count displayed tab stops. */
static void test_status_columns(void) {
    Fx fx = { 0 };
    fx_init(&fx, "\tab");
    keys(&fx, "l");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "1:5"));
    fx_destroy(&fx);
}

/** verify invalid UTF-8 bytes render as visible hexadecimal cells. */
static void test_raw_bytes_render(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "a", ROWS, COLS);
    u8 raw[] = { 0xFF, 'b' };
    TEST_ASSERT(
        buffer_apply_edit(
            fx_buf(&fx), (BufferApplySpec){ .offset = 1, .text = slice_from_parts(raw, 2) }, nullptr
        )
        == STATUS_OK
    );
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "a<FF>b"));
    fx_destroy(&fx);
}

/** verify wrapping and horizontal scrolling for a long line. */
static void test_wrap_long_line(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "", ROWS, WIDE_COLS);
    char text[3001];
    for (u32 index = 0; index < 3000; index += 1U) {
        text[index] = static_cast(char, 'a' + (index % 26U));
    }
    text[3000] = 0;
    keys(&fx, "i");
    fx_paste(&fx, text);
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 4 && fx.cursor.col == 39);
    TEST_ASSERT(fx_view(&fx)->anchor.top_visual_row == 75 - 5);

    keys(&fx, "<F2>");
    TEST_ASSERT(!fx_view(&fx)->cfg.wrap);
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 0 && fx.cursor.col == 39);
    TEST_ASSERT(fx_view(&fx)->anchor.horiz_col == 3000 + 1 - WIDE_COLS);

    keys(&fx, "<Home>");
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.col == 0);
    TEST_ASSERT(fx_view(&fx)->anchor.horiz_col == 0);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "abcdef"));
    fx_destroy(&fx);
}

/** verify nowrap status reports a column beyond the viewport. */
static void test_nowrap_column(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "", ROWS, COLS);
    keys(&fx, "i");
    char text[301];
    memset(text, 'a', 300);
    text[300] = 0;
    fx_paste(&fx, text);
    keys(&fx, "<F2>");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "1:301"));
    TEST_ASSERT(fx_status_contains(&fx, "nowrap"));
    fx_destroy(&fx);
}

/** verify resized rendering matches a reference workspace across dimensions. */
static void test_resize_consistency(void) {
    Fx fx = { 0 };
    char text[400];
    for (u32 index = 0; index < sizeof(text) - 1U; index += 1U) {
        if ((index % 40U) == 39U) {
            text[index] = '\n';
        } else {
            text[index] = static_cast(char, 'a' + (index % 26U));
        }
    }
    text[sizeof(text) - 1U] = 0;
    fx_init_sized(&fx, text, ROWS, COLS);
    fx_render(&fx);
    keys(&fx, "jjjjjjjjjjjj");
    keys(&fx, "iQQQQQQQQQQQQQQQQQQQQQQQQQ");
    fx_render(&fx);

    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 9, 33);
    TEST_ASSERT(cell_grid_create(test_allocator(), 9, 33, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    RenderCursor rc = fx.cursor;
    TEST_ASSERT(rc.visible && rc.row < 8 && rc.col < 33);
    TEST_ASSERT(fx_status_contains(&fx, "[+]"));

    Fx ref = { 0 };
    fx_init_sized(&ref, "", 9, 33);
    u8 all[512];
    u64 total = buffer_total_bytes(fx_buf(&fx));
    TEST_ASSERT(buffer_read(fx_buf(&fx), 0, total, all) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(
            fx_buf(&ref), (BufferApplySpec){ .text = slice_from_parts(all, total) }, nullptr
        )
        == STATUS_OK
    );
    ref.ws->modal.mode = MODE_INSERT;
    FX_SET(&ref, 0, sel_set_primary(fx_view(&fx)->sel));
    fx_view(&ref)->anchor = fx_view(&fx)->anchor;
    fx_render(&ref);
    TEST_ASSERT(ref.cursor.row == rc.row && ref.cursor.col == rc.col);
    for (u16 row = 0; row < 8U; row += 1U) {
        for (u16 column = 0; column < 33U; column += 1U) {
            ByteSlice a = cell_grid_cell_bytes(fx.grid, cell_grid_at(fx.grid, row, column));
            ByteSlice b = cell_grid_cell_bytes(ref.grid, cell_grid_at(ref.grid, row, column));
            TEST_ASSERT(slice_eq(a, b));
        }
    }
    fx_destroy(&ref);

    cell_grid_destroy(fx.grid);
    ws_resize(fx.ws, 1, 10);
    TEST_ASSERT(cell_grid_create(test_allocator(), 1, 10, &fx.grid) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(!fx.cursor.visible);
    fx_destroy(&fx);
}

/** verify dirty buffers require confirmation before quitting. */
static void test_quit_dirty(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "", ROWS, COLS);
    keys(&fx, "<C-q>");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);

    fx_init_sized(&fx, "", ROWS, COLS);
    keys(&fx, "ix");
    keys(&fx, "<C-q>");
    TEST_ASSERT(!fx.ws->modal.quit_requested);
    TEST_ASSERT(!fx_slot(&fx)->group_open);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "unsaved changes"));
    keys(&fx, "y");
    keys(&fx, "<C-q>");
    TEST_ASSERT(!fx.ws->modal.quit_requested);
    keys(&fx, "<C-q>");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);

    fx_init_sized(&fx, "abc", ROWS, COLS);
    keys(&fx, "i<Esc><C-q>");
    TEST_ASSERT(fx.ws->modal.quit_requested);
    fx_destroy(&fx);
}

/** append a directory, file name, and terminating nul to a path buffer. */
static ExecStatus join_cstr_path(ByteBuffer* out, ByteSlice directory, const char* name) {
    byte_buffer_clear(out);
    ExecStatus st = byte_buffer_append(out, directory);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice tail = slice_from_cstr(name);
    st = byte_buffer_append(out, SLICE_LIT("/"));
    if (st != STATUS_OK) {
        return st;
    }
    st = byte_buffer_append(out, tail);
    if (st != STATUS_OK) {
        return st;
    }
    u8 nul = 0;
    return byte_buffer_append(out, slice_from_parts(&nul, 1));
}

/** write a nul-terminated fixture string to a terminated path. */
static void write_file(const ByteBuffer* path, const char* text) {
    FILE* f = fopen(reinterpret_cast(const char*, byte_buffer_data(path)), "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs(text, f) >= 0);
    TEST_ASSERT(fclose(f) == 0);
}

/** compare file contents with an expected nul-terminated fixture string. */
static bool file_is(const ByteBuffer* path, const char* expect) {
    u8 got[128];
    FILE* f = fopen(reinterpret_cast(const char*, byte_buffer_data(path)), "rb");
    TEST_ASSERT(f != nullptr);
    u64 n = static_cast(u64, fread(got, 1, sizeof(got), f));
    TEST_ASSERT(fclose(f) == 0);
    return slice_eq(slice_from_parts(got, n), slice_from_cstr(expect));
}

/** verify saving, detecting disk conflicts, and forcing an overwrite. */
static void test_save_conflict(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_cstr_path(path, byte_buffer_slice(directory), "doc.txt") == STATUS_OK);
    write_file(path, "base\n");

    Fx fx = { 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    ByteSlice path_s = slice_from_parts(byte_buffer_data(path), byte_buffer_length(path) - 1U);
    TEST_ASSERT(
        ws_create(
            test_allocator(), fx.frame,
            (WsOpenSpec){ .paths = &path_s, .count = 1, .rows = ROWS, .cols = 200 }, &fx.ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_grid_create(test_allocator(), ROWS, 200, &fx.grid) == STATUS_OK);
    fx_expect_text_at(__LINE__, &fx, "base\n");

    keys(&fx, "iA");
    keys(&fx, "<C-s>");
    TEST_ASSERT(!buffer_is_dirty(fx_buf(&fx)));
    TEST_ASSERT(file_is(path, "Abase\n"));
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "saved"));
    TEST_ASSERT(fx_status_contains(&fx, "INS"));

    write_file(path, "external change\n");
    keys(&fx, "B");
    keys(&fx, "<C-s>");
    TEST_ASSERT(ws_focused_dirty(fx.ws));
    TEST_ASSERT(file_is(path, "external change\n"));
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "changed on disk"));
    keys(&fx, "<C-s>");
    TEST_ASSERT(!buffer_is_dirty(fx_buf(&fx)));
    TEST_ASSERT(file_is(path, "ABbase\n"));

    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, path_s) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** verify saving a dirty unnamed buffer reports a visible failure. */
static void test_save_unnamed(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "", ROWS, COLS);
    keys(&fx, "ix<C-s>");
    TEST_ASSERT(ws_focused_dirty(fx.ws));
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "save failed"));
    fx_destroy(&fx);
}

/** verify long paths are truncated while the status message remains visible. */
static void test_status_long_path(void) {
    char path[120] = "/nonexistent-dir-novus/";
    memset(path + 23, 'p', 90);
    path[113] = 0;
    Fx fx = { 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    ByteSlice missing_path = slice_from_cstr(path);
    TEST_ASSERT(
        ws_create(
            test_allocator(), fx.frame,
            (WsOpenSpec){ .paths = &missing_path, .count = 1, .rows = ROWS, .cols = COLS }, &fx.ws
        )
        == STATUS_OK
    );
    fx_pin_classic_look(fx.ws);
    TEST_ASSERT(cell_grid_create(test_allocator(), ROWS, COLS, &fx.grid) == STATUS_OK);
    keys(&fx, "ix");
    keys(&fx, "<C-q>");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, " ..."));
    TEST_ASSERT(fx_status_contains(&fx, "[+]"));
    TEST_ASSERT(fx_status_contains(&fx, "unsaved"));
    fx_destroy(&fx);
}

/** verify a missing file opens as a clean empty buffer. */
static void test_missing_file(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    ByteSlice missing_path = slice_from_cstr("/nonexistent-dir-novus/x.txt");
    TEST_ASSERT(
        ws_create(
            test_allocator(), scratch,
            (WsOpenSpec){ .paths = &missing_path, .count = 1, .rows = ROWS, .cols = COLS }, &ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_total_bytes(ws_focused_buffer(ws)->buf) == 0);
    TEST_ASSERT(!buffer_is_dirty(ws_focused_buffer(ws)->buf));
    TEST_ASSERT(sel_set_count(ws_focused_view(ws)->sel) == 1);
    ws_destroy(ws);
    arena_destroy(scratch);
}

/** initialize a fixture and select the C lexer for its buffer. */
static void fx_init_c(Fx* fx, const char* text, u16 rows, u16 cols) {
    fx_init_sized(fx, text, rows, cols);
    syntax_cache_set_kind(fx_slot(fx)->syntax, LEXER_C);
}

/** verify C syntax tokens render with their configured theme colors. */
static void test_c_theme(void) {
    Fx fx = { 0 };
    fx_init_c(&fx, "int x = 42; // hi\nif (f(1)) \"s\";\n#include <a.h>\nNULL", ROWS, WIDE_COLS);
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fg_is(&fx, 0, 1, theme_role_color(theme, THEME_ROLE_SYN_TYPE)));
    TEST_ASSERT(fg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_SYN_TYPE)));
    TEST_ASSERT(fg_is(&fx, 0, 4, theme_role_color(theme, THEME_ROLE_FG)));
    TEST_ASSERT(fg_is(&fx, 0, 6, theme_role_color(theme, THEME_ROLE_SYN_OPERATOR)));
    TEST_ASSERT(fg_is(&fx, 0, 8, theme_role_color(theme, THEME_ROLE_SYN_NUMBER)));
    TEST_ASSERT(fg_is(&fx, 0, 9, theme_role_color(theme, THEME_ROLE_SYN_NUMBER)));
    TEST_ASSERT(fg_is(&fx, 0, 10, theme_role_color(theme, THEME_ROLE_FG)));
    TEST_ASSERT(fg_is(&fx, 0, 12, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
    TEST_ASSERT(fg_is(&fx, 0, 16, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
    TEST_ASSERT(fg_is(&fx, 1, 0, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(fg_is(&fx, 1, 1, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(fg_is(&fx, 1, 4, theme_role_color(theme, THEME_ROLE_SYN_FUNCTION)));
    TEST_ASSERT(fg_is(&fx, 1, 6, theme_role_color(theme, THEME_ROLE_SYN_NUMBER)));
    TEST_ASSERT(fg_is(&fx, 1, 10, theme_role_color(theme, THEME_ROLE_SYN_STRING)));
    TEST_ASSERT(fg_is(&fx, 1, 12, theme_role_color(theme, THEME_ROLE_SYN_STRING)));
    TEST_ASSERT(fg_is(&fx, 2, 0, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(fg_is(&fx, 2, 9, theme_role_color(theme, THEME_ROLE_SYN_STRING)));
    TEST_ASSERT(fg_is(&fx, 3, 0, theme_role_color(theme, THEME_ROLE_SYN_CONSTANT)));
    TEST_ASSERT(bg_is(&fx, 0, 4, theme_role_color(theme, THEME_ROLE_BG)));
    fx_destroy(&fx);
}

/** initialize a fixture and select the requested lexer for its buffer. */
static void fx_init_kind(Fx* fx, const char* text, LexerKind kind) {
    fx_init_sized(fx, text, ROWS, WIDE_COLS);
    syntax_cache_set_kind(fx_slot(fx)->syntax, kind);
}

/** verify diff tokens render with distinct theme colors and palette updates. */
static void test_diff_theme(void) {
    Fx fx = { 0 };
    fx_init_kind(&fx, "@@ -1 +1 @@ fn\n-old\n+new\n ctx\n\\ none", LEXER_DIFF);
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fg_is(&fx, 0, 1, theme_role_color(theme, THEME_ROLE_SYN_DIFF_HUNK)));
    TEST_ASSERT(fg_is(&fx, 0, 10, theme_role_color(theme, THEME_ROLE_SYN_DIFF_HUNK)));
    TEST_ASSERT(fg_is(&fx, 0, 12, theme_role_color(theme, THEME_ROLE_SYN_FUNCTION)));
    TEST_ASSERT(fg_is(&fx, 1, 0, theme_role_color(theme, THEME_ROLE_SYN_DIFF_DEL)));
    TEST_ASSERT(fg_is(&fx, 1, 3, theme_role_color(theme, THEME_ROLE_SYN_DIFF_DEL)));
    TEST_ASSERT(fg_is(&fx, 2, 0, theme_role_color(theme, THEME_ROLE_SYN_DIFF_ADD)));
    TEST_ASSERT(fg_is(&fx, 3, 1, theme_role_color(theme, THEME_ROLE_FG)));
    TEST_ASSERT(fg_is(&fx, 4, 0, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
    TEST_ASSERT(!color_eq(
        theme_role_color(theme, THEME_ROLE_SYN_DIFF_ADD),
        theme_role_color(theme, THEME_ROLE_SYN_DIFF_DEL)
    ));
    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("palette diff_add #102030")) == STATUS_OK
    );
    fx_render(&fx);
    TEST_ASSERT(fg_is(&fx, 2, 2, color_rgb(0x10, 0x20, 0x30)));
    TEST_ASSERT(fg_is(&fx, 1, 2, theme_role_color(fx.ws->theme, THEME_ROLE_SYN_DIFF_DEL)));
    fx_destroy(&fx);
}

/** verify markdown and embedded code use their syntax theme colors. */
static void test_markdown_theme(void) {
    Fx fx = { 0 };
    fx_init_kind(&fx, "# Head\n```c\nint x;\n```\n`c` **b** *e* [l](u)", LEXER_MARKDOWN);
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fg_is(&fx, 0, 3, theme_role_color(theme, THEME_ROLE_SYN_HEADING)));
    TEST_ASSERT(fg_is(&fx, 1, 0, theme_role_color(theme, THEME_ROLE_SYN_OPERATOR)));
    TEST_ASSERT(fg_is(&fx, 1, 3, theme_role_color(theme, THEME_ROLE_SYN_CONSTANT)));
    TEST_ASSERT(fg_is(&fx, 2, 1, theme_role_color(theme, THEME_ROLE_SYN_TYPE)));
    TEST_ASSERT(fg_is(&fx, 2, 4, theme_role_color(theme, THEME_ROLE_FG)));
    TEST_ASSERT(fg_is(&fx, 4, 1, theme_role_color(theme, THEME_ROLE_SYN_CODE)));
    TEST_ASSERT(fg_is(&fx, 4, 6, theme_role_color(theme, THEME_ROLE_SYN_STRONG)));
    TEST_ASSERT(fg_is(&fx, 4, 12, theme_role_color(theme, THEME_ROLE_SYN_EMPHASIS)));
    TEST_ASSERT(fg_is(&fx, 4, 16, theme_role_color(theme, THEME_ROLE_SYN_LINK)));
    TEST_ASSERT(fg_is(&fx, 4, 18, theme_role_color(theme, THEME_ROLE_SYN_STRING)));
    fx_destroy(&fx);
}

/** verify shell and JSON tokens render with their syntax theme colors. */
static void test_shell_json_theme(void) {
    Fx fx = { 0 };
    fx_init_kind(&fx, "echo $HOME <<EOF\nraw\nEOF", LEXER_SHELL);
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fg_is(&fx, 0, 1, theme_role_color(theme, THEME_ROLE_SYN_FUNCTION)));
    TEST_ASSERT(fg_is(&fx, 0, 6, theme_role_color(theme, THEME_ROLE_SYN_VARIABLE)));
    TEST_ASSERT(fg_is(&fx, 0, 12, theme_role_color(theme, THEME_ROLE_SYN_OPERATOR)));
    TEST_ASSERT(fg_is(&fx, 1, 1, theme_role_color(theme, THEME_ROLE_SYN_STRING)));
    TEST_ASSERT(fg_is(&fx, 2, 1, theme_role_color(theme, THEME_ROLE_SYN_CONSTANT)));
    fx_destroy(&fx);

    fx_init_kind(&fx, "{\"k\": true}", LEXER_JSON);
    fx_render(&fx);
    theme = fx.ws->theme;
    TEST_ASSERT(fg_is(&fx, 0, 2, theme_role_color(theme, THEME_ROLE_SYN_PROPERTY)));
    TEST_ASSERT(fg_is(&fx, 0, 7, theme_role_color(theme, THEME_ROLE_SYN_CONSTANT)));
    fx_destroy(&fx);
}

/** verify palette commands update syntax colors and disabling syntax clears them. */
static void test_palette_colors(void) {
    Fx fx = { 0 };
    fx_init_c(&fx, "return 1;\n", ROWS, WIDE_COLS);
    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("palette keyword #102030")) == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("palette number #405060")) == STATUS_OK
    );
    fx_render(&fx);
    TEST_ASSERT(fg_is(&fx, 0, 1, color_rgb(0x10, 0x20, 0x30)));
    TEST_ASSERT(fg_is(&fx, 0, 7, color_rgb(0x40, 0x50, 0x60)));
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("set syntax off")) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(fg_is(&fx, 0, 1, theme_role_color(fx.ws->theme, THEME_ROLE_FG)));
    TEST_ASSERT(fg_is(&fx, 0, 7, theme_role_color(fx.ws->theme, THEME_ROLE_FG)));
    fx_destroy(&fx);
}

/** verify selection backgrounds override syntax while foreground colors remain. */
static void test_selection_syntax_color(void) {
    Fx fx = { 0 };
    fx_init_c(&fx, "int value = 1;", ROWS, WIDE_COLS);
    FX_SET(&fx, 0, fwd(2, 8));
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(bg_is(&fx, 0, 3, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    CellColor under_selection = theme_role_color(theme, THEME_ROLE_SELECTION_FG);
    if (color_is_default(under_selection)) {
        under_selection = theme_role_color(theme, THEME_ROLE_FG);
    }
    TEST_ASSERT(fg_is(&fx, 0, 3, under_selection));
    TEST_ASSERT(bg_is(&fx, 0, 6, theme_role_color(theme, THEME_ROLE_SELECTION_BG)));
    TEST_ASSERT(bg_is(&fx, 0, 7, theme_role_color(theme, THEME_ROLE_CURSOR_BG)));
    TEST_ASSERT(fg_is(&fx, 0, 10, theme_role_color(theme, THEME_ROLE_SYN_OPERATOR)));
    TEST_ASSERT(bg_is(&fx, 0, 10, theme_role_color(theme, THEME_ROLE_BG)));
    TEST_ASSERT(fg_is(&fx, 0, 12, theme_role_color(theme, THEME_ROLE_SYN_NUMBER)));
    TEST_ASSERT(fg_is(&fx, 0, 0, theme_role_color(theme, THEME_ROLE_SYN_TYPE)));
    TEST_ASSERT(bg_is(&fx, 0, 0, theme_role_color(theme, THEME_ROLE_BG)));
    fx_destroy(&fx);
}

/** verify a viewport inside a block comment retains comment state and colors. */
static void test_viewport_comment(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("/* start\n")) == STATUS_OK);
    for (u32 index = 0; index < 40U; index += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("int inside;\n")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("*/ int out;\n")) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(text, slice_from_parts(reinterpret_cast(const u8*, ""), 1)) == STATUS_OK
    );
    Fx fx = { 0 };
    fx_init_c(&fx, reinterpret_cast(const char*, byte_buffer_data(text)), ROWS, WIDE_COLS);
    keys(&fx, "30j");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte > 0);
    for (u16 row = 0; row < ROWS - 2U; row += 1U) {
        TEST_ASSERT(fg_is(&fx, row, 5, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
    }
    keys(&fx, "12j");
    fx_render(&fx);
    bool found_close = false;
    for (u16 row = 0; row < ROWS - 1U; row += 1U) {
        if (fx_cell_is(&fx, row, 0, "*") && fx_cell_is(&fx, row, 1, "/")) {
            found_close = true;
            TEST_ASSERT(fg_is(&fx, row, 1, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
            TEST_ASSERT(fg_is(&fx, row, 4, theme_role_color(theme, THEME_ROLE_SYN_TYPE)));
        }
    }
    TEST_ASSERT(found_close);
    fx_destroy(&fx);
    byte_buffer_destroy(text);
}

/** verify stale syntax renders while incremental relex work catches up. */
static void test_stale_relex(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 index = 0; index < 400U; index += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("int a;\n")) == STATUS_OK);
    }
    TEST_ASSERT(
        byte_buffer_append(text, slice_from_parts(reinterpret_cast(const u8*, ""), 1)) == STATUS_OK
    );
    Fx fx = { 0 };
    fx_init_c(&fx, reinterpret_cast(const char*, byte_buffer_data(text)), ROWS, WIDE_COLS);
    fx.ws->timing.syntax_step_lines = 50;
    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    syntax_want_all(fx_slot(&fx)->syntax);
    while (editor_has_syntax_work(fx.ws)) {
        TEST_ASSERT(editor_run_syntax(fx.ws, 0, UINT64_MAX) == STATUS_OK);
    }
    TEST_ASSERT(syntax_is_clean(fx_slot(&fx)->syntax));
    keys(&fx, "ggi/*<Esc>");
    keys(&fx, "300j");
    TEST_ASSERT(editor_has_syntax_work(fx.ws));
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte > 0);
    TEST_ASSERT(editor_has_syntax_work(fx.ws));
    TEST_ASSERT(fg_is(&fx, 1, 1, theme_role_color(theme, THEME_ROLE_SYN_TYPE)));
    u32 steps = 0;
    while (editor_has_syntax_work(fx.ws)) {
        TEST_ASSERT(editor_run_syntax(fx.ws, 0, UINT64_MAX) == STATUS_OK);
        steps += 1U;
        TEST_ASSERT(steps < 100);
    }
    TEST_ASSERT(steps >= 4);
    fx_render(&fx);
    for (u16 row = 0; row < ROWS - 1U; row += 1U) {
        TEST_ASSERT(fg_is(&fx, row, 1, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
    }
    TEST_ASSERT(fg_is(&fx, 1, 1, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)));
    fx_destroy(&fx);
    byte_buffer_destroy(text);
}

/** verify composite highlight behavior through the shared provider contract. */
static void test_highlight_contract(void) {
    Fx fx = { 0 };
    fx_init_c(&fx, "int main(void) {\n    /* comment */\n    return 0;\n}\n", ROWS, WIDE_COLS);
    const Buffer* buffer = fx_slot(&fx)->buf;

    SyntaxCache* primary_cache = nullptr;
    SyntaxCache* fallback_cache = nullptr;
    TEST_ASSERT(syntax_cache_create(test_allocator(), LEXER_C, &primary_cache) == STATUS_OK);
    TEST_ASSERT(syntax_cache_create(test_allocator(), LEXER_PLAIN, &fallback_cache) == STATUS_OK);

    HighlightProvider invalid = { 0 };
    HighlightComposite* composite = nullptr;
    TEST_ASSERT(
        highlight_composite_create(test_allocator(), invalid, invalid, &composite)
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        highlight_composite_create(
            test_allocator(), syntax_cache_as_provider(primary_cache),
            syntax_cache_as_provider(fallback_cache), nullptr
        )
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        highlight_composite_create(
            test_allocator(), syntax_cache_as_provider(primary_cache),
            syntax_cache_as_provider(fallback_cache), &composite
        )
        == STATUS_OK
    );

    HighlightProvider provider = highlight_composite_provider(composite);
    verify_highlight_contract(provider, buffer);
    ByteRange full = range_new(byte_offset(0U), byte_offset(buffer_total_bytes(buffer)));
    HighlightCollectResult primary_spans = highlight_provider_collect(provider, buffer, full);
    TEST_ASSERT(primary_spans.status == STATUS_OK);
    TEST_ASSERT(primary_spans.count > 0U);

    highlight_composite_primary(composite, invalid);
    verify_highlight_contract(provider, buffer);
    HighlightCollectResult fallback_spans = highlight_provider_collect(provider, buffer, full);
    TEST_ASSERT(fallback_spans.status == STATUS_OK);
    TEST_ASSERT(fallback_spans.count == 0U);

    highlight_composite_destroy(composite);
    syntax_cache_destroy(fallback_cache);
    syntax_cache_destroy(primary_cache);
    fx_destroy(&fx);
}

/** verify an invalid primary delegates highlight spans to the fallback provider. */
static void test_fallback_spans(void) {
    Fx fx = { 0 };
    fx_init_c(&fx, "int value = 42;\n", ROWS, WIDE_COLS);
    const Buffer* buffer = fx_slot(&fx)->buf;

    SyntaxCache* fallback_cache = nullptr;
    TEST_ASSERT(syntax_cache_create(test_allocator(), LEXER_C, &fallback_cache) == STATUS_OK);

    HighlightComposite* composite = nullptr;
    TEST_ASSERT(
        highlight_composite_create(
            test_allocator(), (HighlightProvider){ 0 }, syntax_cache_as_provider(fallback_cache),
            &composite
        )
        == STATUS_OK
    );

    HighlightProvider provider = highlight_composite_provider(composite);
    verify_highlight_contract(provider, buffer);
    ByteRange full = range_new(byte_offset(0U), byte_offset(buffer_total_bytes(buffer)));
    HighlightCollectResult spans = highlight_provider_collect(provider, buffer, full);
    TEST_ASSERT(spans.status == STATUS_OK);
    TEST_ASSERT(spans.count > 0U);

    highlight_composite_destroy(composite);
    syntax_cache_destroy(fallback_cache);
    fx_destroy(&fx);
}

/** run every editor rendering conformance case. */
int main(void) {
    static const TestCase cases[] = {
        { "text_status_and_hardware_cursor", test_text_status_cursor },
        { "cursor_shape_follows_mode", test_cursor_mode },
        { "primary_and_secondary_selections_are_distinct", test_selection_roles },
        { "backward_selection_cursor_and_wide_cell", test_reverse_wide },
        { "newline_and_eof_cells_are_drawn", test_newline_eof },
        { "insert_mode_draws_secondary_cursors_and_primary_range", test_insert_cursors },
        { "selection_spans_scroll_and_wrap", test_selection_scroll },
        { "status_row_reports_pending_state", test_status_pending },
        { "dirty_flag_tracks_open_insert_group", test_insert_dirty },
        { "c_snippet_gets_theme_colors", test_c_theme },
        { "diff_gets_theme_colors", test_diff_theme },
        { "markdown_with_embedded_fence_gets_theme_colors", test_markdown_theme },
        { "shell_and_data_lexers_get_theme_colors", test_shell_json_theme },
        { "palette_changes_syntax_colors", test_palette_colors },
        { "selection_overrides_syntax_but_keeps_its_color", test_selection_syntax_color },
        { "viewport_inside_block_comment_is_colored", test_viewport_comment },
        { "stale_states_render_while_relex_catches_up", test_stale_relex },
        { "status_column_counts_display_columns", test_status_columns },
        { "raw_bytes_render", test_raw_bytes_render },
        { "wrap_toggle_and_long_line", test_wrap_long_line },
        { "status_reports_nowrap_and_long_column", test_nowrap_column },
        { "resize_and_edit_consistency", test_resize_consistency },
        { "quit_requires_confirmation_when_dirty", test_quit_dirty },
        { "save_conflict_and_force", test_save_conflict },
        { "save_without_name_reports_error", test_save_unnamed },
        {
            "status_truncates_long_path_keeping_message",
            test_status_long_path,
        },
        { "missing_file_opens_as_new_buffer", test_missing_file },
        { "highlight_composite_contract", test_highlight_contract },
        { "highlight_composite_fallback_spans", test_fallback_spans },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
