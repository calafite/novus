/*
 * author: Walter Linhares
 * created: 2026-11-07
 * modified: 2026-12-28
 */
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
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

static void join_cstr(HeapBuf* out, const HeapBuf* dir, const char* rel) {
    out->len = 0;
    TEST_ASSERT(heap_buf_append(out, dir->data, dir->len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(out, "/", 1) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(out, rel, (uint64_t)strlen(rel)) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(out, "", 1) == STATUS_OK);
    out->len -= 1U;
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

static void make_subdir(Arena* scratch, const HeapBuf* parent, const char* name, HeapBuf* out) {
    join_cstr(out, parent, name);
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
    for (uint16_t c = 0; c < fx->ws.cols && len < sizeof(text); c += 1U) {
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
    HeapBuf dir = { 0 };
    HeapBuf sub = { 0 };
    HeapBuf deep = { 0 };
    HeapBuf git_dir = { 0 };
    HeapBuf cache_dir = { 0 };
    HeapBuf f_alpha = { 0 };
    HeapBuf f_beta = { 0 };
    HeapBuf f_gamma = { 0 };
    HeapBuf f_git = { 0 };
    HeapBuf f_cache = { 0 };
    HeapBuf ln_loop = { 0 };
    HeapBuf ln_sub = { 0 };
    HeapBuf ln_file = { 0 };
    HeapBuf ln_broken = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&sub);
    heap_buf_init(&deep);
    heap_buf_init(&git_dir);
    heap_buf_init(&cache_dir);
    heap_buf_init(&f_alpha);
    heap_buf_init(&f_beta);
    heap_buf_init(&f_gamma);
    heap_buf_init(&f_git);
    heap_buf_init(&f_cache);
    heap_buf_init(&ln_loop);
    heap_buf_init(&ln_sub);
    heap_buf_init(&ln_file);
    heap_buf_init(&ln_broken);

    make_temp_dir_heap(scratch, &dir);
    make_subdir(scratch, &dir, "sub", &sub);
    make_subdir(scratch, &sub, "deep", &deep);
    make_subdir(scratch, &dir, ".git", &git_dir);
    make_subdir(scratch, &dir, ".cache", &cache_dir);

    join_cstr(&f_alpha, &dir, "alpha.c");
    join_cstr(&f_beta, &sub, "beta.c");
    join_cstr(&f_gamma, &deep, "gamma.txt");
    join_cstr(&f_git, &git_dir, "HEAD");
    join_cstr(&f_cache, &cache_dir, "index");
    join_cstr(&ln_loop, &dir, "loop");
    join_cstr(&ln_sub, &dir, "link_sub");
    join_cstr(&ln_file, &dir, "link_file");
    join_cstr(&ln_broken, &dir, "broken");

    write_file_bytes((const char*)f_alpha.data, "alpha\n");
    write_file_bytes((const char*)f_beta.data, "beta\n");
    write_file_bytes((const char*)f_gamma.data, "gamma\n");
    write_file_bytes((const char*)f_git.data, "ref: refs/heads/main\n");
    write_file_bytes((const char*)f_cache.data, "cached\n");

    TEST_ASSERT(
        fs_create_symlink(
            scratch, slice_from_cstr("."), slice_from_parts(ln_loop.data, ln_loop.len)
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        fs_create_symlink(
            scratch, slice_from_cstr("sub"), slice_from_parts(ln_sub.data, ln_sub.len)
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        fs_create_symlink(
            scratch, slice_from_cstr("alpha.c"), slice_from_parts(ln_file.data, ln_file.len)
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        fs_create_symlink(
            scratch, slice_from_cstr("no_such_target"),
            slice_from_parts(ln_broken.data, ln_broken.len)
        )
        == STATUS_OK
    );

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 16, 60);
    TEST_ASSERT(
        picker_open_files(&fx.ws, fx.frame, slice_from_parts(dir.data, dir.len)) == STATUS_OK
    );
    TEST_ASSERT(fx.ws.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws.picker.kind == PICKER_FILES);
    TEST_ASSERT(picker_item_count(&fx.ws.picker) == 4U);
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "alpha.c"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "link_file"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "sub/beta.c"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "sub/deep/gamma.txt"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, ".git/HEAD"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, ".cache/index"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, "loop/alpha.c"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, "link_sub/beta.c"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, "broken"));

    const PickerItem* first = picker_item_at(&fx.ws.picker, 0U);
    TEST_ASSERT(slice_eq(picker_item_label(&fx.ws.picker, first), slice_from_cstr("alpha.c")));
    TEST_ASSERT(slice_eq(
        picker_item_path(&fx.ws.picker, first), slice_from_parts(f_alpha.data, f_alpha.len)
    ));

    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);

    TEST_ASSERT(
        picker_open_files(&fx.ws, fx.frame, slice_from_cstr("/tmp/novus-no-such-dir-9999"))
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);

    TEST_ASSERT(
        picker_open_files(&fx.ws, fx.frame, slice_from_parts(f_alpha.data, f_alpha.len))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);

    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(ln_broken.data, ln_broken.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(ln_file.data, ln_file.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(ln_sub.data, ln_sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(ln_loop.data, ln_loop.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f_cache.data, f_cache.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f_git.data, f_git.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f_gamma.data, f_gamma.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f_beta.data, f_beta.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f_alpha.data, f_alpha.len)) == STATUS_OK);
    TEST_ASSERT(
        fs_remove_dir(scratch, slice_from_parts(cache_dir.data, cache_dir.len)) == STATUS_OK
    );
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(git_dir.data, git_dir.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(deep.data, deep.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);

    heap_buf_destroy(&ln_broken);
    heap_buf_destroy(&ln_file);
    heap_buf_destroy(&ln_sub);
    heap_buf_destroy(&ln_loop);
    heap_buf_destroy(&f_cache);
    heap_buf_destroy(&f_git);
    heap_buf_destroy(&f_gamma);
    heap_buf_destroy(&f_beta);
    heap_buf_destroy(&f_alpha);
    heap_buf_destroy(&cache_dir);
    heap_buf_destroy(&git_dir);
    heap_buf_destroy(&deep);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_file_discovery_respects_gitignore(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf build_dir = { 0 };
    HeapBuf sub = { 0 };
    HeapBuf git_dir = { 0 };
    HeapBuf files[10];
    heap_buf_init(&dir);
    heap_buf_init(&build_dir);
    heap_buf_init(&sub);
    heap_buf_init(&git_dir);
    for (uint32_t i = 0; i < 10U; i += 1U) {
        heap_buf_init(&files[i]);
    }

    make_temp_dir_heap(scratch, &dir);
    make_subdir(scratch, &dir, "build", &build_dir);
    make_subdir(scratch, &dir, "sub", &sub);
    make_subdir(scratch, &dir, ".git", &git_dir);

    join_cstr(&files[0], &dir, ".gitignore");
    join_cstr(&files[1], &dir, "main.c");
    join_cstr(&files[2], &dir, "debug.log");
    join_cstr(&files[3], &dir, "keep.log");
    join_cstr(&files[4], &build_dir, "out.txt");
    join_cstr(&files[5], &sub, ".gitignore");
    join_cstr(&files[6], &sub, "app.c");
    join_cstr(&files[7], &sub, "secret.txt");
    join_cstr(&files[8], &sub, "subkeep.log");
    join_cstr(&files[9], &git_dir, "HEAD");

    write_file_bytes((const char*)files[0].data, "*.log\nbuild/\n!keep.log\n");
    write_file_bytes((const char*)files[1].data, "int main(void) { return 0; }\n");
    write_file_bytes((const char*)files[2].data, "ignored\n");
    write_file_bytes((const char*)files[3].data, "kept\n");
    write_file_bytes((const char*)files[4].data, "ignored build\n");
    write_file_bytes((const char*)files[5].data, "secret.txt\n!subkeep.log\n");
    write_file_bytes((const char*)files[6].data, "int app(void) { return 1; }\n");
    write_file_bytes((const char*)files[7].data, "secret\n");
    write_file_bytes((const char*)files[8].data, "subkept\n");
    write_file_bytes((const char*)files[9].data, "ref: refs/heads/main\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 16, 60);
    TEST_ASSERT(
        picker_open_files(&fx.ws, fx.frame, slice_from_parts(dir.data, dir.len)) == STATUS_OK
    );
    TEST_ASSERT(picker_has_label(&fx.ws.picker, ".gitignore"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "main.c"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "keep.log"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "sub/.gitignore"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "sub/app.c"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "sub/subkeep.log"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, "debug.log"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, "build/out.txt"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, "sub/secret.txt"));
    TEST_ASSERT(!picker_has_label(&fx.ws.picker, ".git/HEAD"));
    TEST_ASSERT(picker_item_count(&fx.ws.picker) == 6U);

    keys(&fx, "<Esc>");
    fx_destroy(&fx);
    for (uint32_t i = 0; i < 10U; i += 1U) {
        TEST_ASSERT(fs_unlink(scratch, slice_from_parts(files[i].data, files[i].len)) == STATUS_OK);
        heap_buf_destroy(&files[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(git_dir.data, git_dir.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(
        fs_remove_dir(scratch, slice_from_parts(build_dir.data, build_dir.len)) == STATUS_OK
    );
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&git_dir);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&build_dir);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_fuzzy_matching_and_ranking(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf sub_foo = { 0 };
    HeapBuf sub_src = { 0 };
    HeapBuf files[8];
    heap_buf_init(&dir);
    heap_buf_init(&sub_foo);
    heap_buf_init(&sub_src);
    for (uint32_t i = 0; i < 8U; i += 1U) {
        heap_buf_init(&files[i]);
    }

    make_temp_dir_heap(scratch, &dir);
    make_subdir(scratch, &dir, "foo", &sub_foo);
    make_subdir(scratch, &dir, "src", &sub_src);

    join_cstr(&files[0], &dir, "axbxc.c");
    join_cstr(&files[1], &dir, "abcdef.c");
    join_cstr(&files[2], &sub_foo, "bar_baz.c");
    join_cstr(&files[3], &sub_src, "foo.c");
    join_cstr(&files[4], &dir, "foobar.c");
    join_cstr(&files[5], &dir, "foo_bar.c");
    join_cstr(&files[6], &dir, "fooBar.c");
    join_cstr(&files[7], &dir, "Foo.c");

    for (uint32_t i = 0; i < 8U; i += 1U) {
        write_file_bytes((const char*)files[i].data, "x\n");
    }

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 16, 60);
    TEST_ASSERT(
        picker_open_files(&fx.ws, fx.frame, slice_from_parts(dir.data, dir.len)) == STATUS_OK
    );

    keys(&fx, "abc");
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "abcdef.c") == 0);
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "axbxc.c") == 1);

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    keys(&fx, "foo");
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "src/foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "foo/bar_baz.c") >= 0);
    TEST_ASSERT(
        match_rank_of(&fx.ws.picker, "src/foo.c") < match_rank_of(&fx.ws.picker, "foo/bar_baz.c")
    );
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "Foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "foobar.c") >= 0);

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    keys(&fx, "fb");
    TEST_ASSERT(
        match_rank_of(&fx.ws.picker, "foo_bar.c") < match_rank_of(&fx.ws.picker, "foobar.c")
    );
    TEST_ASSERT(
        match_rank_of(&fx.ws.picker, "fooBar.c") < match_rank_of(&fx.ws.picker, "foobar.c")
    );

    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'u');
    keys(&fx, "Foo");
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "Foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "foo.c") == -1);
    TEST_ASSERT(match_rank_of(&fx.ws.picker, "foobar.c") == -1);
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
        TEST_ASSERT(fs_unlink(scratch, slice_from_parts(files[i].data, files[i].len)) == STATUS_OK);
        heap_buf_destroy(&files[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub_src.data, sub_src.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub_foo.data, sub_foo.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&sub_src);
    heap_buf_destroy(&sub_foo);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_file_picker_interactive_open_split_and_cancel(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf sub = { 0 };
    HeapBuf f1 = { 0 };
    HeapBuf f2 = { 0 };
    HeapBuf f3 = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&sub);
    heap_buf_init(&f1);
    heap_buf_init(&f2);
    heap_buf_init(&f3);
    make_temp_dir_heap(scratch, &dir);
    make_subdir(scratch, &dir, "sub", &sub);
    join_cstr(&f1, &dir, "one.txt");
    join_cstr(&f2, &sub, "two.txt");
    join_cstr(&f3, &sub, "three.txt");
    write_file_bytes((const char*)f1.data, "first\n");
    write_file_bytes((const char*)f2.data, "second\n");
    write_file_bytes((const char*)f3.data, "third\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "orig\n", 14, 60);

    HeapBuf cmd = { 0 };
    heap_buf_init(&cmd);
    TEST_ASSERT(heap_buf_append(&cmd, ":files ", 7) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, dir.data, dir.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&cmd, "", 1) == STATUS_OK);

    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws.mode == MODE_PICKER);
    TEST_ASSERT(picker_match_count(&fx.ws.picker) == 3U);

    keys(&fx, "two<CR>");
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);
    FX_TEXT(&fx, "second\n");

    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<CR>");
    keys(&fx, "thr<C-v>");
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);
    TEST_ASSERT(ws_view_count(&fx.ws) == 2U);
    TEST_ASSERT(ws_split_node_const(&fx.ws, fx.ws.root)->kind == SPLIT_VERTICAL);
    FX_TEXT(&fx, "third\n");

    keys(&fx, (const char*)cmd.data);
    keys(&fx, "<CR>");
    keys(&fx, "one<C-s>");
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);
    TEST_ASSERT(ws_view_count(&fx.ws) == 3U);
    FX_TEXT(&fx, "first\n");

    keys(&fx, " f");
    TEST_ASSERT(fx.ws.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws.picker.kind == PICKER_FILES);
    keys(&fx, "abc<Left><BS>z<Home>q<End>");
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx.ws.picker.query.data, fx.ws.picker.query.len), slice_from_cstr("qazc")
    ));
    keys(&fx, "<Left><Del>");
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx.ws.picker.query.data, fx.ws.picker.query.len), slice_from_cstr("qaz")
    ));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'w');
    TEST_ASSERT(fx.ws.picker.query.len == 0U);
    fx_paste(&fx, "hello\nworld");
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx.ws.picker.query.data, fx.ws.picker.query.len),
        slice_from_cstr("helloworld")
    ));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);
    FX_TEXT(&fx, "first\n");

    heap_buf_destroy(&cmd);
    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f3.data, f3.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f2.data, f2.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f1.data, f1.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(sub.data, sub.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&f3);
    heap_buf_destroy(&f2);
    heap_buf_destroy(&f1);
    heap_buf_destroy(&sub);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_buffer_picker_dirty_and_unnamed(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf f1 = { 0 };
    HeapBuf f2 = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&f1);
    heap_buf_init(&f2);
    make_temp_dir_heap(scratch, &dir);
    join_cstr(&f1, &dir, "alpha.txt");
    join_cstr(&f2, &dir, "beta.txt");
    write_file_bytes((const char*)f1.data, "alpha\n");
    write_file_bytes((const char*)f2.data, "beta\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "scratch\n", 14, 70);
    keys(&fx, "i!<Esc>");

    HeapBuf e1 = { 0 };
    HeapBuf e2 = { 0 };
    heap_buf_init(&e1);
    heap_buf_init(&e2);
    TEST_ASSERT(heap_buf_append(&e1, ":e ", 3) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&e1, f1.data, f1.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&e1, "", 1) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&e2, ":e ", 3) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&e2, f2.data, f2.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&e2, "", 1) == STATUS_OK);

    keys(&fx, (const char*)e1.data);
    keys(&fx, "<CR>");
    keys(&fx, (const char*)e2.data);
    keys(&fx, "<CR>");
    keys(&fx, "i*<Esc>");

    keys(&fx, " b");
    TEST_ASSERT(fx.ws.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws.picker.kind == PICKER_BUFFERS);
    TEST_ASSERT(picker_item_count(&fx.ws.picker) == 3U);
    TEST_ASSERT(picker_has_label(&fx.ws.picker, "[No Name] [+]"));
    TEST_ASSERT(picker_has_label(&fx.ws.picker, (const char*)f1.data));

    HeapBuf dirty_f2 = { 0 };
    heap_buf_init(&dirty_f2);
    TEST_ASSERT(heap_buf_append(&dirty_f2, f2.data, f2.len) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&dirty_f2, " [+]", 5) == STATUS_OK);
    TEST_ASSERT(picker_has_label(&fx.ws.picker, (const char*)dirty_f2.data));
    heap_buf_destroy(&dirty_f2);

    keys(&fx, "<Down>");
    TEST_ASSERT(fx.ws.picker.selected == 1U);
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'n');
    TEST_ASSERT(fx.ws.picker.selected == 2U);
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'p');
    TEST_ASSERT(fx.ws.picker.selected == 1U);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws.mode == MODE_NORMAL);
    FX_TEXT(&fx, "alpha\n");

    keys(&fx, ":ls<CR>");
    TEST_ASSERT(fx.ws.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws.picker.kind == PICKER_BUFFERS);
    keys(&fx, "No Name<CR>");
    FX_TEXT(&fx, "!scratch\n");

    keys(&fx, ":buffers<CR>");
    TEST_ASSERT(fx.ws.mode == MODE_PICKER);
    keys(&fx, "beta<C-v>");
    TEST_ASSERT(ws_view_count(&fx.ws) == 2U);
    FX_TEXT(&fx, "*beta\n");

    heap_buf_destroy(&e2);
    heap_buf_destroy(&e1);
    fx_destroy(&fx);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f2.data, f2.len)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, slice_from_parts(f1.data, f1.len)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&f2);
    heap_buf_destroy(&f1);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

static void test_picker_rendering_and_tiny_terminals(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf files[12];
    heap_buf_init(&dir);
    for (uint32_t i = 0; i < 12U; i += 1U) {
        heap_buf_init(&files[i]);
    }
    make_temp_dir_heap(scratch, &dir);
    for (uint32_t i = 0; i < 12U; i += 1U) {
        char name[32];
        snprintf(name, sizeof(name), "item_%02u.txt", i);
        join_cstr(&files[i], &dir, name);
        write_file_bytes((const char*)files[i].data, "body\n");
    }

    Fx fx = { 0 };
    fx_init_sized(&fx, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\n", 15, 50);
    TEST_ASSERT(
        picker_open_files(&fx.ws, fx.frame, slice_from_parts(dir.data, dir.len)) == STATUS_OK
    );
    TEST_ASSERT(render_cursor_shape(&fx.ws) == CURSOR_BAR_STEADY);

    keys(&fx, "item");
    fx_render(&fx);
    const Theme* theme = fx.ws.theme;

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
    TEST_ASSERT(fx.ws.picker.selected == 11U);
    TEST_ASSERT(fx.ws.picker.scroll_top > 0U);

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
        ws_resize(&fx.ws, r, c);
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
        TEST_ASSERT(fs_unlink(scratch, slice_from_parts(files[i].data, files[i].len)) == STATUS_OK);
        heap_buf_destroy(&files[i]);
    }
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&dir);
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
