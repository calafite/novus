/*
 * author: Walter Linhares
 * created: 2026-11-07
 * modified: 2026-12-28
 */
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/picker.h"
#include "editor/render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void write_file_bytes(const char* path, const char* data) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    size_t len = strlen(data);
    TEST_ASSERT(len == 0 || fwrite(data, 1, len, f) == len);
    TEST_ASSERT(fclose(f) == 0);
}

static ByteBuffer* make_buf(void) {
    ByteBuffer* buf = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &buf) == STATUS_OK);
    return buf;
}

static const char* cstr_of(const ByteBuffer* buf) {
    return (const char*)byte_buffer_data(buf);
}

static void append_nul(ByteBuffer* buf) {
    TEST_ASSERT(byte_buffer_append(buf, slice_from_parts((const uint8_t*)"", 1)) == STATUS_OK);
}

static void join_cstr(ByteBuffer* out, const ByteBuffer* dir, const char* rel) {
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_append(out, byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(rel)) == STATUS_OK);
    append_nul(out);
    TEST_ASSERT(byte_buffer_resize(out, byte_buffer_length(out) - 1U) == STATUS_OK);
}

static void make_temp_dir_heap(Arena* scratch, ByteBuffer* out) {
    byte_buffer_clear(out);
    TEST_ASSERT(fs_temp_dir(scratch, out) == STATUS_OK);
}

static void make_subdir(
    Arena* scratch,
    const ByteBuffer* parent,
    const char* name,
    ByteBuffer* out
) {
    join_cstr(out, parent, name);
    ByteBuffer* tmp = make_buf();
    make_temp_dir_heap(scratch, tmp);
    TEST_ASSERT(
        fs_rename_replace(scratch, byte_buffer_slice(tmp), byte_buffer_slice(out)) == STATUS_OK
    );
    byte_buffer_destroy(tmp);
}

static bool picker_has_label(const PickerState* p, const char* want) {
    ByteSlice target = slice_from_cstr(want);
    uint32_t count = picker_item_count(p);
    for (uint32_t i = 0; i < count; i += 1U) {
        if (slice_eq(picker_item_label(p, picker_item_at(p, i)), target)) {
            return true;
        }
    }
    return false;
}

static int32_t match_rank_of(const PickerState* p, const char* want) {
    ByteSlice target = slice_from_cstr(want);
    uint32_t count = picker_match_count(p);
    for (uint32_t i = 0; i < count; i += 1U) {
        const PickerMatch* m = picker_match_at(p, i);
        if (slice_eq(picker_item_label(p, picker_item_at(p, m->item_idx)), target)) {
            return i32_from_u64(i);
        }
    }
    return -1;
}

static bool row_contains(const Fx* fx, uint16_t row, const char* needle) {
    uint8_t text[256];
    uint64_t len = 0;
    for (uint16_t c = 0; c < fx->ws->view_dims.cols && len < sizeof(text); c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        text[len] = b.len == 1U ? b.ptr[0] : '?';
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

static void test_file_discovery_skips_git_cache_and_symlink_cycles(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* deep = make_buf();
    ByteBuffer* git_dir = make_buf();
    ByteBuffer* cache_dir = make_buf();
    ByteBuffer* f_alpha = make_buf();
    ByteBuffer* f_beta = make_buf();
    ByteBuffer* f_gamma = make_buf();
    ByteBuffer* f_git = make_buf();
    ByteBuffer* f_cache = make_buf();
    ByteBuffer* ln_loop = make_buf();
    ByteBuffer* ln_sub = make_buf();
    ByteBuffer* ln_file = make_buf();
    ByteBuffer* ln_broken = make_buf();

    make_temp_dir_heap(scratch, dir);
    make_subdir(scratch, dir, "sub", sub);
    make_subdir(scratch, sub, "deep", deep);
    make_subdir(scratch, dir, ".git", git_dir);
    make_subdir(scratch, dir, ".cache", cache_dir);

    join_cstr(f_alpha, dir, "alpha.c");
    join_cstr(f_beta, sub, "beta.c");
    join_cstr(f_gamma, deep, "gamma.txt");
    join_cstr(f_git, git_dir, "HEAD");
    join_cstr(f_cache, cache_dir, "index");
    join_cstr(ln_loop, dir, "loop");
    join_cstr(ln_sub, dir, "link_sub");
    join_cstr(ln_file, dir, "link_file");
    join_cstr(ln_broken, dir, "broken");

    write_file_bytes(cstr_of(f_alpha), "alpha\n");
    write_file_bytes(cstr_of(f_beta), "beta\n");
    write_file_bytes(cstr_of(f_gamma), "gamma\n");
    write_file_bytes(cstr_of(f_git), "ref: refs/heads/main\n");
    write_file_bytes(cstr_of(f_cache), "cached\n");

    TEST_ASSERT(
        fs_create_symlink(scratch, SLICE_LIT("."), byte_buffer_slice(ln_loop)) == STATUS_OK
    );
    TEST_ASSERT(
        fs_create_symlink(scratch, SLICE_LIT("sub"), byte_buffer_slice(ln_sub)) == STATUS_OK
    );
    TEST_ASSERT(
        fs_create_symlink(scratch, SLICE_LIT("alpha.c"), byte_buffer_slice(ln_file)) == STATUS_OK
    );
    TEST_ASSERT(
        fs_create_symlink(scratch, SLICE_LIT("no_such_target"), byte_buffer_slice(ln_broken))
        == STATUS_OK
    );

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 16, 60);
    TEST_ASSERT(picker_open_files(fx.ws, fx.frame, byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_FILES);
    TEST_ASSERT(picker_item_count(&fx.ws->picker) == 4U);
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "alpha.c"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "link_file"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "sub/beta.c"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "sub/deep/gamma.txt"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, ".git/HEAD"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, ".cache/index"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, "loop/alpha.c"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, "link_sub/beta.c"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, "broken"));

    const PickerItem* first = picker_item_at(&fx.ws->picker, 0U);
    TEST_ASSERT(slice_eq(picker_item_label(&fx.ws->picker, first), slice_from_cstr("alpha.c")));
    TEST_ASSERT(slice_eq(picker_item_path(&fx.ws->picker, first), byte_buffer_slice(f_alpha)));

    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);

    TEST_ASSERT(
        picker_open_files(fx.ws, fx.frame, slice_from_cstr("/tmp/novus-no-such-dir-9999"))
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);

    TEST_ASSERT(
        picker_open_files(fx.ws, fx.frame, byte_buffer_slice(f_alpha)) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);

    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(ln_broken)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(ln_file)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(ln_sub)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(ln_loop)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f_cache)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f_git)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f_gamma)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f_beta)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f_alpha)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(cache_dir)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(git_dir)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(deep)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);

    byte_buffer_destroy(ln_broken);
    byte_buffer_destroy(ln_file);
    byte_buffer_destroy(ln_sub);
    byte_buffer_destroy(ln_loop);
    byte_buffer_destroy(f_cache);
    byte_buffer_destroy(f_git);
    byte_buffer_destroy(f_gamma);
    byte_buffer_destroy(f_beta);
    byte_buffer_destroy(f_alpha);
    byte_buffer_destroy(cache_dir);
    byte_buffer_destroy(git_dir);
    byte_buffer_destroy(deep);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

static void test_file_discovery_respects_gitignore(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* build_dir = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* git_dir = make_buf();
    ByteBuffer* files[10];
    for (uint32_t i = 0; i < 10U; i += 1U) {
        files[i] = make_buf();
    }

    make_temp_dir_heap(scratch, dir);
    make_subdir(scratch, dir, "build", build_dir);
    make_subdir(scratch, dir, "sub", sub);
    make_subdir(scratch, dir, ".git", git_dir);

    join_cstr(files[0], dir, ".gitignore");
    join_cstr(files[1], dir, "main.c");
    join_cstr(files[2], dir, "debug.log");
    join_cstr(files[3], dir, "keep.log");
    join_cstr(files[4], build_dir, "out.txt");
    join_cstr(files[5], sub, ".gitignore");
    join_cstr(files[6], sub, "app.c");
    join_cstr(files[7], sub, "secret.txt");
    join_cstr(files[8], sub, "subkeep.log");
    join_cstr(files[9], git_dir, "HEAD");

    write_file_bytes(cstr_of(files[0]), "*.log\nbuild/\n!keep.log\n");
    write_file_bytes(cstr_of(files[1]), "int main(void) { return 0; }\n");
    write_file_bytes(cstr_of(files[2]), "ignored\n");
    write_file_bytes(cstr_of(files[3]), "kept\n");
    write_file_bytes(cstr_of(files[4]), "ignored build\n");
    write_file_bytes(cstr_of(files[5]), "secret.txt\n!subkeep.log\n");
    write_file_bytes(cstr_of(files[6]), "int app(void) { return 1; }\n");
    write_file_bytes(cstr_of(files[7]), "secret\n");
    write_file_bytes(cstr_of(files[8]), "subkept\n");
    write_file_bytes(cstr_of(files[9]), "ref: refs/heads/main\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 16, 60);
    TEST_ASSERT(picker_open_files(fx.ws, fx.frame, byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(picker_has_label(&fx.ws->picker, ".gitignore"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "main.c"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "keep.log"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "sub/.gitignore"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "sub/app.c"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "sub/subkeep.log"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, "debug.log"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, "build/out.txt"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, "sub/secret.txt"));
    TEST_ASSERT(!picker_has_label(&fx.ws->picker, ".git/HEAD"));
    TEST_ASSERT(picker_item_count(&fx.ws->picker) == 6U);

    keys(&fx, "<Esc>");
    fx_destroy(&fx);
    for (uint32_t i = 0; i < 10U; i += 1U) {
        TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(files[i])) == STATUS_OK);
        byte_buffer_destroy(files[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(git_dir)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(build_dir)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(git_dir);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(build_dir);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

static void test_fuzzy_matching_and_ranking(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* sub_foo = make_buf();
    ByteBuffer* sub_src = make_buf();
    ByteBuffer* files[8];
    for (uint32_t i = 0; i < 8U; i += 1U) {
        files[i] = make_buf();
    }

    make_temp_dir_heap(scratch, dir);
    make_subdir(scratch, dir, "foo", sub_foo);
    make_subdir(scratch, dir, "src", sub_src);

    join_cstr(files[0], dir, "axbxc.c");
    join_cstr(files[1], dir, "abcdef.c");
    join_cstr(files[2], sub_foo, "bar_baz.c");
    join_cstr(files[3], sub_src, "foo.c");
    join_cstr(files[4], dir, "foobar.c");
    join_cstr(files[5], dir, "foo_bar.c");
    join_cstr(files[6], dir, "fooBar.c");
    join_cstr(files[7], dir, "Foo.c");

    for (uint32_t i = 0; i < 8U; i += 1U) {
        write_file_bytes(cstr_of(files[i]), "x\n");
    }

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 16, 60);
    TEST_ASSERT(picker_open_files(fx.ws, fx.frame, byte_buffer_slice(dir)) == STATUS_OK);

    keys(&fx, "abc");
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "abcdef.c") == 0);
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "axbxc.c") == 1);

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    keys(&fx, "foo");
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "src/foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "foo/bar_baz.c") >= 0);
    TEST_ASSERT(
        match_rank_of(&fx.ws->picker, "src/foo.c") < match_rank_of(&fx.ws->picker, "foo/bar_baz.c")
    );
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "Foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "foobar.c") >= 0);

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    keys(&fx, "fb");
    TEST_ASSERT(
        match_rank_of(&fx.ws->picker, "foo_bar.c") < match_rank_of(&fx.ws->picker, "foobar.c")
    );
    TEST_ASSERT(
        match_rank_of(&fx.ws->picker, "fooBar.c") < match_rank_of(&fx.ws->picker, "foobar.c")
    );

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    keys(&fx, "Foo");
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "Foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "foo.c") == -1);
    TEST_ASSERT(match_rank_of(&fx.ws->picker, "foobar.c") == -1);
    keys(&fx, "<Esc>");

    uint32_t pos[8] = { 0 };
    uint32_t n = picker_match_positions(
        slice_from_cstr("src/editor/picker.c"), slice_from_cstr("pic"), pos, 8U
    );
    TEST_ASSERT(n == 3U && pos[0] == 11U && pos[1] == 12U && pos[2] == 13U);

    n = picker_match_positions(slice_from_cstr("a_b.c"), slice_from_cstr("ab"), pos, 8U);
    TEST_ASSERT(n == 2U && pos[0] == 0U && pos[1] == 2U);

    n = picker_match_positions(
        slice_from_cstr("a/\xC3\xA9.c"), slice_from_cstr("\xC3\xA9"), pos, 8U
    );
    TEST_ASSERT(n == 1U && pos[0] == 2U);

    fx_destroy(&fx);
    for (uint32_t i = 0; i < 8U; i += 1U) {
        TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(files[i])) == STATUS_OK);
        byte_buffer_destroy(files[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub_src)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub_foo)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(sub_src);
    byte_buffer_destroy(sub_foo);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

static void test_file_picker_interactive_open_split_and_cancel(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* f1 = make_buf();
    ByteBuffer* f2 = make_buf();
    ByteBuffer* f3 = make_buf();
    make_temp_dir_heap(scratch, dir);
    make_subdir(scratch, dir, "sub", sub);
    join_cstr(f1, dir, "one.txt");
    join_cstr(f2, sub, "two.txt");
    join_cstr(f3, sub, "three.txt");
    write_file_bytes(cstr_of(f1), "first\n");
    write_file_bytes(cstr_of(f2), "second\n");
    write_file_bytes(cstr_of(f3), "third\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "orig\n", 14, 60);

    ByteBuffer* cmd = make_buf();
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT(":files ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, byte_buffer_slice(dir)) == STATUS_OK);
    append_nul(cmd);

    keys(&fx, cstr_of(cmd));
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_match_count(&fx.ws->picker) == 3U);

    keys(&fx, "two<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_TEXT(&fx, "second\n");

    keys(&fx, cstr_of(cmd));
    keys(&fx, "<CR>");
    keys(&fx, "thr<C-v>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(ws_view_count(fx.ws) == 2U);
    TEST_ASSERT(ws_split_node_const(fx.ws, session_root(fx.ws->session))->kind == SPLIT_VERTICAL);
    FX_TEXT(&fx, "third\n");

    keys(&fx, cstr_of(cmd));
    keys(&fx, "<CR>");
    keys(&fx, "one<C-s>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(ws_view_count(fx.ws) == 3U);
    FX_TEXT(&fx, "first\n");

    keys(&fx, " f");
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_FILES);
    keys(&fx, "abc<Left><BS>z<Home>q<End>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx.ws->picker.query), slice_from_cstr("qazc")));
    keys(&fx, "<Left><Del>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx.ws->picker.query), slice_from_cstr("qaz")));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'w');
    TEST_ASSERT(byte_buffer_length(fx.ws->picker.query) == 0U);
    fx_paste(&fx, "hello\nworld");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx.ws->picker.query), slice_from_cstr("helloworld")));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_TEXT(&fx, "first\n");

    byte_buffer_destroy(cmd);
    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f3)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f2)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f1)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(sub)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(f3);
    byte_buffer_destroy(f2);
    byte_buffer_destroy(f1);
    byte_buffer_destroy(sub);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

static void test_buffer_picker_dirty_and_unnamed(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* f1 = make_buf();
    ByteBuffer* f2 = make_buf();
    make_temp_dir_heap(scratch, dir);
    join_cstr(f1, dir, "alpha.txt");
    join_cstr(f2, dir, "beta.txt");
    write_file_bytes(cstr_of(f1), "alpha\n");
    write_file_bytes(cstr_of(f2), "beta\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "scratch\n", 14, 70);
    keys(&fx, "i!<Esc>");

    ByteBuffer* e1 = make_buf();
    ByteBuffer* e2 = make_buf();
    TEST_ASSERT(byte_buffer_append(e1, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(e1, byte_buffer_slice(f1)) == STATUS_OK);
    append_nul(e1);
    TEST_ASSERT(byte_buffer_append(e2, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(e2, byte_buffer_slice(f2)) == STATUS_OK);
    append_nul(e2);

    keys(&fx, cstr_of(e1));
    keys(&fx, "<CR>");
    keys(&fx, cstr_of(e2));
    keys(&fx, "<CR>");
    keys(&fx, "i*<Esc>");

    keys(&fx, " b");
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_BUFFERS);
    TEST_ASSERT(picker_item_count(&fx.ws->picker) == 3U);
    TEST_ASSERT(picker_has_label(&fx.ws->picker, "[No Name] [+]"));
    TEST_ASSERT(picker_has_label(&fx.ws->picker, cstr_of(f1)));

    ByteBuffer* dirty_f2 = make_buf();
    TEST_ASSERT(byte_buffer_append(dirty_f2, byte_buffer_slice(f2)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(dirty_f2, SLICE_LIT(" [+]")) == STATUS_OK);
    append_nul(dirty_f2);
    TEST_ASSERT(picker_has_label(&fx.ws->picker, cstr_of(dirty_f2)));
    byte_buffer_destroy(dirty_f2);

    keys(&fx, "<Down>");
    TEST_ASSERT(fx.ws->picker.selected == 1U);
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'n');
    TEST_ASSERT(fx.ws->picker.selected == 2U);
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'p');
    TEST_ASSERT(fx.ws->picker.selected == 1U);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_TEXT(&fx, "alpha\n");

    keys(&fx, ":ls<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_BUFFERS);
    keys(&fx, "No Name<CR>");
    FX_TEXT(&fx, "!scratch\n");

    keys(&fx, ":buffers<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    keys(&fx, "beta<C-v>");
    TEST_ASSERT(ws_view_count(fx.ws) == 2U);
    FX_TEXT(&fx, "*beta\n");

    byte_buffer_destroy(e2);
    byte_buffer_destroy(e1);
    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f2)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(f1)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(f2);
    byte_buffer_destroy(f1);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

static void test_picker_rendering_and_tiny_terminals(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* files[12];
    for (uint32_t i = 0; i < 12U; i += 1U) {
        files[i] = make_buf();
    }
    make_temp_dir_heap(scratch, dir);
    for (uint32_t i = 0; i < 12U; i += 1U) {
        char name[32];
        snprintf(name, sizeof(name), "item_%02u.txt", i);
        join_cstr(files[i], dir, name);
        write_file_bytes(cstr_of(files[i]), "body\n");
    }

    Fx fx = { 0 };
    fx_init_sized(&fx, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\n", 15, 50);
    TEST_ASSERT(picker_open_files(fx.ws, fx.frame, byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BAR_STEADY);

    keys(&fx, "item");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;

    uint16_t box_w = 40U;
    uint16_t box_h = 12U;
    uint16_t box_x = 5U;
    uint16_t box_y = 1U;
    TEST_ASSERT(fx_cell_is(&fx, box_y, box_x, "\xE2\x94\x8C"));
    TEST_ASSERT(fx_cell_is(&fx, box_y, u16_from_u32(box_x + box_w - 1U), "\xE2\x94\x90"));
    TEST_ASSERT(fx_cell_is(&fx, u16_from_u32(box_y + 2U), box_x, "\xE2\x94\x9C"));
    TEST_ASSERT(fx_cell_is(&fx, u16_from_u32(box_y + box_h - 1U), box_x, "\xE2\x94\x94"));
    TEST_ASSERT(row_contains(&fx, box_y, "Files (12/12)"));
    TEST_ASSERT(fx_cell_is(&fx, u16_from_u32(box_y + 1U), u16_from_u32(box_x + 1U), ">"));
    TEST_ASSERT(fx.cursor.visible);
    TEST_ASSERT(fx.cursor.row == box_y + 1U);
    TEST_ASSERT(fx.cursor.col == box_x + 3U + 4U);

    uint16_t first_row = u16_from_u32(box_y + 3U);
    uint16_t second_row = u16_from_u32(box_y + 4U);
    const Cell* sel_cell = cell_grid_at(fx.grid, first_row, u16_from_u32(box_x + 2U));
    const Cell* unsel_cell = cell_grid_at(fx.grid, second_row, u16_from_u32(box_x + 2U));
    const Cell* match_cell = cell_grid_at(fx.grid, first_row, u16_from_u32(box_x + 3U));
    TEST_ASSERT(color_eq(sel_cell->bg, theme_role_color(theme, THEME_ROLE_PICKER_SEL_BG)));
    TEST_ASSERT(color_eq(unsel_cell->bg, theme_role_color(theme, THEME_ROLE_PICKER_BG)));
    TEST_ASSERT(color_eq(match_cell->fg, theme_role_color(theme, THEME_ROLE_PICKER_MATCH_FG)));
    TEST_ASSERT((match_cell->attrs & CELL_ATTR_BOLD) != 0);
    TEST_ASSERT(color_eq(match_cell->bg, theme_role_color(theme, THEME_ROLE_PICKER_SEL_BG)));

    keys(&fx, "<PgDn><PgDn>");
    fx_render(&fx);
    TEST_ASSERT(fx.ws->picker.selected == 11U);
    TEST_ASSERT(fx.ws->picker.scroll_top > 0U);

    const uint16_t tiny_sizes[][2] = {
        { 4, 10 },
        { 2, 7 },
        { 1, 1 },
        { 0, 0 },
    };
    for (uint32_t i = 0; i < 4U; i += 1U) {
        uint16_t r = tiny_sizes[i][0];
        uint16_t c = tiny_sizes[i][1];
        cell_grid_destroy(fx.grid);
        ws_resize(fx.ws, r, c);
        TEST_ASSERT(cell_grid_create(allocator_heap(), r, c, &fx.grid) == STATUS_OK);
        fx_render(&fx);
        if (r > 0U && c > 0U) {
            TEST_ASSERT(fx.cursor.visible);
            TEST_ASSERT(fx.cursor.row < r && fx.cursor.col < c);
        }
    }

    keys(&fx, "<Esc>");
    fx_destroy(&fx);
    for (uint32_t i = 0; i < 12U; i += 1U) {
        TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(files[i])) == STATUS_OK);
        byte_buffer_destroy(files[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
}

int main(void) {
    static const TestCase cases[] = {
        { "file_discovery_skips_git_cache_and_symlink_cycles",
          test_file_discovery_skips_git_cache_and_symlink_cycles },
        { "file_discovery_respects_gitignore", test_file_discovery_respects_gitignore },
        { "fuzzy_matching_and_ranking", test_fuzzy_matching_and_ranking },
        { "file_picker_interactive_open_split_and_cancel",
          test_file_picker_interactive_open_split_and_cancel },
        { "buffer_picker_dirty_and_unnamed", test_buffer_picker_dirty_and_unnamed },
        { "picker_rendering_and_tiny_terminals", test_picker_rendering_and_tiny_terminals },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
