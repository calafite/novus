/*
 * author: Walter Linhares
 * created: 2026-11-05
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "keymap.h"
#include "render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** writes a complete fixture file and asserts that every operation succeeds. */
static void write_file_bytes(const char* path, const char* data) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    usize len = strlen(data);
    TEST_ASSERT(len == 0 || fwrite(data, 1, len, f) == len);
    TEST_ASSERT(fclose(f) == 0);
}

/** creates a test buffer with the shared test allocator. */
static ByteBuffer* make_buf(void) {
    ByteBuffer* buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &buf) == STATUS_OK);
    return buf;
}

/** appends a temporary terminator without including it in the buffer length. */
static void append_nul(ByteBuffer* buffer) {
    TEST_ASSERT(
        byte_buffer_append(buffer, slice_from_parts(reinterpret_cast(const u8*, ""), 1))
        == STATUS_OK
    );
}

/** replaces the output buffer contents with a new temporary directory path. */
static void make_temp_dir_heap(Arena* scratch, ByteBuffer* out) {
    byte_buffer_clear(out);
    TEST_ASSERT(fs_temp_dir(scratch, out) == STATUS_OK);
}

/** reads a file and reports the source line when its bytes differ. */
static void read_file_expect_at(u32 line, Arena* scratch, const char* path, const char* expected) {
    ByteBuffer* data = make_buf();
    TEST_ASSERT(fs_read_file(scratch, slice_from_cstr(path), data) == STATUS_OK);
    ByteSlice sl = byte_buffer_slice(data);
    if (!slice_eq(sl, slice_from_cstr(expected))) {
        fprintf(
            stderr, "FAIL %s:%u: got '%.*s' expected '%s'\n", __FILE__, line,
            static_cast(int, sl.len), reinterpret_cast(const char*, sl.ptr), expected
        );
        abort();
    }
    byte_buffer_destroy(data);
}

#define read_file_expect(scratch, path, expected) \
    read_file_expect_at(static_cast(u32, __LINE__), scratch, path, expected)

/** builds a terminated child path while preserving the logical byte length. */
static void join_path(ByteBuffer* out, const ByteBuffer* parent, const char* rel) {
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_append(out, byte_buffer_slice(parent)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(rel)) == STATUS_OK);
    append_nul(out);
    TEST_ASSERT(byte_buffer_resize(out, byte_buffer_length(out) - 1U) == STATUS_OK);
}

/** returns the buffer storage as a terminated path or command string. */
static const char* cstr_from_buf(const ByteBuffer* buffer) {
    return reinterpret_cast(const char*, byte_buffer_data(buffer));
}

/** compares prompt bytes with a terminated expected string. */
static bool prompt_text_is(const Fx* fx, const char* expect) {
    return slice_eq(byte_buffer_slice(fx->ws->prompt.text), slice_from_cstr(expect));
}

static void check_fs_listing(
    Arena* scratch,
    const ByteBuffer* directory,
    ByteBuffer* names,
    ByteBuffer* entries
);

/** checks filesystem reads, listings, configuration paths, and cleanup. */
static void test_fs_helpers(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* f1 = make_buf();
    ByteBuffer* f2 = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* data = make_buf();
    ByteBuffer* names = make_buf();
    ByteBuffer* entries = make_buf();

    make_temp_dir_heap(scratch, dir);
    join_path(f1, dir, "zeta.txt");
    join_path(f2, dir, "alpha.txt");
    join_path(sub, dir, "mid_dir");
    write_file_bytes(cstr_from_buf(f1), "z");
    write_file_bytes(cstr_from_buf(f2), "hello world");

    ByteBuffer* tmp_sub = make_buf();
    make_temp_dir_heap(scratch, tmp_sub);
    TEST_ASSERT(
        fs_rename_replace(scratch, byte_buffer_slice(tmp_sub), byte_buffer_slice(sub)) == STATUS_OK
    );
    byte_buffer_destroy(tmp_sub);

    TEST_ASSERT(fs_read_file(scratch, byte_buffer_slice(f2), data) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(data), slice_from_cstr("hello world")));
    TEST_ASSERT(fs_read_file(scratch, byte_buffer_slice(sub), data) == STATUS_ERR_INVALID);
    TEST_ASSERT(
        fs_read_file(scratch, slice_from_cstr("/tmp/novus-does-not-exist-9999"), data)
        == STATUS_ERR_NOT_FOUND
    );

    check_fs_listing(scratch, dir, names, entries);

    ByteBuffer* rc_path = make_buf();
    ExecStatus rc_st = fs_rc_path(rc_path);
    const char* xdg = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    bool has_config_home = xdg != nullptr && xdg[0] != '\0';
    bool has_home = home != nullptr && home[0] != '\0';
    if (has_config_home || has_home) {
        TEST_ASSERT(rc_st == STATUS_OK);
        TEST_ASSERT(slice_ends_with(byte_buffer_slice(rc_path), slice_from_cstr("novus/rc")));
    }
    byte_buffer_destroy(rc_path);

    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f1)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f2)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);

    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    byte_buffer_destroy(data);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(f2);
    byte_buffer_destroy(f1);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** checks sorted filesystem entries and their directory classifications. */
static void check_fs_listing(
    Arena* scratch,
    const ByteBuffer* directory,
    ByteBuffer* names,
    ByteBuffer* entries
) {
    TEST_ASSERT(fs_list_dir(scratch, byte_buffer_slice(directory), names, entries) == STATUS_OK);
    usize count = byte_buffer_length(entries) / sizeof(FsDirEntry);
    TEST_ASSERT(count == 3U);
    const FsDirEntry* records = reinterpret_cast(const FsDirEntry*, byte_buffer_data(entries));
    const u8* name_bytes = byte_buffer_data(names);
    ByteSlice first = slice_from_parts(name_bytes + records[0].name_off, records[0].name_len);
    ByteSlice second = slice_from_parts(name_bytes + records[1].name_off, records[1].name_len);
    ByteSlice third = slice_from_parts(name_bytes + records[2].name_off, records[2].name_len);
    TEST_ASSERT(slice_eq(first, slice_from_cstr("alpha.txt")) && !records[0].is_dir);
    TEST_ASSERT(slice_eq(second, slice_from_cstr("mid_dir")) && records[1].is_dir);
    TEST_ASSERT(slice_eq(third, slice_from_cstr("zeta.txt")) && !records[2].is_dir);
}

static void check_file_write(
    Fx* fx,
    Arena* scratch,
    ByteBuffer* path_a,
    ByteBuffer* path_b,
    ByteBuffer* command
);
static void check_file_quit(Fx* fx, Arena* scratch, ByteBuffer* path_a, ByteBuffer* path_b);

/** checks file commands, buffer navigation, and quit failure cases. */
static void test_file_quit(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* pa = make_buf();
    ByteBuffer* pb = make_buf();
    make_temp_dir_heap(scratch, dir);
    join_path(pa, dir, "a.txt");
    join_path(pb, dir, "b.txt");
    write_file_bytes(cstr_from_buf(pa), "alpha\n");
    write_file_bytes(cstr_from_buf(pb), "beta\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 10, 60);

    ByteBuffer* cmd = make_buf();
    check_file_write(&fx, scratch, pa, pb, cmd);
    check_file_quit(&fx, scratch, pa, pb);

    fx_destroy(&fx);
    byte_buffer_destroy(cmd);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(pa)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(pb)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(pb);
    byte_buffer_destroy(pa);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** checks file opening, saving, conflict handling, and split views. */
static void check_file_write(
    Fx* fx,
    Arena* scratch,
    ByteBuffer* path_a,
    ByteBuffer* path_b,
    ByteBuffer* command
) {
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path_a)) == STATUS_OK);
    append_nul(command);
    keys(fx, cstr_from_buf(command));
    keys(fx, "<CR>");
    FX_TEXT(fx, "alpha\n");

    keys(fx, "iX<Esc>");
    FX_TEXT(fx, "Xalpha\n");
    keys(fx, ":e<CR>");
    TEST_ASSERT(fx_message_is(fx, "unsaved changes: use :e! to reload"));
    FX_TEXT(fx, "Xalpha\n");

    keys(fx, ":e!<CR>");
    FX_TEXT(fx, "alpha\n");
    TEST_ASSERT(!ws_focused_dirty(fx->ws));

    keys(fx, "iY<Esc>");
    keys(fx, ":w<CR>");
    read_file_expect(scratch, cstr_from_buf(path_a), "Yalpha\n");

    write_file_bytes(cstr_from_buf(path_a), "external\n");
    keys(fx, "iZ<Esc>:w<CR>");
    TEST_ASSERT(fx_message_is(fx, "file changed on disk: use :w! to overwrite"));
    keys(fx, ":w!<CR>");
    read_file_expect(scratch, cstr_from_buf(path_a), "YZalpha\n");

    byte_buffer_clear(command);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT(":vs ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path_b)) == STATUS_OK);
    append_nul(command);
    keys(fx, cstr_from_buf(command));
    keys(fx, "<CR>");
    TEST_ASSERT(ws_view_count(fx->ws) == 2U);
    FX_TEXT(fx, "beta\n");

    byte_buffer_clear(command);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT(":w ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path_a)) == STATUS_OK);
    append_nul(command);
    keys(fx, cstr_from_buf(command));
    keys(fx, "<CR>");
    TEST_ASSERT(fx_message_is(fx, "file already open in another buffer"));
}

/** checks quit guards, buffer switching, and write-and-quit behavior. */
static void check_file_quit(Fx* fx, Arena* scratch, ByteBuffer* path_a, ByteBuffer* path_b) {
    keys(fx, ":q<CR>");
    TEST_ASSERT(ws_view_count(fx->ws) == 1U && !fx->ws->modal.quit_requested);

    keys(fx, ":sp<CR>");
    TEST_ASSERT(ws_view_count(fx->ws) == 2U);
    keys(fx, "iQ<Esc>:qa<CR>");
    TEST_ASSERT(!fx->ws->modal.quit_requested);
    TEST_ASSERT(fx_message_is(fx, "unsaved changes: use :qa! to quit"));
    keys(fx, ":qa!<CR>");
    TEST_ASSERT(fx->ws->modal.quit_requested);
    fx->ws->modal.quit_requested = false;

    keys(fx, ":only<CR>");
    TEST_ASSERT(ws_view_count(fx->ws) == 1U);
    keys(fx, ":wq<CR>");
    TEST_ASSERT(fx->ws->modal.quit_requested);
    read_file_expect(scratch, cstr_from_buf(path_a), "YZQalpha\n");

    fx->ws->modal.quit_requested = false;
    keys(fx, ":enew<CR>");
    FX_TEXT(fx, "");
    TEST_ASSERT(buffer_file_path(fx_buf_c(fx)).len == 0);
    keys(fx, ":b a.txt<CR>");
    FX_TEXT(fx, "YZQalpha\n");
    keys(fx, ":b b.txt<CR>");
    FX_TEXT(fx, "beta\n");
    keys(fx, "iB<Esc>:wa<CR>");
    read_file_expect(scratch, cstr_from_buf(path_b), "Bbeta\n");
    keys(fx, "iC<Esc>:wqa<CR>");
    TEST_ASSERT(fx->ws->modal.quit_requested);
    read_file_expect(scratch, cstr_from_buf(path_b), "BCbeta\n");
}

static void check_buffer_navigation(Fx* fx);

/** checks buffer navigation, lookup, and forced deletion behavior. */
static void test_buffer_commands(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* p1 = make_buf();
    ByteBuffer* p2 = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* p3 = make_buf();
    make_temp_dir_heap(scratch, dir);
    join_path(p1, dir, "first.c");
    join_path(p2, dir, "second.c");
    join_path(sub, dir, "sub");
    ByteBuffer* tmp_sub = make_buf();
    make_temp_dir_heap(scratch, tmp_sub);
    TEST_ASSERT(
        fs_rename_replace(scratch, byte_buffer_slice(tmp_sub), byte_buffer_slice(sub)) == STATUS_OK
    );
    byte_buffer_destroy(tmp_sub);
    join_path(p3, sub, "first.c");
    write_file_bytes(cstr_from_buf(p1), "one");
    write_file_bytes(cstr_from_buf(p2), "two");
    write_file_bytes(cstr_from_buf(p3), "three");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 10, 60);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("e ")) != STATUS_OK);
    BufferId id1 = BUFFER_NULL;
    BufferId id2 = BUFFER_NULL;
    BufferId id3 = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, byte_buffer_slice(p1), &id1) == STATUS_OK);
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, byte_buffer_slice(p2), &id2) == STATUS_OK);
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, byte_buffer_slice(p3), &id3) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), id1) == STATUS_OK);
    FX_TEXT(&fx, "one");
    check_buffer_navigation(&fx);

    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(p3)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(p1)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(p2)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(p3);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(p2);
    byte_buffer_destroy(p1);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** checks buffer navigation, ambiguous matches, missing files, and deletion. */
static void check_buffer_navigation(Fx* fx) {
    keys(fx, ":bn<CR>");
    FX_TEXT(fx, "two");
    keys(fx, ":bn<CR>");
    FX_TEXT(fx, "three");
    keys(fx, ":bp<CR>");
    FX_TEXT(fx, "two");
    keys(fx, "]b");
    FX_TEXT(fx, "three");
    keys(fx, "[b");
    FX_TEXT(fx, "two");
    keys(fx, ":b 1<CR>");
    FX_TEXT(fx, "");
    keys(fx, ":b second.c<CR>");
    FX_TEXT(fx, "two");
    keys(fx, ":b first.c<CR>");
    TEST_ASSERT(fx_message_is(fx, "ambiguous buffer match"));
    keys(fx, ":b sub/first.c<CR>");
    FX_TEXT(fx, "three");
    keys(fx, ":b missing_xyz<CR>");
    TEST_ASSERT(fx_message_is(fx, "buffer not found"));

    keys(fx, "ix<Esc>:bd<CR>");
    TEST_ASSERT(fx_message_is(fx, "unsaved changes: use :bd! to force"));
    keys(fx, ":bd!<CR>");
    TEST_ASSERT(ws_buffer_count(fx->ws) == 3U);
}

/** checks option parsing, validation, storage, and view propagation. */
static void test_options(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "a\nb\nc\n", 10, 60);
    keys(&fx, ":vs<CR>");
    TEST_ASSERT(ws_view_count(fx.ws) == 2U);

    keys(&fx, ":set tabstop 8<CR>");
    keys(&fx, ":set expandtab false<CR>");
    keys(&fx, ":set nowrap<CR>");
    keys(&fx, ":set wordwrap false<CR>");
    keys(&fx, ":set number<CR>");
    keys(&fx, ":set relativenumber true<CR>");
    keys(&fx, ":set width_mode legacy<CR>");
    keys(&fx, ":set undolimit 5<CR>");

    TEST_ASSERT(fx.ws->options.layout.tabstop == 8U);
    TEST_ASSERT(!fx.ws->options.expandtab);
    TEST_ASSERT(!fx.ws->options.layout.wrap);
    TEST_ASSERT(!fx.ws->options.layout.wordwrap);
    TEST_ASSERT(fx.ws->options.layout.show_line_numbers);
    TEST_ASSERT(fx.ws->options.layout.relative_line_numbers);
    TEST_ASSERT(fx.ws->options.layout.width_mode == WIDTH_MODE_LEGACY);
    TEST_ASSERT(fx.ws->options.width_mode_overridden);
    TEST_ASSERT(fx.ws->options.undo_limit == 5U);

    for (ViewId v = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(v);
         v = ws_next_view(fx.ws, v)) {
        const View* view = ws_view_const(fx.ws, v);
        TEST_ASSERT(view->cfg.tabstop == 8U);
        TEST_ASSERT(!view->cfg.wrap);
        TEST_ASSERT(!view->cfg.wordwrap);
        TEST_ASSERT(view->cfg.show_line_numbers);
        TEST_ASSERT(view->cfg.relative_line_numbers);
        TEST_ASSERT(view->cfg.width_mode == WIDTH_MODE_LEGACY);
    }
    TEST_ASSERT(buffer_undo_limit(fx_buf_c(&fx)) == 5U);

    BufferId scratch_id = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx.ws, &scratch_id) == STATUS_OK);
    TEST_ASSERT(buffer_undo_limit(ws_buffer_const(fx.ws, scratch_id)->buf) == 5U);

    keys(&fx, ":set undolimit 0<CR>");
    TEST_ASSERT(fx.ws->options.undo_limit == UNDO_LIMIT_UNLIMITED);
    TEST_ASSERT(buffer_undo_limit(fx_buf_c(&fx)) == UNDO_LIMIT_UNLIMITED);

    keys(&fx, ":set tabstop 99<CR>");
    TEST_ASSERT(fx_message_is(&fx, "tabstop must be between 1 and 32"));
    keys(&fx, ":set width_mode bogus<CR>");
    TEST_ASSERT(fx_message_is(&fx, "width_mode must be unicode or legacy"));
    keys(&fx, ":set noexpandtab<CR>");
    TEST_ASSERT(!fx.ws->options.expandtab);
    keys(&fx, ":set expandtab<CR>");
    TEST_ASSERT(fx.ws->options.expandtab);
    keys(&fx, ":set nonumber<CR>");
    TEST_ASSERT(!fx.ws->options.layout.show_line_numbers);
    keys(&fx, ":set norelativenumber<CR>");
    TEST_ASSERT(!fx.ws->options.layout.relative_line_numbers);

    fx_destroy(&fx);
}

/** checks normal and select mapping, invocation, and removal. */
static void test_map_and_unmap(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* p = make_buf();
    make_temp_dir_heap(scratch, dir);
    join_path(p, dir, "mapped.txt");
    write_file_bytes(cstr_from_buf(p), "abc\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 10, 60);
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, byte_buffer_slice(p), &id) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), id) == STATUS_OK);

    keys(&fx, ":map normal <space>w :write<CR>");
    keys(&fx, ":map normal <space>t :set tabstop 8<CR>");
    keys(&fx, ":map normal H goto_line_start<CR>");
    keys(&fx, ":map normal ]z goto_line_end<CR>");
    keys(&fx, ":map normal [z goto_line_start<CR>");
    keys(&fx, ":map select j move_up<CR>");

    keys(&fx, "iZ<Esc> w");
    read_file_expect(scratch, cstr_from_buf(p), "Zabc\n");
    keys(&fx, " t");
    TEST_ASSERT(fx.ws->options.layout.tabstop == 8U);

    keys(&fx, "]z");
    FX_SELS(&fx, fwd(3, 4));
    keys(&fx, "[z");
    FX_SELS(&fx, fwd(0, 1));

    keys(&fx, "$");
    keys(&fx, "lH");
    FX_SELS(&fx, fwd(0, 1));

    keys(&fx, ":unmap normal H<CR>");
    keys(&fx, "lH");
    FX_SELS(&fx, fwd(1, 2));

    fx_destroy(&fx);
    fx_init_sized(&fx, "line1\nline2\n", 10, 60);
    keys(&fx, ":map select j move_up<CR>");
    keys(&fx, "j");
    FX_SELS(&fx, fwd(6, 7));
    keys(&fx, "vj");
    FX_SELS(&fx, bwd(0, 7));
    keys(&fx, "<Esc>");
    keys(&fx, "j");
    FX_SELS(&fx, fwd(6, 7));

    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(p)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(p);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

static void check_palette_render(Fx* fx);

/** checks palette parsing, theme switching, and rendered role colors. */
static void test_palette_and_themes(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hi\n", 8, 30);

    keys(&fx, ":palette bg #112233<CR>");
    keys(&fx, ":palette fg #aabbcc<CR>");
    keys(&fx, ":palette sel_primary #445566<CR>");
    keys(&fx, ":palette keyword #ff00aa<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_BG), color_rgb(0x11, 0x22, 0x33))
    );
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_FG), color_rgb(0xAA, 0xBB, 0xCC))
    );
    TEST_ASSERT(color_eq(
        theme_role_color(fx.ws->theme, THEME_ROLE_SELECTION_BG), color_rgb(0x44, 0x55, 0x66)
    ));
    TEST_ASSERT(color_eq(
        theme_role_color(fx.ws->theme, THEME_ROLE_SYN_KEYWORD), color_rgb(0xFF, 0x00, 0xAA)
    ));

    fx_render(&fx);
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 1)->bg, color_rgb(0x11, 0x22, 0x33)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 1)->fg, color_rgb(0xAA, 0xBB, 0xCC)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 3, 5)->bg, color_rgb(0x11, 0x22, 0x33)));

    keys(&fx, ":palette bg #zzzzzz<CR>");
    TEST_ASSERT(fx_message_is(&fx, "invalid color (expected #RRGGBB or default)"));
    keys(&fx, ":palette unknown_slot #112233<CR>");
    TEST_ASSERT(fx_message_is(&fx, "unknown palette slot"));

    keys(&fx, ":theme gruvbox<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_BG), color_rgb(0x28, 0x28, 0x28))
    );
    keys(&fx, ":palette nord<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_BG), color_rgb(0x2E, 0x34, 0x40))
    );
    keys(&fx, ":theme light<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_BG), color_rgb(0xF8, 0xFA, 0xFC))
    );
    keys(&fx, ":theme dark<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_BG), color_rgb(0x18, 0x18, 0x1B))
    );
    keys(&fx, ":theme default<CR>");
    Theme* expected = nullptr;
    TEST_ASSERT(theme_create(test_allocator(), &expected) == STATUS_OK);
    TEST_ASSERT(color_eq(
        theme_role_color(fx.ws->theme, THEME_ROLE_BG), theme_role_color(expected, THEME_ROLE_BG)
    ));
    theme_destroy(expected);
    TEST_ASSERT(!color_is_default(theme_role_color(fx.ws->theme, THEME_ROLE_BG)));
    keys(&fx, ":theme terminal<CR>");
    TEST_ASSERT(color_is_default(theme_role_color(fx.ws->theme, THEME_ROLE_BG)));

    check_palette_render(&fx);
    fx_destroy(&fx);
}

/** checks palette roles after applying selected text and command colors. */
static void check_palette_render(Fx* fx) {
    keys(fx, ":set number true<CR>");
    keys(fx, ":palette bg #102030<CR>");
    keys(fx, ":palette fg #405060<CR>");
    keys(fx, ":palette gutter_bg #050607<CR>");
    keys(fx, ":palette gutter_fg #111213<CR>");
    keys(fx, ":palette gutter_active_fg #abcdef<CR>");
    keys(fx, ":palette sel_primary #778899<CR>");
    keys(fx, ":palette command_fg #fedcba<CR>");
    keys(fx, ":palette command_bg #221100<CR>");
    FX_SET(fx, 0, fwd(0, 2));
    fx_render(fx);
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 0, 0)->bg, color_rgb(0x05, 0x06, 0x07)));
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 0, 2)->fg, color_rgb(0xAB, 0xCD, 0xEF)));
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 0, 4)->bg, color_rgb(0x77, 0x88, 0x99)));
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 0, 4)->fg, color_rgb(0x40, 0x50, 0x60)));
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 0, 5)->bg, color_rgb(0xE6, 0xE6, 0xF0)));
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 0, 6)->bg, color_rgb(0x10, 0x20, 0x30)));

    keys(fx, ":x");
    fx_render(fx);
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 7, 0)->fg, color_rgb(0xFE, 0xDC, 0xBA)));
    TEST_ASSERT(color_eq(cell_grid_at(fx->grid, 7, 0)->bg, color_rgb(0x22, 0x11, 0x00)));
    keys(fx, "<Esc>");
}

/** checks prompt editing, viewport layout, and cursor movement. */
static void check_prompt_editing(Fx* fx) {
    keys(fx, ":");
    TEST_ASSERT(fx->ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(fx->ws->view_dims.reserved_rows == 1U);
    TEST_ASSERT(render_cursor_shape(fx->ws) == CURSOR_BAR_STEADY);

    keys(fx, "set wrap");
    fx_render(fx);
    TEST_ASSERT(fx_cell_is(fx, 7, 0, ":"));
    TEST_ASSERT(fx->cursor.visible && fx->cursor.row == 7U && fx->cursor.col == 9U);

    keys(fx, " false");
    fx_render(fx);
    TEST_ASSERT(fx->cursor.visible && fx->cursor.row == 7U && fx->cursor.col == 9U);
    TEST_ASSERT(fx_cell_is(fx, 7, 0, ":"));
    TEST_ASSERT(fx_cell_is(fx, 7, 8, "e"));

    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'w');
    TEST_ASSERT(prompt_text_is(fx, "set wrap "));
    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'a');
    TEST_ASSERT(fx->ws->prompt.cursor == 0);
    keys(fx, "x");
    TEST_ASSERT(prompt_text_is(fx, "xset wrap "));
    keys(fx, "<Left><Del>");
    TEST_ASSERT(prompt_text_is(fx, "set wrap "));
    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'e');
    TEST_ASSERT(fx->ws->prompt.cursor == 9U);
    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    TEST_ASSERT(prompt_text_is(fx, ""));

    keys(fx, "set tabstop 8<Esc>");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx->ws->view_dims.reserved_rows == 0);
    TEST_ASSERT(fx->ws->options.layout.tabstop == 4U);

    keys(fx, ":abc");
    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && fx->ws->view_dims.reserved_rows == 0);

    keys(fx, ":e\xCC\x81\xE6\x97\xA5");
    fx_render(fx);
    TEST_ASSERT(fx->cursor.visible && fx->cursor.row == 7U && fx->cursor.col == 4U);
    keys(fx, "<Left><BS>");
    TEST_ASSERT(prompt_text_is(fx, "\xE6\x97\xA5"));
    keys(fx, "12345678\xE6\x97\xA5");
    fx_render(fx);
    TEST_ASSERT(
        fx->cursor.visible && fx->cursor.row == 7U && fx->cursor.col < fx->ws->view_dims.cols
    );
    keys(fx, "<Esc>");
}

/** checks command completion and edits across the available command choices. */
static void check_prompt_completion(Fx* fx) {
    keys(fx, ":vs<CR>");
    TEST_ASSERT(ws_view_count(fx->ws) == 2U);
    TEST_ASSERT(fx->ws->view_dims.reserved_rows == 0);
    keys(fx, ":only<CR>");

    keys(fx, ":se<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set"));
    keys(fx, " wrap <Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set wrap false"));
    keys(fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set wrap true"));
    fx_key(fx, KEY_TAB, KEY_MOD_SHIFT, 0);
    TEST_ASSERT(prompt_text_is(fx, "set wrap false"));
    keys(fx, "<CR>");
    TEST_ASSERT(!fx->ws->options.layout.wrap);

    keys(fx, ":set tabs<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set tabstop"));
    keys(fx, "<Esc>");
    keys(fx, ":set tabl<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set tabline"));
    keys(fx, " <Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set tabline always"));
    keys(fx, "<Esc>");

    keys(fx, ":map n<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "map next"));
    keys(fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "map normal"));
    keys(fx, "<Esc>");

    keys(fx, ":palette <Tab>");
    TEST_ASSERT(prompt_text_is(fx, "palette bg"));
    keys(fx, "<Esc>");

    keys(fx, ":theme n<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "theme nord"));
    keys(fx, "<Esc>");
}

/** checks path and buffer completion using the prompt's active prefix. */
static void check_prompt_path_completion(
    Fx* fx,
    const ByteBuffer* directory,
    const ByteBuffer* fa,
    const ByteBuffer* fb,
    const ByteBuffer* sub
) {
    ByteBuffer* prefix_cmd = make_buf();
    TEST_ASSERT(byte_buffer_append(prefix_cmd, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(prefix_cmd, byte_buffer_slice(directory)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(prefix_cmd, SLICE_LIT("/a")) == STATUS_OK);
    append_nul(prefix_cmd);
    keys(fx, cstr_from_buf(prefix_cmd));
    keys(fx, "<Tab>");
    ByteBuffer* expect_a = make_buf();
    TEST_ASSERT(byte_buffer_append(expect_a, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_a, byte_buffer_slice(fa)) == STATUS_OK);
    append_nul(expect_a);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect_a)));

    keys(fx, "<Tab>");
    ByteBuffer* expect_b = make_buf();
    TEST_ASSERT(byte_buffer_append(expect_b, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_b, byte_buffer_slice(fb)) == STATUS_OK);
    append_nul(expect_b);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect_b)));

    keys(fx, "<Tab>");
    ByteBuffer* expect_dir = make_buf();
    TEST_ASSERT(byte_buffer_append(expect_dir, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_dir, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_dir, SLICE_LIT("/")) == STATUS_OK);
    append_nul(expect_dir);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect_dir)));

    keys(fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect_a)));
    keys(fx, "<CR>");
    FX_TEXT(fx, "alpha");

    keys(fx, ":enew<CR>");
    FX_TEXT(fx, "");

    ByteBuffer* expect_b_buf = make_buf();
    TEST_ASSERT(byte_buffer_append(expect_b_buf, SLICE_LIT("b ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_b_buf, byte_buffer_slice(fa)) == STATUS_OK);
    append_nul(expect_b_buf);
    keys(fx, ":b a<Tab>");
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect_b_buf)));
    keys(fx, "<Esc>");

    keys(fx, ":b alpha<Tab><CR>");
    FX_TEXT(fx, "alpha");

    byte_buffer_destroy(expect_b_buf);
    byte_buffer_destroy(expect_dir);
    byte_buffer_destroy(expect_b);
    byte_buffer_destroy(expect_a);
    byte_buffer_destroy(prefix_cmd);
}

/** checks prompt editing and completion over isolated filesystem fixtures. */
static void test_prompt_edit(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* fa = make_buf();
    ByteBuffer* fb = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* fc = make_buf();
    make_temp_dir_heap(scratch, dir);
    join_path(fa, dir, "alpha.txt");
    join_path(fb, dir, "apricot.txt");
    join_path(sub, dir, "assets");
    ByteBuffer* tmp_sub = make_buf();
    make_temp_dir_heap(scratch, tmp_sub);
    TEST_ASSERT(
        fs_rename_replace(scratch, byte_buffer_slice(tmp_sub), byte_buffer_slice(sub)) == STATUS_OK
    );
    byte_buffer_destroy(tmp_sub);
    join_path(fc, sub, "nested.txt");
    write_file_bytes(cstr_from_buf(fa), "alpha");
    write_file_bytes(cstr_from_buf(fb), "apricot");
    write_file_bytes(cstr_from_buf(fc), "nested");

    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", 8, 10);
    check_prompt_editing(&fx);
    check_prompt_completion(&fx);
    check_prompt_path_completion(&fx, dir, fa, fb, sub);
    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(fc)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(fa)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(fb)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(fc);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(fb);
    byte_buffer_destroy(fa);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** checks file and text configuration parsing with valid commands. */
static void check_rc_valid(Fx* fx, const ByteBuffer* rc) {
    TEST_ASSERT(ex_load_rc(fx->ws, fx->frame, byte_buffer_slice(rc), false) == STATUS_OK);
    TEST_ASSERT(fx->ws->options.layout.tabstop == 2U);
    TEST_ASSERT(fx->ws->options.layout.relative_line_numbers);
    TEST_ASSERT(fx->ws->options.layout.width_mode == WIDTH_MODE_LEGACY);
    TEST_ASSERT(fx->ws->options.width_mode_overridden);
    TEST_ASSERT(
        color_eq(theme_role_color(fx->ws->theme, THEME_ROLE_BG), color_rgb(0x18, 0x18, 0x1B))
    );
    TEST_ASSERT(color_eq(
        theme_role_color(fx->ws->theme, THEME_ROLE_SELECTION_BG), color_rgb(0x3F, 0x3F, 0x46)
    ));
    keys(fx, " t");
    TEST_ASSERT(fx->ws->options.layout.tabstop == 6U);

    TEST_ASSERT(
        ex_source_text(
            fx->ws, fx->frame,
            slice_from_cstr(
                "\n# comment\n:set \"tabstop\" '4'\n"
                "map normal H \"goto_line_start\"\n"
                "palette fg \\#112233\n"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(fx->ws->options.layout.tabstop == 4U);
    TEST_ASSERT(
        color_eq(theme_role_color(fx->ws->theme, THEME_ROLE_FG), color_rgb(0x11, 0x22, 0x33))
    );
    TEST_ASSERT(
        ex_exec_line(fx->ws, fx->frame, slice_from_cstr("set \"unclosed")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(fx, "unclosed quote"));
}

/** checks skipped configuration options and missing file reporting. */
static void check_rc_skipping(Fx* fx, const ByteBuffer* rc) {
    TEST_ASSERT(ex_load_rc(fx->ws, fx->frame, byte_buffer_slice(rc), true) == STATUS_OK);
    TEST_ASSERT(fx->ws->options.layout.tabstop == 4U);
    TEST_ASSERT(!fx->ws->options.width_mode_overridden);
    TEST_ASSERT(
        ex_load_rc(fx->ws, fx->frame, slice_from_cstr("/tmp/novus-no-such-rc-9999"), false)
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(fx_message_is(fx, "failed to load rc file"));
}

/** checks configuration file diagnostics and their summarized message. */
static void check_rc_file_diagnostics(Fx* fx, Arena* scratch, const ByteBuffer* directory) {
    ByteBuffer* bad_rc = make_buf();
    join_path(bad_rc, directory, "bad.rc");
    write_file_bytes(
        cstr_from_buf(bad_rc), "set tabstop 2\nset bogus_opt 1\n"
                               "# comment on line 3\nset number false\n"
                               "unknown_cmd\n"
    );
    TEST_ASSERT(ex_load_rc(fx->ws, fx->frame, byte_buffer_slice(bad_rc), false) == STATUS_OK);
    TEST_ASSERT(fx->ws->options.layout.tabstop == 2U);
    TEST_ASSERT(!fx->ws->options.layout.show_line_numbers);
    TEST_ASSERT(langconf_error_count(fx->ws->langconf) == 2U);
    ByteBuffer* expect_errs = make_buf();
    TEST_ASSERT(byte_buffer_append(expect_errs, byte_buffer_slice(bad_rc)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_errs, SLICE_LIT(":2: unknown option\n")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_errs, byte_buffer_slice(bad_rc)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_errs, SLICE_LIT(":5: unknown command\n")) == STATUS_OK);
    TEST_ASSERT(slice_eq(langconf_errors(fx->ws->langconf), byte_buffer_slice(expect_errs)));
    TEST_ASSERT(fx->ws->msg_log->message_is_error);
    ByteBuffer* expect_summary = make_buf();
    TEST_ASSERT(
        byte_buffer_append(expect_summary, SLICE_LIT("config: 2 errors, :config-errors; first: "))
        == STATUS_OK
    );
    TEST_ASSERT(byte_buffer_append(expect_summary, byte_buffer_slice(bad_rc)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect_summary, SLICE_LIT(":2: unknown option")) == STATUS_OK);
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len),
        byte_buffer_slice(expect_summary)
    ));
    byte_buffer_destroy(expect_summary);
    byte_buffer_destroy(expect_errs);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(bad_rc)) == STATUS_OK);
    byte_buffer_destroy(bad_rc);
}

/** checks that malformed text reports an error and continues sourcing. */
static void check_rc_text_diagnostics(Fx* fx) {
    TEST_ASSERT(
        ex_source_text(
            fx->ws, fx->frame, slice_from_cstr("set tabstop 6\nset \"unclosed\nset nowrap\n")
        )
        == STATUS_OK
    );
    TEST_ASSERT(fx->ws->options.layout.tabstop == 6U);
    TEST_ASSERT(!fx->ws->options.layout.wrap);
    TEST_ASSERT(langconf_error_count(fx->ws->langconf) == 1U);
    TEST_ASSERT(
        slice_eq(langconf_errors(fx->ws->langconf), slice_from_cstr("<rc>:2: unclosed quote\n"))
    );
    TEST_ASSERT(fx->ws->msg_log->message_is_error);
    TEST_ASSERT(
        fx_message_is(fx, "config: 1 error, :config-errors; first: <rc>:2: unclosed quote")
    );
}

/** checks configuration sourcing, diagnostics, and conditional skipping. */
static void test_rc_source(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* rc = make_buf();
    make_temp_dir_heap(scratch, dir);
    join_path(rc, dir, "custom.rc");
    write_file_bytes(
        cstr_from_buf(rc), "# comment line\n\n   # indented comment\n"
                           "set tabstop 2\nset relativenumber true\n"
                           "set width_mode legacy\n"
                           "map normal <space>t :set tabstop 6\n"
                           "palette bg #18181b\n"
                           "palette sel_primary #3f3f46\n"
    );

    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    check_rc_valid(&fx, rc);
    fx_destroy(&fx);
    fx_init(&fx, "hello\n");
    check_rc_skipping(&fx, rc);
    fx_destroy(&fx);
    fx_init(&fx, "hello\n");
    check_rc_file_diagnostics(&fx, scratch, dir);
    fx_destroy(&fx);
    fx_init(&fx, "hello\n");
    check_rc_text_diagnostics(&fx);
    fx_destroy(&fx);

    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(rc)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(rc);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** checks message validation, empty history, display, reuse, and reopening. */
static void check_messages_reuse(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");

    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages!")) == STATUS_ERR_INVALID);
    TEST_ASSERT(fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "usage: :messages"));

    fx_destroy(&fx);
    fx_init(&fx, "hello\n");

    TEST_ASSERT(fx.ws->msg_log->history_count == 0);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "no messages"));
    u32 after_empty = fx.ws->msg_log->history_count;

    ws_set_message(fx.ws, "");
    TEST_ASSERT(fx.ws->msg_log->history_count == after_empty);

    ws_set_message(fx.ws, "info 1");
    ws_set_error(fx.ws, "err 1");
    ws_post_message(fx.ws, slice_from_cstr("info 2"));
    ws_post_error(fx.ws, slice_from_cstr("err 2"));
    TEST_ASSERT(fx.ws->msg_log->history_count == after_empty + 4U);

    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages arg")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(&fx, "usage: :messages"));

    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    BufferId msg_buf = fx.ws->msg_log->messages_buffer;
    TEST_ASSERT(!buffer_id_is_null(msg_buf));
    TEST_ASSERT(buffer_id_eq(fx_view(&fx)->buffer, msg_buf));
    TEST_ASSERT(!ws_focused_dirty(fx.ws));
    FX_TEXT(
        &fx, "no messages\n"
             "info 1\n"
             "error: err 1\n"
             "info 2\n"
             "error: err 2\n"
             "error: usage: :messages\n"
    );

    u32 buf_count = ws_buffer_count(fx.ws);
    ws_set_message(fx.ws, "info 3");
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(fx.ws) == buf_count);
    TEST_ASSERT(buffer_id_eq(fx.ws->msg_log->messages_buffer, msg_buf));
    FX_TEXT(
        &fx, "no messages\n"
             "info 1\n"
             "error: err 1\n"
             "info 2\n"
             "error: err 2\n"
             "error: usage: :messages\n"
             "info 3\n"
    );

    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("bd")) == STATUS_OK);
    TEST_ASSERT(buffer_id_is_null(fx.ws->msg_log->messages_buffer));
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    TEST_ASSERT(!buffer_id_is_null(fx.ws->msg_log->messages_buffer));

    fx_destroy(&fx);
}

/** checks that message history retains only the newest bounded entries. */
static void check_messages_capacity(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    for (u32 index = 0; index < 70U; index += 1U) {
        char buf[32];
        test_fmt(buf, sizeof(buf), "msg %u", index);
        if ((index % 2U) == 0U) {
            ws_set_message(fx.ws, buf);
        } else {
            ws_set_error(fx.ws, buf);
        }
    }
    TEST_ASSERT(fx.ws->msg_log->history_count == EDITOR_MSG_HISTORY_CAP);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    ByteBuffer* expected = make_buf();
    for (u32 index = 6U; index < 70U; index += 1U) {
        char line[64];
        const char* prefix = "";
        if ((index % 2U) != 0U) {
            prefix = "error: ";
        }
        test_fmt(line, sizeof(line), "%smsg %u\n", prefix, index);
        TEST_ASSERT(byte_buffer_append(expected, slice_from_cstr(line)) == STATUS_OK);
    }
    append_nul(expected);
    FX_TEXT(&fx, cstr_from_buf(expected));
    byte_buffer_destroy(expected);
    fx_destroy(&fx);
}

/** checks message command behavior and bounded history retention. */
static void test_messages_command(void) {
    check_messages_reuse();
    check_messages_capacity();
}

/** checks command history, draft restoration, and completion after recall. */
static void check_command_history(Fx* fx) {
    keys(fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(fx, ""));
    TEST_ASSERT(fx->ws->prompt.hist_cursor == -1);
    keys(fx, "<Esc>");
    keys(fx, ":set tabstop 2<CR>");
    keys(fx, ":set tabstop 2<CR>");
    keys(fx, ":set nowrap<CR>");
    TEST_ASSERT(fx->ws->prompt_hist[PROMPT_HIST_COMMAND].count == 2U);

    keys(fx, ":draft_cmd");
    keys(fx, "<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set nowrap"));
    TEST_ASSERT(fx->ws->prompt.cursor == 10U);
    TEST_ASSERT(!ex_popup_visible(fx->ws));
    keys(fx, "<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set tabstop 2"));
    keys(fx, "<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set tabstop 2"));
    keys(fx, "<Down>");
    TEST_ASSERT(prompt_text_is(fx, "set nowrap"));
    keys(fx, "<Down>");
    TEST_ASSERT(prompt_text_is(fx, "draft_cmd"));
    TEST_ASSERT(fx->ws->prompt.hist_cursor == -1);
    keys(fx, "<Down>");
    TEST_ASSERT(prompt_text_is(fx, "draft_cmd"));
    keys(fx, "<Esc>");

    keys(fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set nowrap"));
    keys(fx, "<BS><BS><BS><BS><BS><BS>t<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "set tabline"));
    keys(fx, "<Esc><Esc>");
}

/** checks search history navigation and preservation of the active match. */
static void check_search_history(Fx* fx) {
    keys(fx, "/beta<CR>");
    keys(fx, "/gamma<CR>");
    FX_SELS(fx, fwd(11, 16));
    keys(fx, "gg");
    FX_SELS(fx, fwd(0, 1));
    keys(fx, "/al");
    FX_SELS(fx, fwd(17, 19));
    keys(fx, "<Up>");
    TEST_ASSERT(prompt_text_is(fx, "gamma"));
    FX_SELS(fx, fwd(11, 16));
    keys(fx, "<Up>");
    TEST_ASSERT(prompt_text_is(fx, "beta"));
    FX_SELS(fx, fwd(6, 10));
    keys(fx, "<Down>");
    TEST_ASSERT(prompt_text_is(fx, "gamma"));
    keys(fx, "<Down>");
    TEST_ASSERT(prompt_text_is(fx, "al"));
    FX_SELS(fx, fwd(17, 19));
    keys(fx, "<Esc>");
    FX_SELS(fx, fwd(0, 1));
}

/** checks substitute and filter history after the search phase records gamma. */
static void check_other_history(Fx* fx) {
    keys(fx, "salpha<CR>");
    keys(fx, "s<Up>");
    TEST_ASSERT(prompt_text_is(fx, "alpha"));
    keys(fx, "<Up>");
    TEST_ASSERT(prompt_text_is(fx, "gamma"));
    keys(fx, "<Esc>");
    keys(fx, "|tr a-z A-Z<CR>");
    keys(fx, "<C-c>");
    TEST_ASSERT(fx->ws->filter.phase == FILTER_IDLE);
    keys(fx, "!<Up>");
    TEST_ASSERT(prompt_text_is(fx, "tr a-z A-Z"));
    keys(fx, "<Esc>");
}

/** checks category isolation and retention after the command phase records nowrap. */
static void check_history_limits(Fx* fx) {
    keys(fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set nowrap"));
    keys(fx, "<Esc>");
    TEST_ASSERT(ex_prompt_open(fx->ws, PROMPT_TREE_ADD) == STATUS_OK);
    keys(fx, "new_file<Up>");
    TEST_ASSERT(prompt_text_is(fx, "new_file"));
    ex_prompt_close(fx->ws);
    keys(fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set nowrap"));
    keys(fx, "<Esc>");
    for (u32 index = 0; index < 40U; index += 1U) {
        char cmd[32];
        test_fmt(cmd, sizeof(cmd), ":set tabstop %u<CR>", (index % 8U) + 1U);
        keys(fx, cmd);
    }
    TEST_ASSERT(fx->ws->prompt_hist[PROMPT_HIST_COMMAND].count == PROMPT_HIST_CAP);
    keys(fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(fx, "set tabstop 8"));
    for (u32 index = 0; index < PROMPT_HIST_CAP; index += 1U) {
        keys(fx, "<Up>");
    }
    TEST_ASSERT(prompt_text_is(fx, "set tabstop 1"));
    keys(fx, "<Esc>");
}

/** checks command, search, substitute, filter, and tree prompt histories. */
static void test_prompt_history(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha beta gamma alpha\n");
    fx.ws->options.auto_completion = true;
    check_command_history(&fx);
    check_search_history(&fx);
    check_other_history(&fx);
    check_history_limits(&fx);
    fx_destroy(&fx);
}

/** creates a directory at a child path under an existing fixture directory. */
static void make_dir(Arena* scratch, const ByteBuffer* parent, const char* name, ByteBuffer* out) {
    join_path(out, parent, name);
    ByteBuffer* tmp = make_buf();
    make_temp_dir_heap(scratch, tmp);
    TEST_ASSERT(
        fs_rename_replace(scratch, byte_buffer_slice(tmp), byte_buffer_slice(out)) == STATUS_OK
    );
    byte_buffer_destroy(tmp);
}

/** checks quoted file completion for both supported quote styles. */
static void check_quoted_paths(
    Fx* fx,
    const ByteBuffer* sub,
    const ByteBuffer* fa,
    const ByteBuffer* fb
) {
    ByteBuffer* cmd = make_buf();
    ByteBuffer* expect = make_buf();

    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT(":e \"")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT("/a")) == STATUS_OK);
    append_nul(cmd);
    keys(fx, cstr_from_buf(cmd));
    keys(fx, "<Tab>");

    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("e \"")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, byte_buffer_slice(fa)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("\"")) == STATUS_OK);
    append_nul(expect);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect)));

    keys(fx, "<Tab>");
    byte_buffer_clear(expect);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("e \"")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, byte_buffer_slice(fb)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("\"")) == STATUS_OK);
    append_nul(expect);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect)));
    keys(fx, "<CR>");
    FX_TEXT(fx, "apricot");

    byte_buffer_clear(cmd);
    byte_buffer_clear(expect);
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT(":e '")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT("/a")) == STATUS_OK);
    append_nul(cmd);
    keys(fx, cstr_from_buf(cmd));
    keys(fx, "<Tab>");
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("e '")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, byte_buffer_slice(fa)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("'")) == STATUS_OK);
    append_nul(expect);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect)));
    keys(fx, "<CR>");
    FX_TEXT(fx, "alpha space");
    byte_buffer_destroy(expect);
    byte_buffer_destroy(cmd);
}

/** checks nested directory and file completion with quoted paths. */
static void check_nested_paths(
    Fx* fx,
    const ByteBuffer* directory,
    const ByteBuffer* sub,
    const ByteBuffer* nested,
    const ByteBuffer* fc
) {
    ByteBuffer* cmd = make_buf();
    ByteBuffer* expect = make_buf();
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, byte_buffer_slice(directory)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT("/s")) == STATUS_OK);
    append_nul(cmd);
    keys(fx, cstr_from_buf(cmd));
    keys(fx, "<Tab>");
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("e \"")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("/")) == STATUS_OK);
    append_nul(expect);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect)));

    keys(fx, "n<Tab>");
    byte_buffer_clear(expect);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("e \"")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, byte_buffer_slice(nested)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("/")) == STATUS_OK);
    append_nul(expect);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect)));

    keys(fx, "in<Tab>");
    byte_buffer_clear(expect);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("e \"")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, byte_buffer_slice(fc)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(expect, SLICE_LIT("\"")) == STATUS_OK);
    append_nul(expect);
    TEST_ASSERT(prompt_text_is(fx, cstr_from_buf(expect)));
    keys(fx, "<CR>");
    FX_TEXT(fx, "inside nested");
    byte_buffer_destroy(expect);
    byte_buffer_destroy(cmd);
}

/** checks mapped action completion and execution. */
static void check_map_completion(Fx* fx) {
    keys(fx, ":map normal H goto_<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "map normal H goto_line"));
    keys(fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(fx, "map normal H goto_last_line"));
    keys(fx, "<Esc>");

    keys(fx, ":map normal H goto_line_e<Tab><CR>");
    keys(fx, "$");
    keys(fx, "l");
    keys(fx, "ggH");
    FX_SELS(fx, fwd(12, 13));
}

/** checks quoted path completion, nested paths, and mapped actions. */
static void test_quote_completion(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* nested = make_buf();
    ByteBuffer* fa = make_buf();
    ByteBuffer* fb = make_buf();
    ByteBuffer* fc = make_buf();
    make_temp_dir_heap(scratch, dir);
    make_dir(scratch, dir, "sub dir", sub);
    make_dir(scratch, sub, "nested dir", nested);
    join_path(fa, sub, "alpha file.txt");
    join_path(fb, sub, "apricot.txt");
    join_path(fc, nested, "inside.txt");
    write_file_bytes(cstr_from_buf(fa), "alpha space");
    write_file_bytes(cstr_from_buf(fb), "apricot");
    write_file_bytes(cstr_from_buf(fc), "inside nested");

    Fx fx = { 0 };
    fx_init(&fx, "start\n");
    check_quoted_paths(&fx, sub, fa, fb);
    check_nested_paths(&fx, dir, sub, nested, fc);
    check_map_completion(&fx);

    fx_destroy(&fx);

    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(fc)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(nested)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(fa)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(fb)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(fc);
    byte_buffer_destroy(fb);
    byte_buffer_destroy(fa);
    byte_buffer_destroy(nested);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

/** runs every command language test case in its registered order. */
int main(void) {
    const TestCase cases[] = {
        { "fs_helpers", test_fs_helpers },
        { "file_and_quit_commands", test_file_quit },
        { "buffer_commands", test_buffer_commands },
        { "set_options_and_propagation", test_options },
        { "map_and_unmap", test_map_and_unmap },
        { "palette_and_themes", test_palette_and_themes },
        { "prompt_editing_scroll_and_completion", test_prompt_edit },
        { "rc_sourcing_and_skip", test_rc_source },
        { "messages_command", test_messages_command },
        { "prompt_history_categories_and_draft", test_prompt_history },
        { "quote_aware_and_map_action_completion", test_quote_completion },
    };
    test_run_all(cases, narrow_u32(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
