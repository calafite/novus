#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/viewer.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint16_t ROWS = 6;
constexpr uint16_t COLS = 64;
constexpr uint16_t WIDE_COLS = 40;

typedef struct {
    Viewer v;
    Arena frame;
    CellGrid grid;
} Fixture;

static void fixture_init(Fixture* fx, const char* text, uint16_t rows, uint16_t cols) {
    TEST_ASSERT(arena_init(&fx->frame, 1U << 16) == STATUS_OK);
    TEST_ASSERT(viewer_open(&fx->v, &fx->frame, slice_empty(), rows, cols) == STATUS_OK);
    fx->v.cfg.show_line_numbers = false;
    fx->v.cfg.wordwrap = false;
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(&fx->v.buf, 0, 0, src, slice_empty(), slice_empty(), nullptr)
            == STATUS_OK
        );
    }
    TEST_ASSERT(cell_grid_init(&fx->grid, rows, cols) == STATUS_OK);
}

static void fixture_destroy(Fixture* fx) {
    cell_grid_destroy(&fx->grid);
    viewer_destroy(&fx->v);
    arena_destroy(&fx->frame);
}

static void send(Fixture* fx, InputEvent ev) {
    arena_reset(&fx->frame);
    TEST_ASSERT(viewer_handle_event(&fx->v, &ev, &fx->frame) == STATUS_OK);
}

static void send_key(Fixture* fx, KeyCode code, uint8_t mods, uint32_t codepoint) {
    send(
        fx,
        (InputEvent){
            .kind = INPUT_EVENT_KEY,
            .code = code,
            .mods = mods,
            .codepoint = codepoint,
        }
    );
}

static void press(Fixture* fx, KeyCode code) {
    send_key(fx, code, 0, 0);
}

static void ctrl(Fixture* fx, char letter) {
    send_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, (uint32_t)letter);
}

static void type_cp(Fixture* fx, uint32_t codepoint) {
    send_key(fx, KEY_CODEPOINT, 0, codepoint);
}

static void paste(Fixture* fx, const char* text) {
    send(fx, (InputEvent){ .kind = INPUT_EVENT_PASTE_START });
    send(fx, (InputEvent){ .kind = INPUT_EVENT_PASTE_CHUNK, .data = slice_from_cstr(text) });
    send(fx, (InputEvent){ .kind = INPUT_EVENT_PASTE_END });
}

static void expect_text(Fixture* fx, const char* expect) {
    ByteSlice want = slice_from_cstr(expect);
    TEST_ASSERT(buffer_total_bytes(&fx->v.buf) == want.len);
    uint8_t got[512];
    TEST_ASSERT(want.len <= sizeof(got));
    TEST_ASSERT(buffer_read(&fx->v.buf, 0, want.len, got) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(got, want.len), want));
}

static RenderCursor render(Fixture* fx) {
    RenderCursor rc = { 0 };
    TEST_ASSERT(viewer_render(&fx->v, &fx->grid, &rc) == STATUS_OK);
    return rc;
}

static bool cell_is(const Fixture* fx, uint16_t row, uint16_t col, const char* expect) {
    const Cell* cell = cell_grid_at(&fx->grid, row, col);
    return slice_eq(cell_grid_cell_bytes(&fx->grid, cell), slice_from_cstr(expect));
}

static bool row_starts_with(const Fixture* fx, uint16_t row, const char* expect) {
    ByteSlice want = slice_from_cstr(expect);
    for (uint64_t i = 0; i < want.len; i += 1U) {
        char one[2] = { (char)want.ptr[i], 0 };
        if (!cell_is(fx, row, u16_from_u64(i), one)) {
            return false;
        }
    }
    return true;
}

static bool status_contains(const Fixture* fx, const char* needle) {
    uint8_t row[512];
    uint64_t len = 0;
    uint16_t last = (uint16_t)(fx->v.rows - 1U);
    for (uint16_t c = 0; c < fx->v.cols; c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(&fx->grid, cell_grid_at(&fx->grid, last, c));
        if (b.len == 1 && len < sizeof(row)) {
            row[len] = b.ptr[0];
            len += 1U;
        }
    }
    ByteSlice hay = slice_from_parts(row, len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static void test_typing_and_deleting(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "", ROWS, COLS);
    type_cp(&fx, 'h');
    type_cp(&fx, 'i');
    press(&fx, KEY_ENTER);
    type_cp(&fx, 0xE9);
    expect_text(&fx, "hi\n\xC3\xA9");
    TEST_ASSERT(fx.v.cursor == 5);
    press(&fx, KEY_BACKSPACE);
    expect_text(&fx, "hi\n");
    TEST_ASSERT(fx.v.cursor == 3);
    press(&fx, KEY_LEFT);
    press(&fx, KEY_LEFT);
    TEST_ASSERT(fx.v.cursor == 1);
    press(&fx, KEY_DELETE);
    expect_text(&fx, "h\n");
    TEST_ASSERT(fx.v.cursor == 1);
    press(&fx, KEY_TAB);
    expect_text(&fx, "h\t\n");
    press(&fx, KEY_HOME);
    press(&fx, KEY_BACKSPACE);
    expect_text(&fx, "h\t\n");
    TEST_ASSERT(fx.v.cursor == 0);
    fixture_destroy(&fx);
}

static void test_grapheme_motion_and_delete(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9z", ROWS, COLS);
    press(&fx, KEY_RIGHT);
    TEST_ASSERT(fx.v.cursor == 1);
    press(&fx, KEY_RIGHT);
    TEST_ASSERT(fx.v.cursor == 12);
    press(&fx, KEY_LEFT);
    TEST_ASSERT(fx.v.cursor == 1);
    press(&fx, KEY_DELETE);
    expect_text(&fx, "az");
    press(&fx, KEY_RIGHT);
    press(&fx, KEY_RIGHT);
    press(&fx, KEY_RIGHT);
    TEST_ASSERT(fx.v.cursor == 2);
    fixture_destroy(&fx);
}

static void test_line_and_page_motion(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "abcdef\n\xE4\xBD\xA0\xE5\xA5\xBDxy\nlast", ROWS, COLS);
    press(&fx, KEY_END);
    TEST_ASSERT(fx.v.cursor == 6);
    for (uint32_t i = 0; i < 4; i += 1U) {
        press(&fx, KEY_LEFT);
    }
    press(&fx, KEY_DOWN);
    TEST_ASSERT(fx.v.cursor == 7 + 3);
    press(&fx, KEY_DOWN);
    TEST_ASSERT(fx.v.cursor == 7 + 9 + 2);
    press(&fx, KEY_UP);
    TEST_ASSERT(fx.v.cursor == 7 + 3);
    press(&fx, KEY_HOME);
    TEST_ASSERT(fx.v.cursor == 7);
    press(&fx, KEY_UP);
    press(&fx, KEY_UP);
    TEST_ASSERT(fx.v.cursor == 0);
    press(&fx, KEY_PAGE_DOWN);
    TEST_ASSERT(fx.v.cursor == 16);
    press(&fx, KEY_PAGE_UP);
    TEST_ASSERT(fx.v.cursor == 0);
    fixture_destroy(&fx);
}

static void test_page_motion_in_wrapped_line(void) {
    Fixture fx = { 0 };
    char text[500];
    memset(text, 'x', sizeof(text) - 1U);
    text[sizeof(text) - 1U] = 0;
    fixture_init(&fx, text, ROWS, COLS);
    press(&fx, KEY_PAGE_DOWN);
    TEST_ASSERT(fx.v.cursor == 5U * COLS);
    press(&fx, KEY_PAGE_UP);
    TEST_ASSERT(fx.v.cursor == 0);
    fixture_destroy(&fx);
}

static void test_paste_and_undo_redo(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "", ROWS, COLS);
    paste(&fx, "one\ntwo");
    expect_text(&fx, "one\ntwo");
    TEST_ASSERT(fx.v.cursor == 7);
    type_cp(&fx, '!');
    ctrl(&fx, 'z');
    expect_text(&fx, "one\ntwo");
    TEST_ASSERT(fx.v.cursor == 7);
    ctrl(&fx, 'z');
    expect_text(&fx, "");
    TEST_ASSERT(fx.v.cursor == 0);
    ctrl(&fx, 'z');
    ctrl(&fx, 'y');
    expect_text(&fx, "one\ntwo");
    ctrl(&fx, 'y');
    expect_text(&fx, "one\ntwo!");
    TEST_ASSERT(fx.v.cursor == 8);
    fixture_destroy(&fx);
}

static void test_render_text_status_and_cursor(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "hello\nw\xEF\xBC\xA1z", ROWS, WIDE_COLS);
    fx.v.cursor = 6;
    press(&fx, KEY_RIGHT);
    RenderCursor rc = render(&fx);
    TEST_ASSERT(row_starts_with(&fx, 0, "hello"));
    TEST_ASSERT(cell_is(&fx, 1, 0, "w"));
    TEST_ASSERT(cell_is(&fx, 1, 1, "\xEF\xBC\xA1"));
    TEST_ASSERT(cell_grid_at(&fx.grid, 1, 1)->width == 2);
    TEST_ASSERT(cell_is(&fx, 1, 3, "z"));
    TEST_ASSERT(rc.visible && rc.row == 1 && rc.col == 1);
    TEST_ASSERT(status_contains(&fx, "[No Name]"));
    TEST_ASSERT(status_contains(&fx, "[+]"));
    TEST_ASSERT(status_contains(&fx, "2:2"));
    TEST_ASSERT(status_contains(&fx, "wrap"));
    const Cell* status = cell_grid_at(&fx.grid, ROWS - 1U, 0);
    TEST_ASSERT((status->attrs & CELL_ATTR_REVERSE) != 0);
    fixture_destroy(&fx);
}

static void test_raw_bytes_render(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "a", ROWS, COLS);
    uint8_t raw[] = { 0xFF, 'b' };
    TEST_ASSERT(
        buffer_apply_edit(
            &fx.v.buf, 1, 0, slice_from_parts(raw, 2), slice_empty(), slice_empty(), nullptr
        ) == STATUS_OK
    );
    (void)render(&fx);
    TEST_ASSERT(row_starts_with(&fx, 0, "a<FF>b"));
    fixture_destroy(&fx);
}

static void test_wrap_toggle_and_long_line(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "", ROWS, WIDE_COLS);
    char text[3001];
    for (uint32_t i = 0; i < 3000; i += 1U) {
        text[i] = (char)('a' + (i % 26U));
    }
    text[3000] = 0;
    paste(&fx, text);
    RenderCursor rc = render(&fx);
    TEST_ASSERT(rc.visible && rc.row == 4 && rc.col == 39);
    TEST_ASSERT(fx.v.anchor.top_visual_row == 75 - 5);
    TEST_ASSERT(status_contains(&fx, "1:3001"));

    press(&fx, KEY_F2);
    TEST_ASSERT(!fx.v.cfg.wrap);
    rc = render(&fx);
    TEST_ASSERT(rc.visible && rc.row == 0 && rc.col == 39);
    TEST_ASSERT(fx.v.anchor.horiz_col == 3000 + 1 - WIDE_COLS);
    TEST_ASSERT(status_contains(&fx, "nowrap"));

    press(&fx, KEY_HOME);
    rc = render(&fx);
    TEST_ASSERT(rc.visible && rc.col == 0);
    TEST_ASSERT(fx.v.anchor.horiz_col == 0);
    TEST_ASSERT(row_starts_with(&fx, 0, "abcdef"));
    fixture_destroy(&fx);
}

static void test_resize_and_edit_consistency(void) {
    Fixture fx = { 0 };
    char text[400];
    for (uint32_t i = 0; i < sizeof(text) - 1U; i += 1U) {
        text[i] = (i % 40U) == 39U ? '\n' : (char)('a' + (i % 26U));
    }
    text[sizeof(text) - 1U] = 0;
    fixture_init(&fx, text, ROWS, COLS);
    (void)render(&fx);
    for (uint32_t i = 0; i < 12; i += 1U) {
        press(&fx, KEY_DOWN);
    }
    for (uint32_t i = 0; i < 25; i += 1U) {
        type_cp(&fx, 'Q');
    }
    (void)render(&fx);

    cell_grid_destroy(&fx.grid);
    viewer_resize(&fx.v, 9, 33);
    TEST_ASSERT(cell_grid_init(&fx.grid, 9, 33) == STATUS_OK);
    RenderCursor rc = render(&fx);
    TEST_ASSERT(rc.visible && rc.row < 8 && rc.col < 33);
    TEST_ASSERT(status_contains(&fx, "[+]"));

    Fixture ref = { 0 };
    fixture_init(&ref, "", 9, 33);
    uint8_t all[512];
    TEST_ASSERT(buffer_read(&fx.v.buf, 0, buffer_total_bytes(&fx.v.buf), all) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(
            &ref.v.buf,
            0,
            0,
            slice_from_parts(all, buffer_total_bytes(&fx.v.buf)),
            slice_empty(),
            slice_empty(),
            nullptr
        ) == STATUS_OK
    );
    ref.v.cursor = fx.v.cursor;
    ref.v.anchor = fx.v.anchor;
    RenderCursor ref_rc = render(&ref);
    TEST_ASSERT(ref_rc.row == rc.row && ref_rc.col == rc.col);
    for (uint16_t r = 0; r < 8U; r += 1U) {
        for (uint16_t c = 0; c < 33U; c += 1U) {
            ByteSlice a = cell_grid_cell_bytes(&fx.grid, cell_grid_at(&fx.grid, r, c));
            ByteSlice b = cell_grid_cell_bytes(&ref.grid, cell_grid_at(&ref.grid, r, c));
            TEST_ASSERT(slice_eq(a, b));
        }
    }
    fixture_destroy(&ref);

    cell_grid_destroy(&fx.grid);
    viewer_resize(&fx.v, 1, 10);
    TEST_ASSERT(cell_grid_init(&fx.grid, 1, 10) == STATUS_OK);
    rc = render(&fx);
    TEST_ASSERT(!rc.visible);
    fixture_destroy(&fx);
}

static void test_quit_requires_confirmation_when_dirty(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "", ROWS, COLS);
    ctrl(&fx, 'q');
    TEST_ASSERT(fx.v.quit_requested);
    fixture_destroy(&fx);

    fixture_init(&fx, "", ROWS, COLS);
    type_cp(&fx, 'x');
    ctrl(&fx, 'q');
    TEST_ASSERT(!fx.v.quit_requested);
    (void)render(&fx);
    TEST_ASSERT(status_contains(&fx, "unsaved changes"));
    type_cp(&fx, 'y');
    ctrl(&fx, 'q');
    TEST_ASSERT(!fx.v.quit_requested);
    ctrl(&fx, 'q');
    TEST_ASSERT(fx.v.quit_requested);
    fixture_destroy(&fx);
}

static ExecStatus join_cstr_path(HeapBuf* out, ByteSlice dir, const char* name) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, dir.ptr, dir.len);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice tail = slice_from_cstr(name);
    uint8_t slash = '/';
    st = heap_buf_append(out, &slash, 1);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(out, tail.ptr, tail.len);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t nul = 0;
    return heap_buf_append(out, &nul, 1);
}

static void write_file(const HeapBuf* path, const char* text) {
    FILE* f = fopen((const char*)path->data, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs(text, f) >= 0);
    TEST_ASSERT(fclose(f) == 0);
}

static bool file_is(const HeapBuf* path, const char* expect) {
    uint8_t got[128];
    FILE* f = fopen((const char*)path->data, "rb");
    TEST_ASSERT(f != nullptr);
    uint64_t n = (uint64_t)fread(got, 1, sizeof(got), f);
    TEST_ASSERT(fclose(f) == 0);
    return slice_eq(slice_from_parts(got, n), slice_from_cstr(expect));
}

static void test_save_conflict_and_force(void) {
    Arena scratch = { 0 };
    TEST_ASSERT(arena_init(&scratch, 1U << 16) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf path = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&path);
    TEST_ASSERT(fs_create_temp_dir(&scratch, &dir) == STATUS_OK);
    TEST_ASSERT(join_cstr_path(&path, slice_from_parts(dir.data, dir.len), "doc.txt") == STATUS_OK);
    write_file(&path, "base\n");

    Fixture fx = { 0 };
    TEST_ASSERT(arena_init(&fx.frame, 1U << 16) == STATUS_OK);
    ByteSlice path_s = slice_from_parts(path.data, path.len - 1U);
    TEST_ASSERT(viewer_open(&fx.v, &fx.frame, path_s, ROWS, 200) == STATUS_OK);
    TEST_ASSERT(cell_grid_init(&fx.grid, ROWS, 200) == STATUS_OK);
    expect_text(&fx, "base\n");

    type_cp(&fx, 'A');
    ctrl(&fx, 's');
    TEST_ASSERT(!buffer_is_dirty(&fx.v.buf));
    TEST_ASSERT(file_is(&path, "Abase\n"));
    (void)render(&fx);
    TEST_ASSERT(status_contains(&fx, "saved"));

    write_file(&path, "external change\n");
    type_cp(&fx, 'B');
    ctrl(&fx, 's');
    TEST_ASSERT(buffer_is_dirty(&fx.v.buf));
    TEST_ASSERT(file_is(&path, "external change\n"));
    (void)render(&fx);
    TEST_ASSERT(status_contains(&fx, "changed on disk"));
    ctrl(&fx, 's');
    TEST_ASSERT(!buffer_is_dirty(&fx.v.buf));
    TEST_ASSERT(file_is(&path, "ABbase\n"));

    fixture_destroy(&fx);
    TEST_ASSERT(fs_unlink(&scratch, slice_from_parts(path.data, path.len - 1U)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(&scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&path);
    heap_buf_destroy(&dir);
    arena_destroy(&scratch);
}

static void test_save_without_name_reports_error(void) {
    Fixture fx = { 0 };
    fixture_init(&fx, "", ROWS, COLS);
    type_cp(&fx, 'x');
    ctrl(&fx, 's');
    TEST_ASSERT(buffer_is_dirty(&fx.v.buf));
    (void)render(&fx);
    TEST_ASSERT(status_contains(&fx, "save failed"));
    fixture_destroy(&fx);
}

static void test_status_truncates_long_path_keeping_message(void) {
    char path[120] = "/nonexistent-dir-novus/";
    memset(path + 23, 'p', 90);
    path[113] = 0;
    Fixture fx = { 0 };
    TEST_ASSERT(arena_init(&fx.frame, 1U << 16) == STATUS_OK);
    TEST_ASSERT(viewer_open(&fx.v, &fx.frame, slice_from_cstr(path), ROWS, COLS) == STATUS_OK);
    TEST_ASSERT(cell_grid_init(&fx.grid, ROWS, COLS) == STATUS_OK);
    type_cp(&fx, 'x');
    ctrl(&fx, 'q');
    (void)render(&fx);
    TEST_ASSERT(status_contains(&fx, " ..."));
    TEST_ASSERT(status_contains(&fx, "[+]"));
    TEST_ASSERT(status_contains(&fx, "unsaved"));
    fixture_destroy(&fx);
}

static void test_missing_file_opens_as_new_buffer(void) {
    Arena scratch = { 0 };
    TEST_ASSERT(arena_init(&scratch, 1U << 16) == STATUS_OK);
    Viewer v = { 0 };
    TEST_ASSERT(
        viewer_open(&v, &scratch, slice_from_cstr("/nonexistent-dir-novus/x.txt"), ROWS, COLS)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_total_bytes(&v.buf) == 0);
    TEST_ASSERT(!buffer_is_dirty(&v.buf));
    viewer_destroy(&v);
    arena_destroy(&scratch);
}

int main(void) {
    static const TestCase cases[] = {
        { "typing_and_deleting", test_typing_and_deleting },
        { "grapheme_motion_and_delete", test_grapheme_motion_and_delete },
        { "line_and_page_motion", test_line_and_page_motion },
        { "page_motion_in_wrapped_line", test_page_motion_in_wrapped_line },
        { "paste_and_undo_redo", test_paste_and_undo_redo },
        { "render_text_status_and_cursor", test_render_text_status_and_cursor },
        { "raw_bytes_render", test_raw_bytes_render },
        { "wrap_toggle_and_long_line", test_wrap_toggle_and_long_line },
        { "resize_and_edit_consistency", test_resize_and_edit_consistency },
        { "quit_requires_confirmation_when_dirty", test_quit_requires_confirmation_when_dirty },
        { "save_conflict_and_force", test_save_conflict_and_force },
        { "save_without_name_reports_error", test_save_without_name_reports_error },
        {
            "status_truncates_long_path_keeping_message",
            test_status_truncates_long_path_keeping_message,
        },
        { "missing_file_opens_as_new_buffer", test_missing_file_opens_as_new_buffer },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
