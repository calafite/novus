/*
 * author: Walter Linhares
 * created: 2026-11-05
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/keymap.h"
#include "editor/render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void write_file_bytes(const char* path, const char* data) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    size_t len = strlen(data);
    TEST_ASSERT(len == 0 || fwrite(data, 1, len, f) == len);
    TEST_ASSERT(fclose(f) == 0);
}

static void make_temp_dir_heap(Arena* scratch, HeapBuf* out) {
    ByteBuffer* tmp = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &tmp) == STATUS_OK);
    TEST_ASSERT(fs_create_temp_dir(scratch, tmp) == STATUS_OK);
    ByteSlice sl = byte_buffer_slice(tmp);
    out->len = 0;
    TEST_ASSERT(heap_buf_append(out, sl.ptr, sl.len) == STATUS_OK);
    byte_buffer_destroy(tmp);
}

static void read_file_expect_at(
    uint32_t line,
    Arena* scratch,
    const char* path,
    const char* expected
) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &data) == STATUS_OK);
    TEST_ASSERT(fs_read_file(scratch, slice_from_cstr(path), data) == STATUS_OK);
    ByteSlice sl = byte_buffer_slice(data);
    if (!slice_eq(sl, slice_from_cstr(expected))) {
        fprintf(
            stderr, "FAIL %s:%u: got '%.*s' expected '%s'\n", __FILE__, line, (int)sl.len,
            (const char*)sl.ptr, expected
        );
        abort();
    }
    byte_buffer_destroy(data);
}

#define read_file_expect(scratch, path, expected) \
    read_file_expect_at((uint32_t)__LINE__, scratch, path, expected)

static void join_path(HeapBuf* out, const HeapBuf* dir, const char* rel) {
    out->len = 0;
    TEST_ASSERT(heap_buf_append(out, dir->data, dir->len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(out, "/", 1) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(out, rel, (uint64_t)strlen(rel)) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(out, "", 1) == STATUS_OK);
    out->len -= 1U;
}

static const char* cstr_from_buf(const HeapBuf* buf) {
    return (const char*)buf->data;
}

static bool prompt_text_is(const Fx* fx, const char* expect) {
    return slice_eq(
        slice_from_parts(fx->ws.prompt.text.data, fx->ws.prompt.text.len), slice_from_cstr(expect)
    );
}

static void test_fs_helpers(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf f1 = { 0 };
    HeapBuf f2 = { 0 };
    HeapBuf sub = { 0 };
    ByteBuffer* data = nullptr;
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    heap_buf_init(&dir);
    heap_buf_init(&f1);
    heap_buf_init(&f2);
    heap_buf_init(&sub);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &data) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &names) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &entries) == STATUS_OK);

    make_temp_dir_heap(scratch, &dir);
    join_path(&f1, &dir, "zeta.txt");
    join_path(&f2, &dir, "alpha.txt");
    join_path(&sub, &dir, "mid_dir");
    write_file_bytes(cstr_from_buf(&f1), "z");
    write_file_bytes(cstr_from_buf(&f2), "hello world");

    HeapBuf tmp_sub = { 0 };
    heap_buf_init(&tmp_sub);
    make_temp_dir_heap(scratch, &tmp_sub);
    TEST_ASSERT(
        fs_rename_replace(
            scratch, slice_from_parts(tmp_sub.data, tmp_sub.len),
            slice_from_parts(sub.data, sub.len)
        )
        == STATUS_OK
    );
    heap_buf_destroy(&tmp_sub);

    TEST_ASSERT(fs_read_file(scratch, slice_from_parts(f2.data, f2.len), data) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(data), slice_from_cstr("hello world")));
    TEST_ASSERT(
        fs_read_file(scratch, slice_from_parts(sub.data, sub.len), data) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        fs_read_file(scratch, slice_from_cstr("/tmp/novus-does-not-exist-9999"), data)
        == STATUS_ERR_NOT_FOUND
    );

    TEST_ASSERT(
        fs_list_dir(scratch, slice_from_parts(dir.data, dir.len), names, entries) == STATUS_OK
    );
    uint64_t count = byte_buffer_length(entries) / (uint64_t)sizeof(FsDirEntry);
    TEST_ASSERT(count == 3U);
    const FsDirEntry* recs = (const FsDirEntry*)byte_buffer_data(entries);
    const uint8_t* name_bytes = byte_buffer_data(names);
    ByteSlice n0 = slice_from_parts(name_bytes + recs[0].name_off, recs[0].name_len);
    ByteSlice n1 = slice_from_parts(name_bytes + recs[1].name_off, recs[1].name_len);
    ByteSlice n2 = slice_from_parts(name_bytes + recs[2].name_off, recs[2].name_len);
    TEST_ASSERT(slice_eq(n0, slice_from_cstr("alpha.txt")) && !recs[0].is_dir);
    TEST_ASSERT(slice_eq(n1, slice_from_cstr("mid_dir")) && recs[1].is_dir);
    TEST_ASSERT(slice_eq(n2, slice_from_cstr("zeta.txt")) && !recs[2].is_dir);

    ByteBuffer* rc_path = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &rc_path) == STATUS_OK);
    ExecStatus rc_st = fs_default_rc_path(rc_path);
    const char* xdg = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    if ((xdg != nullptr && xdg[0] != '\0') || (home != nullptr && home[0] != '\0')) {
        TEST_ASSERT(rc_st == STATUS_OK);
        TEST_ASSERT(slice_ends_with(byte_buffer_slice(rc_path), slice_from_cstr("novus/rc")));
    }
    byte_buffer_destroy(rc_path);

    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f1.data, f1.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f2.data, f2.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);

    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    byte_buffer_destroy(data);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&f2);
    heap_buf_destroy(&f1);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_file_and_quit_commands(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf pa = { 0 };
    HeapBuf pb = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&pa);
    heap_buf_init(&pb);
    make_temp_dir_heap(scratch, &dir);
    join_path(&pa, &dir, "a.txt");
    join_path(&pb, &dir, "b.txt");
    write_file_bytes(cstr_from_buf(&pa), "alpha\n");
    write_file_bytes(cstr_from_buf(&pb), "beta\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 10, 60);

    HeapBuf cmd = { 0 };
    heap_buf_init(&cmd);
    TEST_ASSERT(heap_buf_append(&cmd, ":e ", 3) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, pa.data, pa.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1) == STATUS_OK);
    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<CR>");
    FX_TEXT(&fx, "alpha\n");

    keys(&fx, "iX<Esc>");
    FX_TEXT(&fx, "Xalpha\n");
    keys(&fx, ":e<CR>");
    TEST_ASSERT(fx_message_is(&fx, "unsaved changes: use :e! to reload"));
    FX_TEXT(&fx, "Xalpha\n");

    keys(&fx, ":e!<CR>");
    FX_TEXT(&fx, "alpha\n");
    TEST_ASSERT(!ws_focused_dirty(&fx.ws));

    keys(&fx, "iY<Esc>");
    keys(&fx, ":w<CR>");
    read_file_expect(scratch, cstr_from_buf(&pa), "Yalpha\n");

    write_file_bytes(cstr_from_buf(&pa), "external\n");
    keys(&fx, "iZ<Esc>:w<CR>");
    TEST_ASSERT(fx_message_is(&fx, "file changed on disk: use :w! to overwrite"));
    keys(&fx, ":w!<CR>");
    read_file_expect(scratch, cstr_from_buf(&pa), "YZalpha\n");

    cmd.len = 0;
    TEST_ASSERT(heap_buf_append(&cmd, ":vs ", 4) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, pb.data, pb.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1) == STATUS_OK);
    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<CR>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 2U);
    FX_TEXT(&fx, "beta\n");

    cmd.len = 0;
    TEST_ASSERT(heap_buf_append(&cmd, ":w ", 3) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, pa.data, pa.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1) == STATUS_OK);
    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx_message_is(&fx, "file already open in another buffer"));

    keys(&fx, ":q<CR>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 1U && !fx.ws.quit_requested);

    keys(&fx, ":sp<CR>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 2U);
    keys(&fx, "iQ<Esc>:qa<CR>");
    TEST_ASSERT(!fx.ws.quit_requested);
    TEST_ASSERT(fx_message_is(&fx, "unsaved changes: use :qa! to quit"));
    keys(&fx, ":qa!<CR>");
    TEST_ASSERT(fx.ws.quit_requested);
    fx.ws.quit_requested = false;

    keys(&fx, ":only<CR>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 1U);
    keys(&fx, ":wq<CR>");
    TEST_ASSERT(fx.ws.quit_requested);
    read_file_expect(scratch, cstr_from_buf(&pa), "YZQalpha\n");

    fx.ws.quit_requested = false;
    keys(&fx, ":enew<CR>");
    FX_TEXT(&fx, "");
    TEST_ASSERT(buffer_file_path(fx_buf_c(&fx)).len == 0);
    keys(&fx, ":b a.txt<CR>");
    FX_TEXT(&fx, "YZQalpha\n");
    keys(&fx, ":b b.txt<CR>");
    FX_TEXT(&fx, "beta\n");
    keys(&fx, "iB<Esc>:wa<CR>");
    read_file_expect(scratch, cstr_from_buf(&pb), "Bbeta\n");
    keys(&fx, "iC<Esc>:wqa<CR>");
    TEST_ASSERT(fx.ws.quit_requested);
    read_file_expect(scratch, cstr_from_buf(&pb), "BCbeta\n");

    fx_destroy(&fx);
    heap_buf_destroy(&cmd);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(pa.data, pa.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(pb.data, pb.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&pb);
    heap_buf_destroy(&pa);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_buffer_commands(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf p1 = { 0 };
    HeapBuf p2 = { 0 };
    HeapBuf sub = { 0 };
    HeapBuf p3 = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&p1);
    heap_buf_init(&p2);
    heap_buf_init(&sub);
    heap_buf_init(&p3);
    make_temp_dir_heap(scratch, &dir);
    join_path(&p1, &dir, "first.c");
    join_path(&p2, &dir, "second.c");
    join_path(&sub, &dir, "sub");
    HeapBuf tmp_sub = { 0 };
    heap_buf_init(&tmp_sub);
    make_temp_dir_heap(scratch, &tmp_sub);
    TEST_ASSERT(
        fs_rename_replace(
            scratch, slice_from_parts(tmp_sub.data, tmp_sub.len),
            slice_from_parts(sub.data, sub.len)
        )
        == STATUS_OK
    );
    heap_buf_destroy(&tmp_sub);
    join_path(&p3, &sub, "first.c");
    write_file_bytes(cstr_from_buf(&p1), "one");
    write_file_bytes(cstr_from_buf(&p2), "two");
    write_file_bytes(cstr_from_buf(&p3), "three");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 10, 60);
    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("e ")) != STATUS_OK);
    BufferId id1 = BUFFER_NULL;
    BufferId id2 = BUFFER_NULL;
    BufferId id3 = BUFFER_NULL;
    TEST_ASSERT(
        ws_open_file(&fx.ws, fx.frame, slice_from_parts(p1.data, p1.len), &id1) == STATUS_OK
    );
    TEST_ASSERT(
        ws_open_file(&fx.ws, fx.frame, slice_from_parts(p2.data, p2.len), &id2) == STATUS_OK
    );
    TEST_ASSERT(
        ws_open_file(&fx.ws, fx.frame, slice_from_parts(p3.data, p3.len), &id3) == STATUS_OK
    );
    TEST_ASSERT(ws_set_view_buffer(&fx.ws, fx.ws.focus, id1) == STATUS_OK);
    FX_TEXT(&fx, "one");

    keys(&fx, ":bn<CR>");
    FX_TEXT(&fx, "two");
    keys(&fx, ":bn<CR>");
    FX_TEXT(&fx, "three");
    keys(&fx, ":bp<CR>");
    FX_TEXT(&fx, "two");
    keys(&fx, "]b");
    FX_TEXT(&fx, "three");
    keys(&fx, "[b");
    FX_TEXT(&fx, "two");
    keys(&fx, ":b 1<CR>");
    FX_TEXT(&fx, "");
    keys(&fx, ":b second.c<CR>");
    FX_TEXT(&fx, "two");
    keys(&fx, ":b first.c<CR>");
    TEST_ASSERT(fx_message_is(&fx, "ambiguous buffer match"));
    keys(&fx, ":b sub/first.c<CR>");
    FX_TEXT(&fx, "three");
    keys(&fx, ":b missing_xyz<CR>");
    TEST_ASSERT(fx_message_is(&fx, "buffer not found"));

    keys(&fx, "ix<Esc>:bd<CR>");
    TEST_ASSERT(fx_message_is(&fx, "unsaved changes: use :bd! to force"));
    keys(&fx, ":bd!<CR>");
    TEST_ASSERT(ws_buffer_count(&fx.ws) == 3U);

    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(p3.data, p3.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(p1.data, p1.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(p2.data, p2.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&p3);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&p2);
    heap_buf_destroy(&p1);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_set_options_and_propagation(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "a\nb\nc\n", 10, 60);
    keys(&fx, ":vs<CR>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 2U);

    keys(&fx, ":set tabstop 8<CR>");
    keys(&fx, ":set expandtab false<CR>");
    keys(&fx, ":set nowrap<CR>");
    keys(&fx, ":set wordwrap false<CR>");
    keys(&fx, ":set number<CR>");
    keys(&fx, ":set relativenumber true<CR>");
    keys(&fx, ":set width_mode legacy<CR>");
    keys(&fx, ":set undolimit 5<CR>");

    TEST_ASSERT(fx.ws.options.layout.tabstop == 8U);
    TEST_ASSERT(!fx.ws.options.expandtab);
    TEST_ASSERT(!fx.ws.options.layout.wrap);
    TEST_ASSERT(!fx.ws.options.layout.wordwrap);
    TEST_ASSERT(fx.ws.options.layout.show_line_numbers);
    TEST_ASSERT(fx.ws.options.layout.relative_line_numbers);
    TEST_ASSERT(fx.ws.options.layout.width_mode == WIDTH_MODE_LEGACY);
    TEST_ASSERT(fx.ws.options.width_mode_overridden);
    TEST_ASSERT(fx.ws.options.undo_limit == 5U);

    for (ViewId v = ws_view_next_id(&fx.ws, VIEW_NULL); !view_id_is_null(v);
         v = ws_view_next_id(&fx.ws, v)) {
        const View* view = ws_view_const(&fx.ws, v);
        TEST_ASSERT(view->cfg.tabstop == 8U);
        TEST_ASSERT(!view->cfg.wrap);
        TEST_ASSERT(!view->cfg.wordwrap);
        TEST_ASSERT(view->cfg.show_line_numbers);
        TEST_ASSERT(view->cfg.relative_line_numbers);
        TEST_ASSERT(view->cfg.width_mode == WIDTH_MODE_LEGACY);
    }
    TEST_ASSERT(buffer_undo_limit(fx_buf_c(&fx)) == 5U);

    BufferId scratch_id = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(&fx.ws, &scratch_id) == STATUS_OK);
    TEST_ASSERT(buffer_undo_limit(ws_buffer_const(&fx.ws, scratch_id)->buf) == 5U);

    keys(&fx, ":set undolimit 0<CR>");
    TEST_ASSERT(fx.ws.options.undo_limit == UNDO_LIMIT_UNLIMITED);
    TEST_ASSERT(buffer_undo_limit(fx_buf_c(&fx)) == UNDO_LIMIT_UNLIMITED);

    keys(&fx, ":set tabstop 99<CR>");
    TEST_ASSERT(fx_message_is(&fx, "tabstop must be between 1 and 32"));
    keys(&fx, ":set width_mode bogus<CR>");
    TEST_ASSERT(fx_message_is(&fx, "width_mode must be unicode or legacy"));
    keys(&fx, ":set noexpandtab<CR>");
    TEST_ASSERT(!fx.ws.options.expandtab);
    keys(&fx, ":set expandtab<CR>");
    TEST_ASSERT(fx.ws.options.expandtab);
    keys(&fx, ":set nonumber<CR>");
    TEST_ASSERT(!fx.ws.options.layout.show_line_numbers);
    keys(&fx, ":set norelativenumber<CR>");
    TEST_ASSERT(!fx.ws.options.layout.relative_line_numbers);

    fx_destroy(&fx);
}

static void test_map_and_unmap(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf p = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&p);
    make_temp_dir_heap(scratch, &dir);
    join_path(&p, &dir, "mapped.txt");
    write_file_bytes(cstr_from_buf(&p), "abc\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 10, 60);
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(&fx.ws, fx.frame, slice_from_parts(p.data, p.len), &id) == STATUS_OK);
    TEST_ASSERT(ws_set_view_buffer(&fx.ws, fx.ws.focus, id) == STATUS_OK);

    keys(&fx, ":map normal <space>w :write<CR>");
    keys(&fx, ":map normal <space>t :set tabstop 8<CR>");
    keys(&fx, ":map normal H goto_line_start<CR>");
    keys(&fx, ":map normal ]z goto_line_end<CR>");
    keys(&fx, ":map normal [z goto_line_start<CR>");
    keys(&fx, ":map select j move_up<CR>");

    keys(&fx, "iZ<Esc> w");
    read_file_expect(scratch, cstr_from_buf(&p), "Zabc\n");
    keys(&fx, " t");
    TEST_ASSERT(fx.ws.options.layout.tabstop == 8U);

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
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(p.data, p.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&p);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_palette_and_themes(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hi\n", 8, 30);

    keys(&fx, ":palette bg #112233<CR>");
    keys(&fx, ":palette fg #aabbcc<CR>");
    keys(&fx, ":palette sel_primary #445566<CR>");
    keys(&fx, ":palette keyword #ff00aa<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_BG), color_rgb(0x11, 0x22, 0x33))
    );
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_FG), color_rgb(0xAA, 0xBB, 0xCC))
    );
    TEST_ASSERT(color_eq(
        theme_role_color(fx.ws.theme, THEME_ROLE_SELECTION_BG), color_rgb(0x44, 0x55, 0x66)
    ));
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_SYN_KEYWORD), color_rgb(0xFF, 0x00, 0xAA))
    );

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
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_BG), color_rgb(0x28, 0x28, 0x28))
    );
    keys(&fx, ":palette nord<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_BG), color_rgb(0x2E, 0x34, 0x40))
    );
    keys(&fx, ":theme light<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_BG), color_rgb(0xF8, 0xFA, 0xFC))
    );
    keys(&fx, ":theme dark<CR>");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_BG), color_rgb(0x18, 0x18, 0x1B))
    );
    keys(&fx, ":theme default<CR>");
    Theme* expected = nullptr;
    TEST_ASSERT(theme_create(allocator_heap(), &expected) == STATUS_OK);
    TEST_ASSERT(color_eq(
        theme_role_color(fx.ws.theme, THEME_ROLE_BG), theme_role_color(expected, THEME_ROLE_BG)
    ));
    theme_destroy(expected);
    TEST_ASSERT(!color_is_default(theme_role_color(fx.ws.theme, THEME_ROLE_BG)));
    keys(&fx, ":theme terminal<CR>");
    TEST_ASSERT(color_is_default(theme_role_color(fx.ws.theme, THEME_ROLE_BG)));

    keys(&fx, ":set number true<CR>");
    keys(&fx, ":palette bg #102030<CR>");
    keys(&fx, ":palette fg #405060<CR>");
    keys(&fx, ":palette gutter_bg #050607<CR>");
    keys(&fx, ":palette gutter_fg #111213<CR>");
    keys(&fx, ":palette gutter_active_fg #abcdef<CR>");
    keys(&fx, ":palette sel_primary #778899<CR>");
    keys(&fx, ":palette command_fg #fedcba<CR>");
    keys(&fx, ":palette command_bg #221100<CR>");
    FX_SET(&fx, 0, fwd(0, 2));
    fx_render(&fx);
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 0)->bg, color_rgb(0x05, 0x06, 0x07)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 2)->fg, color_rgb(0xAB, 0xCD, 0xEF)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 4)->bg, color_rgb(0x77, 0x88, 0x99)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 4)->fg, color_rgb(0x40, 0x50, 0x60)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 5)->bg, color_rgb(0xE6, 0xE6, 0xF0)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 6)->bg, color_rgb(0x10, 0x20, 0x30)));

    keys(&fx, ":x");
    fx_render(&fx);
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 7, 0)->fg, color_rgb(0xFE, 0xDC, 0xBA)));
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 7, 0)->bg, color_rgb(0x22, 0x11, 0x00)));
    keys(&fx, "<Esc>");

    fx_destroy(&fx);
}

static void test_prompt_editing_scroll_and_completion(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf fa = { 0 };
    HeapBuf fb = { 0 };
    HeapBuf sub = { 0 };
    HeapBuf fc = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&fa);
    heap_buf_init(&fb);
    heap_buf_init(&sub);
    heap_buf_init(&fc);
    make_temp_dir_heap(scratch, &dir);
    join_path(&fa, &dir, "alpha.txt");
    join_path(&fb, &dir, "apricot.txt");
    join_path(&sub, &dir, "assets");
    HeapBuf tmp_sub = { 0 };
    heap_buf_init(&tmp_sub);
    make_temp_dir_heap(scratch, &tmp_sub);
    TEST_ASSERT(
        fs_rename_replace(
            scratch, slice_from_parts(tmp_sub.data, tmp_sub.len),
            slice_from_parts(sub.data, sub.len)
        )
        == STATUS_OK
    );
    heap_buf_destroy(&tmp_sub);
    join_path(&fc, &sub, "nested.txt");
    write_file_bytes(cstr_from_buf(&fa), "alpha");
    write_file_bytes(cstr_from_buf(&fb), "apricot");
    write_file_bytes(cstr_from_buf(&fc), "nested");

    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", 8, 10);
    keys(&fx, ":");
    TEST_ASSERT(fx.ws.mode == MODE_COMMAND);
    TEST_ASSERT(fx.ws.reserved_rows == 1U);
    TEST_ASSERT(render_cursor_shape(&fx.ws) == CURSOR_BAR_STEADY);

    keys(&fx, "set wrap");
    fx_render(&fx);
    TEST_ASSERT(fx_cell_is(&fx, 7, 0, ":"));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 7U && fx.cursor.col == 9U);

    keys(&fx, " false");
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 7U && fx.cursor.col == 9U);
    TEST_ASSERT(fx_cell_is(&fx, 7, 0, ":"));
    TEST_ASSERT(fx_cell_is(&fx, 7, 8, "e"));

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'w');
    TEST_ASSERT(prompt_text_is(&fx, "set wrap "));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'a');
    TEST_ASSERT(fx.ws.prompt.cursor == 0);
    keys(&fx, "x");
    TEST_ASSERT(prompt_text_is(&fx, "xset wrap "));
    keys(&fx, "<Left><Del>");
    TEST_ASSERT(prompt_text_is(&fx, "set wrap "));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'e');
    TEST_ASSERT(fx.ws.prompt.cursor == 9U);
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    TEST_ASSERT(prompt_text_is(&fx, ""));

    keys(&fx, "set tabstop 8<Esc>");
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);
    TEST_ASSERT(fx.ws.reserved_rows == 0);
    TEST_ASSERT(fx.ws.options.layout.tabstop == 4U);

    keys(&fx, ":abc");
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL && fx.ws.reserved_rows == 0);

    keys(&fx, ":e\xCC\x81\xE6\x97\xA5");
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 7U && fx.cursor.col == 4U);
    keys(&fx, "<Left><BS>");
    TEST_ASSERT(prompt_text_is(&fx, "\xE6\x97\xA5"));
    keys(&fx, "12345678\xE6\x97\xA5");
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == 7U && fx.cursor.col < fx.ws.cols);
    keys(&fx, "<Esc>");

    keys(&fx, ":vs<CR>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 2U);
    TEST_ASSERT(fx.ws.reserved_rows == 0);
    keys(&fx, ":only<CR>");

    keys(&fx, ":se<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set"));
    keys(&fx, " wrap <Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set wrap false"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set wrap true"));
    fx_key(&fx, KEY_TAB, KEY_MOD_SHIFT, 0);
    TEST_ASSERT(prompt_text_is(&fx, "set wrap false"));
    keys(&fx, "<CR>");
    TEST_ASSERT(!fx.ws.options.layout.wrap);

    keys(&fx, ":set tabs<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabstop"));
    keys(&fx, "<Esc>");
    keys(&fx, ":set tabl<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabline"));
    keys(&fx, " <Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabline always"));
    keys(&fx, "<Esc>");

    keys(&fx, ":map n<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "map next"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "map normal"));
    keys(&fx, "<Esc>");

    keys(&fx, ":palette <Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "palette bg"));
    keys(&fx, "<Esc>");

    keys(&fx, ":theme n<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "theme nord"));
    keys(&fx, "<Esc>");

    HeapBuf prefix_cmd = { 0 };
    heap_buf_init(&prefix_cmd);
    TEST_ASSERT(heap_buf_append(&prefix_cmd, ":e ", 3) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&prefix_cmd, dir.data, dir.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&prefix_cmd, "/a", 2) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&prefix_cmd, "", 1) == STATUS_OK);
    keys(&fx, (const char*)prefix_cmd.data);
    keys(&fx, "<Tab>");
    HeapBuf expect_a = { 0 };
    heap_buf_init(&expect_a);
    TEST_ASSERT(heap_buf_append(&expect_a, "e ", 2) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_a, fa.data, fa.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_a, "", 1) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect_a.data));

    keys(&fx, "<Tab>");
    HeapBuf expect_b = { 0 };
    heap_buf_init(&expect_b);
    TEST_ASSERT(heap_buf_append(&expect_b, "e ", 2) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_b, fb.data, fb.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_b, "", 1) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect_b.data));

    keys(&fx, "<Tab>");
    HeapBuf expect_dir = { 0 };
    heap_buf_init(&expect_dir);
    TEST_ASSERT(heap_buf_append(&expect_dir, "e ", 2) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_dir, sub.data, sub.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_dir, "/", 1) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_dir, "", 1) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect_dir.data));

    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect_a.data));
    keys(&fx, "<CR>");
    FX_TEXT(&fx, "alpha");

    keys(&fx, ":enew<CR>");
    FX_TEXT(&fx, "");

    HeapBuf expect_b_buf = { 0 };
    heap_buf_init(&expect_b_buf);
    TEST_ASSERT(heap_buf_append(&expect_b_buf, "b ", 2) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_b_buf, fa.data, fa.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_b_buf, "", 1) == STATUS_OK);
    keys(&fx, ":b a<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect_b_buf.data));
    keys(&fx, "<Esc>");

    keys(&fx, ":b alpha<Tab><CR>");
    FX_TEXT(&fx, "alpha");

    heap_buf_destroy(&expect_b_buf);
    heap_buf_destroy(&expect_dir);
    heap_buf_destroy(&expect_b);
    heap_buf_destroy(&expect_a);
    heap_buf_destroy(&prefix_cmd);
    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(fc.data, fc.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(fa.data, fa.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(fb.data, fb.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&fc);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&fb);
    heap_buf_destroy(&fa);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_rc_sourcing_and_skip(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf rc = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&rc);
    make_temp_dir_heap(scratch, &dir);
    join_path(&rc, &dir, "custom.rc");
    write_file_bytes(
        cstr_from_buf(&rc), "# comment line\n"
                            "\n"
                            "   # indented comment\n"
                            "set tabstop 2\n"
                            "set relativenumber true\n"
                            "set width_mode legacy\n"
                            "map normal <space>t :set tabstop 6\n"
                            "palette bg #18181b\n"
                            "palette sel_primary #3f3f46\n"
    );

    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    TEST_ASSERT(
        ex_load_rc(&fx.ws, fx.frame, slice_from_parts(rc.data, rc.len), false) == STATUS_OK
    );
    TEST_ASSERT(fx.ws.options.layout.tabstop == 2U);
    TEST_ASSERT(fx.ws.options.layout.relative_line_numbers);
    TEST_ASSERT(fx.ws.options.layout.width_mode == WIDTH_MODE_LEGACY);
    TEST_ASSERT(fx.ws.options.width_mode_overridden);
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_BG), color_rgb(0x18, 0x18, 0x1B))
    );
    TEST_ASSERT(color_eq(
        theme_role_color(fx.ws.theme, THEME_ROLE_SELECTION_BG), color_rgb(0x3F, 0x3F, 0x46)
    ));

    keys(&fx, " t");
    TEST_ASSERT(fx.ws.options.layout.tabstop == 6U);

    TEST_ASSERT(
        ex_source_text(
            &fx.ws, fx.frame,
            slice_from_cstr(
                "\n"
                "# comment\n"
                ":set \"tabstop\" '4'\n"
                "map normal H \"goto_line_start\"\n"
                "palette fg \\#112233\n"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(fx.ws.options.layout.tabstop == 4U);
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws.theme, THEME_ROLE_FG), color_rgb(0x11, 0x22, 0x33))
    );
    TEST_ASSERT(
        ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("set \"unclosed")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(&fx, "unclosed quote"));
    fx_destroy(&fx);

    fx_init(&fx, "hello\n");
    TEST_ASSERT(ex_load_rc(&fx.ws, fx.frame, slice_from_parts(rc.data, rc.len), true) == STATUS_OK);
    TEST_ASSERT(fx.ws.options.layout.tabstop == 4U);
    TEST_ASSERT(!fx.ws.options.width_mode_overridden);

    TEST_ASSERT(
        ex_load_rc(&fx.ws, fx.frame, slice_from_cstr("/tmp/novus-no-such-rc-9999"), false)
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(fx_message_is(&fx, "failed to load rc file"));
    fx_destroy(&fx);

    HeapBuf bad_rc = { 0 };
    heap_buf_init(&bad_rc);
    join_path(&bad_rc, &dir, "bad.rc");
    write_file_bytes(
        cstr_from_buf(&bad_rc), "set tabstop 2\n"
                                "set bogus_opt 1\n"
                                "# comment on line 3\n"
                                "set number false\n"
                                "unknown_cmd\n"
    );
    fx_init(&fx, "hello\n");
    TEST_ASSERT(
        ex_load_rc(&fx.ws, fx.frame, slice_from_parts(bad_rc.data, bad_rc.len), false) == STATUS_OK
    );
    TEST_ASSERT(fx.ws.options.layout.tabstop == 2U);
    TEST_ASSERT(!fx.ws.options.layout.show_line_numbers);
    TEST_ASSERT(langconf_error_count(fx.ws.langconf) == 2U);
    HeapBuf expect_errs = { 0 };
    heap_buf_init(&expect_errs);
    TEST_ASSERT(heap_buf_append(&expect_errs, bad_rc.data, bad_rc.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_errs, ":2: unknown option\n", 19) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_errs, bad_rc.data, bad_rc.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_errs, ":5: unknown command\n", 20) == STATUS_OK);
    TEST_ASSERT(slice_eq(
        langconf_errors(fx.ws.langconf), slice_from_parts(expect_errs.data, expect_errs.len)
    ));
    TEST_ASSERT(fx.ws.message_is_error);
    HeapBuf expect_summary = { 0 };
    heap_buf_init(&expect_summary);
    TEST_ASSERT(
        heap_buf_append(&expect_summary, "config: 2 errors, :config-errors; first: ", 41)
        == STATUS_OK
    );
    TEST_ASSERT(heap_buf_append(&expect_summary, bad_rc.data, bad_rc.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect_summary, ":2: unknown option", 18) == STATUS_OK);
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx.ws.message, fx.ws.message_len),
        slice_from_parts(expect_summary.data, expect_summary.len)
    ));
    heap_buf_destroy(&expect_summary);
    heap_buf_destroy(&expect_errs);
    fx_destroy(&fx);

    fx_init(&fx, "hello\n");
    TEST_ASSERT(
        ex_source_text(
            &fx.ws, fx.frame,
            slice_from_cstr(
                "set tabstop 6\n"
                "set \"unclosed\n"
                "set nowrap\n"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(fx.ws.options.layout.tabstop == 6U);
    TEST_ASSERT(!fx.ws.options.layout.wrap);
    TEST_ASSERT(langconf_error_count(fx.ws.langconf) == 1U);
    TEST_ASSERT(
        slice_eq(langconf_errors(fx.ws.langconf), slice_from_cstr("<rc>:2: unclosed quote\n"))
    );
    TEST_ASSERT(fx.ws.message_is_error);
    TEST_ASSERT(
        fx_message_is(&fx, "config: 1 error, :config-errors; first: <rc>:2: unclosed quote")
    );
    fx_destroy(&fx);

    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(bad_rc.data, bad_rc.len)) == STATUS_OK);
    heap_buf_destroy(&bad_rc);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(rc.data, rc.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&rc);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_messages_command(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");

    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages!")) == STATUS_ERR_INVALID);
    TEST_ASSERT(fx.ws.message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "usage: :messages"));

    fx_destroy(&fx);
    fx_init(&fx, "hello\n");

    TEST_ASSERT(fx.ws.msg_history_count == 0);
    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    TEST_ASSERT(!fx.ws.message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "no messages"));
    uint32_t after_empty = fx.ws.msg_history_count;

    ws_set_message(&fx.ws, "");
    TEST_ASSERT(fx.ws.msg_history_count == after_empty);

    ws_set_message(&fx.ws, "info 1");
    ws_set_error(&fx.ws, "err 1");
    ws_set_message_bytes(&fx.ws, slice_from_cstr("info 2"));
    ws_set_error_bytes(&fx.ws, slice_from_cstr("err 2"));
    TEST_ASSERT(fx.ws.msg_history_count == after_empty + 4U);

    TEST_ASSERT(
        ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages arg")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(&fx, "usage: :messages"));

    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    BufferId msg_buf = fx.ws.messages_buffer;
    TEST_ASSERT(!buffer_id_is_null(msg_buf));
    TEST_ASSERT(buffer_id_eq(fx_view(&fx)->buffer, msg_buf));
    TEST_ASSERT(!ws_focused_dirty(&fx.ws));
    FX_TEXT(
        &fx, "no messages\n"
             "info 1\n"
             "error: err 1\n"
             "info 2\n"
             "error: err 2\n"
             "error: usage: :messages\n"
    );

    uint32_t buf_count = ws_buffer_count(&fx.ws);
    ws_set_message(&fx.ws, "info 3");
    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(&fx.ws) == buf_count);
    TEST_ASSERT(buffer_id_eq(fx.ws.messages_buffer, msg_buf));
    FX_TEXT(
        &fx, "no messages\n"
             "info 1\n"
             "error: err 1\n"
             "info 2\n"
             "error: err 2\n"
             "error: usage: :messages\n"
             "info 3\n"
    );

    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("bd")) == STATUS_OK);
    TEST_ASSERT(buffer_id_is_null(fx.ws.messages_buffer));
    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    TEST_ASSERT(!buffer_id_is_null(fx.ws.messages_buffer));

    fx_destroy(&fx);
    fx_init(&fx, "hello\n");
    for (uint32_t i = 0; i < 70U; i += 1U) {
        char buf[32];
        test_fmt(buf, sizeof(buf), "msg %u", i);
        if ((i % 2U) == 0U) {
            ws_set_message(&fx.ws, buf);
        } else {
            ws_set_error(&fx.ws, buf);
        }
    }
    TEST_ASSERT(fx.ws.msg_history_count == EDITOR_MSG_HISTORY_CAP);
    TEST_ASSERT(ex_exec_line(&fx.ws, fx.frame, slice_from_cstr("messages")) == STATUS_OK);
    HeapBuf expected = { 0 };
    heap_buf_init(&expected);
    for (uint32_t i = 6U; i < 70U; i += 1U) {
        char line[64];
        test_fmt(line, sizeof(line), "%smsg %u\n", (i % 2U) != 0U ? "error: " : "", i);
        TEST_ASSERT(heap_buf_append(&expected, line, strlen(line)) == STATUS_OK);
    }
    TEST_ASSERT(heap_buf_append(&expected, "", 1U) == STATUS_OK);
    FX_TEXT(&fx, (const char*)expected.data);
    heap_buf_destroy(&expected);
    fx_destroy(&fx);
}

static void test_prompt_history_categories_and_draft(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha beta gamma alpha\n");
    fx.ws.options.auto_completion = true;

    keys(&fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(&fx, ""));
    TEST_ASSERT(fx.ws.prompt.hist_cursor == -1);
    keys(&fx, "<Esc>");

    keys(&fx, ":set tabstop 2<CR>");
    keys(&fx, ":set tabstop 2<CR>");
    keys(&fx, ":set nowrap<CR>");
    TEST_ASSERT(fx.ws.prompt_hist[PROMPT_HIST_COMMAND].count == 2U);

    keys(&fx, ":draft_cmd");
    keys(&fx, "<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set nowrap"));
    TEST_ASSERT(fx.ws.prompt.cursor == 10U);
    TEST_ASSERT(!ex_prompt_popup_visible(&fx.ws));
    keys(&fx, "<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabstop 2"));
    keys(&fx, "<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabstop 2"));
    keys(&fx, "<Down>");
    TEST_ASSERT(prompt_text_is(&fx, "set nowrap"));
    keys(&fx, "<Down>");
    TEST_ASSERT(prompt_text_is(&fx, "draft_cmd"));
    TEST_ASSERT(fx.ws.prompt.hist_cursor == -1);
    keys(&fx, "<Down>");
    TEST_ASSERT(prompt_text_is(&fx, "draft_cmd"));
    keys(&fx, "<Esc>");

    keys(&fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set nowrap"));
    keys(&fx, "<BS><BS><BS><BS><BS><BS>t<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabline"));
    keys(&fx, "<Esc><Esc>");

    keys(&fx, "/beta<CR>");
    keys(&fx, "/gamma<CR>");
    FX_SELS(&fx, fwd(11, 16));
    keys(&fx, "gg");
    FX_SELS(&fx, fwd(0, 1));

    keys(&fx, "/al");
    FX_SELS(&fx, fwd(17, 19));
    keys(&fx, "<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "gamma"));
    FX_SELS(&fx, fwd(11, 16));
    keys(&fx, "<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "beta"));
    FX_SELS(&fx, fwd(6, 10));
    keys(&fx, "<Down>");
    TEST_ASSERT(prompt_text_is(&fx, "gamma"));
    keys(&fx, "<Down>");
    TEST_ASSERT(prompt_text_is(&fx, "al"));
    FX_SELS(&fx, fwd(17, 19));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(0, 1));

    keys(&fx, "salpha<CR>");
    keys(&fx, "s<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "alpha"));
    keys(&fx, "<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "gamma"));
    keys(&fx, "<Esc>");

    keys(&fx, "|tr a-z A-Z<CR>");
    keys(&fx, "<C-c>");
    TEST_ASSERT(fx.ws.filter.phase == FILTER_IDLE);
    keys(&fx, "!<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "tr a-z A-Z"));
    keys(&fx, "<Esc>");

    keys(&fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set nowrap"));
    keys(&fx, "<Esc>");

    TEST_ASSERT(ex_prompt_open(&fx.ws, PROMPT_TREE_ADD) == STATUS_OK);
    keys(&fx, "new_file<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "new_file"));
    ex_prompt_close(&fx.ws);
    keys(&fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set nowrap"));
    keys(&fx, "<Esc>");

    for (uint32_t i = 0; i < 40U; i += 1U) {
        char cmd[32];
        test_fmt(cmd, sizeof(cmd), ":set tabstop %u<CR>", (i % 8U) + 1U);
        keys(&fx, cmd);
    }
    TEST_ASSERT(fx.ws.prompt_hist[PROMPT_HIST_COMMAND].count == PROMPT_HIST_CAP);
    keys(&fx, ":<Up>");
    TEST_ASSERT(prompt_text_is(&fx, "set tabstop 8"));
    for (uint32_t i = 0; i < PROMPT_HIST_CAP; i += 1U) {
        keys(&fx, "<Up>");
    }
    TEST_ASSERT(prompt_text_is(&fx, "set tabstop 1"));
    keys(&fx, "<Esc>");

    fx_destroy(&fx);
}

static void make_dir(Arena* scratch, const HeapBuf* parent, const char* name, HeapBuf* out) {
    join_path(out, parent, name);
    HeapBuf tmp = { 0 };
    heap_buf_init(&tmp);
    make_temp_dir_heap(scratch, &tmp);
    TEST_ASSERT(
        fs_rename_replace(
            scratch, slice_from_parts(tmp.data, tmp.len), slice_from_parts(out->data, out->len)
        )
        == STATUS_OK
    );
    heap_buf_destroy(&tmp);
}

static void test_quote_aware_and_map_action_completion(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf sub = { 0 };
    HeapBuf nested = { 0 };
    HeapBuf fa = { 0 };
    HeapBuf fb = { 0 };
    HeapBuf fc = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&sub);
    heap_buf_init(&nested);
    heap_buf_init(&fa);
    heap_buf_init(&fb);
    heap_buf_init(&fc);

    make_temp_dir_heap(scratch, &dir);
    make_dir(scratch, &dir, "sub dir", &sub);
    make_dir(scratch, &sub, "nested dir", &nested);
    join_path(&fa, &sub, "alpha file.txt");
    join_path(&fb, &sub, "apricot.txt");
    join_path(&fc, &nested, "inside.txt");
    write_file_bytes(cstr_from_buf(&fa), "alpha space");
    write_file_bytes(cstr_from_buf(&fb), "apricot");
    write_file_bytes(cstr_from_buf(&fc), "inside nested");

    Fx fx = { 0 };
    fx_init(&fx, "start\n");

    HeapBuf cmd = { 0 };
    HeapBuf expect = { 0 };
    heap_buf_init(&cmd);
    heap_buf_init(&expect);

    TEST_ASSERT(heap_buf_append(&cmd, ":e \"", 4U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, sub.data, sub.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "/a", 2U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1U) == STATUS_OK);
    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<Tab>");

    TEST_ASSERT(heap_buf_append(&expect, "e \"", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, fa.data, fa.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "\"", 1U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "", 1U) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect.data));

    keys(&fx, "<Tab>");
    expect.len = 0;
    TEST_ASSERT(heap_buf_append(&expect, "e \"", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, fb.data, fb.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "\"", 1U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "", 1U) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect.data));
    keys(&fx, "<CR>");
    FX_TEXT(&fx, "apricot");

    cmd.len = 0;
    expect.len = 0;
    TEST_ASSERT(heap_buf_append(&cmd, ":e '", 4U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, sub.data, sub.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "/a", 2U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1U) == STATUS_OK);
    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<Tab>");
    TEST_ASSERT(heap_buf_append(&expect, "e '", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, fa.data, fa.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "'", 1U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "", 1U) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect.data));
    keys(&fx, "<CR>");
    FX_TEXT(&fx, "alpha space");

    cmd.len = 0;
    expect.len = 0;
    TEST_ASSERT(heap_buf_append(&cmd, ":e ", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, dir.data, dir.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "/s", 2U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1U) == STATUS_OK);
    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<Tab>");
    TEST_ASSERT(heap_buf_append(&expect, "e \"", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, sub.data, sub.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "/", 1U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "", 1U) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect.data));

    keys(&fx, "n<Tab>");
    expect.len = 0;
    TEST_ASSERT(heap_buf_append(&expect, "e \"", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, nested.data, nested.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "/", 1U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "", 1U) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect.data));

    keys(&fx, "in<Tab>");
    expect.len = 0;
    TEST_ASSERT(heap_buf_append(&expect, "e \"", 3U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, fc.data, fc.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "\"", 1U) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&expect, "", 1U) == STATUS_OK);
    TEST_ASSERT(prompt_text_is(&fx, (const char*)expect.data));
    keys(&fx, "<CR>");
    FX_TEXT(&fx, "inside nested");

    keys(&fx, ":map normal H goto_<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "map normal H goto_line"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_text_is(&fx, "map normal H goto_last_line"));
    keys(&fx, "<Esc>");

    keys(&fx, ":map normal H goto_line_e<Tab><CR>");
    keys(&fx, "$");
    keys(&fx, "l");
    keys(&fx, "ggH");
    FX_SELS(&fx, fwd(12, 13));

    heap_buf_destroy(&expect);
    heap_buf_destroy(&cmd);
    fx_destroy(&fx);

    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(fc.data, fc.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(nested.data, nested.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(fa.data, fa.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(fb.data, fb.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&fc);
    heap_buf_destroy(&fb);
    heap_buf_destroy(&fa);
    heap_buf_destroy(&nested);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

int main(void) {
    const TestCase cases[] = {
        { "fs_helpers", test_fs_helpers },
        { "file_and_quit_commands", test_file_and_quit_commands },
        { "buffer_commands", test_buffer_commands },
        { "set_options_and_propagation", test_set_options_and_propagation },
        { "map_and_unmap", test_map_and_unmap },
        { "palette_and_themes", test_palette_and_themes },
        { "prompt_editing_scroll_and_completion", test_prompt_editing_scroll_and_completion },
        { "rc_sourcing_and_skip", test_rc_sourcing_and_skip },
        { "messages_command", test_messages_command },
        { "prompt_history_categories_and_draft", test_prompt_history_categories_and_draft },
        { "quote_aware_and_map_action_completion", test_quote_aware_and_map_action_completion },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
