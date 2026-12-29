/*
 * author: Walter Linhares
 * created: 2026-11-07
 * modified: 2026-12-29
 */
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "picker.h"
#include "render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

/** write text bytes to a fixture path and fail the test on I/O errors. */
static void write_bytes(const char* path, const char* data) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    usize len = strlen(data);
    TEST_ASSERT(len == 0 || fwrite(data, 1, len, f) == len);
    TEST_ASSERT(fclose(f) == 0);
}

/** create an empty buffer owned by the test allocator. */
static ByteBuffer* make_buf(void) {
    ByteBuffer* buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &buf) == STATUS_OK);
    return buf;
}

/** expose a nul-terminated buffer as a C string. */
static const char* cstr_of(const ByteBuffer* buffer) {
    return static_cast(const char*, byte_buffer_data(buffer));
}

/** append a nul byte to a caller-owned buffer. */
static void append_nul(ByteBuffer* buffer) {
    ByteSlice nul = slice_from_parts(static_cast(const u8*, ""), 1U);
    TEST_ASSERT(byte_buffer_append(buffer, nul) == STATUS_OK);
}

/** build a nul-terminated path from a directory and relative name. */
static void join_cstr(ByteBuffer* out, const ByteBuffer* directory, const char* rel) {
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_append(out, byte_buffer_slice(directory)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(rel)) == STATUS_OK);
    append_nul(out);
    TEST_ASSERT(byte_buffer_resize(out, byte_buffer_length(out) - 1U) == STATUS_OK);
}

/** populate out with a fresh temporary directory path. */
static void make_temp_dir(Arena* scratch, ByteBuffer* out) {
    byte_buffer_clear(out);
    TEST_ASSERT(fs_temp_dir(scratch, out) == STATUS_OK);
}

/** create a temporary directory at parent/name. */
static void make_subdir(
    Arena* scratch,
    const ByteBuffer* parent,
    const char* name,
    ByteBuffer* out
) {
    join_cstr(out, parent, name);
    ByteBuffer* tmp = make_buf();
    make_temp_dir(scratch, tmp);
    TEST_ASSERT(
        fs_rename_replace(scratch, byte_buffer_slice(tmp), byte_buffer_slice(out)) == STATUS_OK
    );
    byte_buffer_destroy(tmp);
}

/** unlink and destroy every file path in fixture order. */
static void clean_files(Arena* scratch, ByteBuffer* const files[], u32 count) {
    for (u32 index = 0; index < count; index += 1U) {
        TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(files[index])) == STATUS_OK);
        byte_buffer_destroy(files[index]);
    }
}

/** remove and destroy every directory path in fixture order. */
static void clean_dirs(Arena* scratch, ByteBuffer* const dirs[], u32 count) {
    for (u32 index = 0; index < count; index += 1U) {
        TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dirs[index])) == STATUS_OK);
        byte_buffer_destroy(dirs[index]);
    }
}

/** destroy owned buffers without filesystem operations. */
static void destroy_buffers(ByteBuffer* const buffers[], u32 count) {
    for (u32 index = 0; index < count; index += 1U) {
        byte_buffer_destroy(buffers[index]);
    }
}

/** write identical fixture text to each path in order. */
static void write_files(ByteBuffer* const files[], u32 count, const char* text) {
    for (u32 index = 0; index < count; index += 1U) {
        write_bytes(cstr_of(files[index]), text);
    }
}

/** report whether picker contains the requested label. */
static bool picker_has_label(const PickerState* picker, const char* want) {
    ByteSlice target = slice_from_cstr(want);
    u32 count = picker_item_count(picker);
    for (u32 index = 0; index < count; index += 1U) {
        if (slice_eq(picker_item_label(picker, picker_item_at(picker, index)), target)) {
            return true;
        }
    }
    return false;
}

/** return the match rank for a label, or -1 when it is absent. */
static i32 match_rank_of(const PickerState* picker, const char* want) {
    ByteSlice target = slice_from_cstr(want);
    u32 count = picker_match_count(picker);
    for (u32 index = 0; index < count; index += 1U) {
        const PickerMatch* match = picker_match_at(picker, index);
        if (slice_eq(picker_item_label(picker, picker_item_at(picker, match->item_idx)), target)) {
            return i32_from_u32(index);
        }
    }
    return -1;
}

/** report whether a rendered row contains an ASCII substring. */
static bool row_contains(const Fx* fx, u16 row, const char* needle) {
    u8 text[256];
    u64 len = 0;
    for (u16 col = 0; col < fx->ws->view_dims.cols && len < sizeof(text); col += 1U) {
        ByteSlice bytes = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, col));
        if (bytes.len == 1U) {
            text[len] = bytes.ptr[0];
        } else {
            text[len] = '?';
        }
        len += 1U;
    }
    ByteSlice hay = slice_from_parts(text, len);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 index = 0; index + want.len <= hay.len; index += 1U) {
        if (slice_eq(slice_sub(hay, index, index + want.len), want)) {
            return true;
        }
    }
    return false;
}

/** check discovery contents, labels, paths, and invalid roots. */
static void check_discovery(Fx* fx, const ByteBuffer* root, const ByteBuffer* alpha) {
    TEST_ASSERT(picker_open_files(fx->ws, fx->frame, byte_buffer_slice(root)) == STATUS_OK);
    TEST_ASSERT(fx->ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx->ws->picker.kind == PICKER_FILES);
    TEST_ASSERT(picker_item_count(&fx->ws->picker) == 4U);
    TEST_ASSERT(picker_has_label(&fx->ws->picker, "alpha.c"));
    TEST_ASSERT(picker_has_label(&fx->ws->picker, "link_file"));
    TEST_ASSERT(picker_has_label(&fx->ws->picker, "sub/beta.c"));
    TEST_ASSERT(picker_has_label(&fx->ws->picker, "sub/deep/gamma.txt"));
    TEST_ASSERT(!picker_has_label(&fx->ws->picker, ".git/HEAD"));
    TEST_ASSERT(!picker_has_label(&fx->ws->picker, ".cache/index"));
    TEST_ASSERT(!picker_has_label(&fx->ws->picker, "loop/alpha.c"));
    TEST_ASSERT(!picker_has_label(&fx->ws->picker, "link_sub/beta.c"));
    TEST_ASSERT(!picker_has_label(&fx->ws->picker, "broken"));

    const PickerItem* first = picker_item_at(&fx->ws->picker, 0U);
    TEST_ASSERT(slice_eq(picker_item_label(&fx->ws->picker, first), slice_from_cstr("alpha.c")));
    TEST_ASSERT(slice_eq(picker_item_path(&fx->ws->picker, first), byte_buffer_slice(alpha)));

    keys(fx, "<Esc>");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(
        picker_open_files(fx->ws, fx->frame, slice_from_cstr("/tmp/novus-no-such-dir-9999"))
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(
        picker_open_files(fx->ws, fx->frame, byte_buffer_slice(alpha)) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
}

/** verify fuzzy-match byte positions across separators and utf-8 text. */
static void check_match_positions(void) {
    u32 positions[8] = { 0 };
    u32 count = picker_match_positions(
        slice_from_cstr("src/editor/picker.c"), slice_from_cstr("pic"), positions, 8U
    );
    TEST_ASSERT(count == 3U && positions[0] == 11U && positions[1] == 12U && positions[2] == 13U);
    count = picker_match_positions(slice_from_cstr("a_b.c"), slice_from_cstr("ab"), positions, 8U);
    TEST_ASSERT(count == 2U && positions[0] == 0U && positions[1] == 2U);
    count = picker_match_positions(
        slice_from_cstr("a/\xC3\xA9.c"), slice_from_cstr("\xC3\xA9"), positions, 8U
    );
    TEST_ASSERT(count == 1U && positions[0] == 2U);
}

/** verify discovery filters metadata directories and cyclic or broken links. */
static void test_file_discovery(void) {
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

    make_temp_dir(scratch, dir);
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

    write_bytes(cstr_of(f_alpha), "alpha\n");
    write_bytes(cstr_of(f_beta), "beta\n");
    write_bytes(cstr_of(f_gamma), "gamma\n");
    write_bytes(cstr_of(f_git), "ref: refs/heads/main\n");
    write_bytes(cstr_of(f_cache), "cached\n");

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
    check_discovery(&fx, dir, f_alpha);

    fx_destroy(&fx);
    ByteBuffer* links[] = { ln_broken, ln_file, ln_sub, ln_loop };
    ByteBuffer* files[] = { f_cache, f_git, f_gamma, f_beta, f_alpha };
    ByteBuffer* dirs[] = { cache_dir, git_dir, deep, sub, dir };
    clean_files(scratch, links, u32_from_u64(sizeof(links) / sizeof(links[0])));
    clean_files(scratch, files, u32_from_u64(sizeof(files) / sizeof(files[0])));
    clean_dirs(scratch, dirs, u32_from_u64(sizeof(dirs) / sizeof(dirs[0])));
    arena_destroy(scratch);
}

/** verify discovery applies nested gitignore rules and exceptions. */
static void test_file_gitignore(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* build_dir = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* git_dir = make_buf();
    ByteBuffer* files[10];
    for (u32 i = 0; i < 10U; i += 1U) {
        files[i] = make_buf();
    }

    make_temp_dir(scratch, dir);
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

    write_bytes(cstr_of(files[0]), "*.log\nbuild/\n!keep.log\n");
    write_bytes(cstr_of(files[1]), "int main(void) { return 0; }\n");
    write_bytes(cstr_of(files[2]), "ignored\n");
    write_bytes(cstr_of(files[3]), "kept\n");
    write_bytes(cstr_of(files[4]), "ignored build\n");
    write_bytes(cstr_of(files[5]), "secret.txt\n!subkeep.log\n");
    write_bytes(cstr_of(files[6]), "int app(void) { return 1; }\n");
    write_bytes(cstr_of(files[7]), "secret\n");
    write_bytes(cstr_of(files[8]), "subkept\n");
    write_bytes(cstr_of(files[9]), "ref: refs/heads/main\n");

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
    clean_files(scratch, files, 10U);
    ByteBuffer* dirs[] = { git_dir, sub, build_dir, dir };
    clean_dirs(scratch, dirs, u32_from_u64(sizeof(dirs) / sizeof(dirs[0])));
    arena_destroy(scratch);
}

/** check case-sensitive exact and absent picker matches. */
static void check_rank_case(Fx* fx) {
    TEST_ASSERT(match_rank_of(&fx->ws->picker, "Foo.c") >= 0);
    TEST_ASSERT(match_rank_of(&fx->ws->picker, "foo.c") == -1);
    TEST_ASSERT(match_rank_of(&fx->ws->picker, "foobar.c") == -1);
}

/** verify fuzzy matches, ranking, and byte positions. */
static void test_fuzzy_ranking(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* sub_foo = make_buf();
    ByteBuffer* sub_src = make_buf();
    ByteBuffer* files[8];
    for (u32 i = 0; i < 8U; i += 1U) {
        files[i] = make_buf();
    }

    make_temp_dir(scratch, dir);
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

    write_files(files, 8U, "x\n");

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
    check_rank_case(&fx);
    keys(&fx, "<Esc>");

    check_match_positions();

    fx_destroy(&fx);
    clean_files(scratch, files, 8U);
    ByteBuffer* dirs[] = { sub_src, sub_foo, dir };
    clean_dirs(scratch, dirs, u32_from_u64(sizeof(dirs) / sizeof(dirs[0])));
    arena_destroy(scratch);
}

/** build a nul-terminated file-picker command for the given root. */
static ByteBuffer* file_command(const ByteBuffer* root) {
    ByteBuffer* command = make_buf();
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT(":files ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(root)) == STATUS_OK);
    append_nul(command);
    return command;
}

/** query the file picker, edit its input, and cancel. */
static void check_file_query(Fx* fx) {
    keys(fx, " f");
    TEST_ASSERT(fx->ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx->ws->picker.kind == PICKER_FILES);
    keys(fx, "abc<Left><BS>z<Home>q<End>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx->ws->picker.query), slice_from_cstr("qazc")));
    keys(fx, "<Left><Del>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx->ws->picker.query), slice_from_cstr("qaz")));
    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'w');
    TEST_ASSERT(byte_buffer_length(fx->ws->picker.query) == 0U);
    fx_paste(fx, "hello\nworld");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx->ws->picker.query), slice_from_cstr("helloworld")));
    fx_key(fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    FX_TEXT(fx, "first\n");
}

/** verify file opening, splits, query editing, and cancellation. */
static void test_file_picker(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* sub = make_buf();
    ByteBuffer* f1 = make_buf();
    ByteBuffer* f2 = make_buf();
    ByteBuffer* f3 = make_buf();
    make_temp_dir(scratch, dir);
    make_subdir(scratch, dir, "sub", sub);
    join_cstr(f1, dir, "one.txt");
    join_cstr(f2, sub, "two.txt");
    join_cstr(f3, sub, "three.txt");
    write_bytes(cstr_of(f1), "first\n");
    write_bytes(cstr_of(f2), "second\n");
    write_bytes(cstr_of(f3), "third\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "orig\n", 14, 60);

    ByteBuffer* cmd = file_command(dir);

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

    check_file_query(&fx);

    byte_buffer_destroy(cmd);
    fx_destroy(&fx);
    ByteBuffer* files[] = { f3, f2, f1 };
    ByteBuffer* dirs[] = { sub, dir };
    clean_files(scratch, files, 3U);
    clean_dirs(scratch, dirs, 2U);
    arena_destroy(scratch);
}

/** open two edited files and dirty both buffers. */
static void open_dirty_pair(Fx* fx, const ByteBuffer* first, const ByteBuffer* second) {
    ByteBuffer* first_cmd = make_buf();
    ByteBuffer* second_cmd = make_buf();
    TEST_ASSERT(byte_buffer_append(first_cmd, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(first_cmd, byte_buffer_slice(first)) == STATUS_OK);
    append_nul(first_cmd);
    TEST_ASSERT(byte_buffer_append(second_cmd, SLICE_LIT(":e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(second_cmd, byte_buffer_slice(second)) == STATUS_OK);
    append_nul(second_cmd);
    keys(fx, cstr_of(first_cmd));
    keys(fx, "<CR>");
    keys(fx, cstr_of(second_cmd));
    keys(fx, "<CR>");
    keys(fx, "i*<Esc>");
    ByteBuffer* commands[] = { second_cmd, first_cmd };
    destroy_buffers(commands, 2U);
}

/** verify buffer labels, navigation, opening, and unnamed buffers. */
static void test_buffer_picker(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* f1 = make_buf();
    ByteBuffer* f2 = make_buf();
    make_temp_dir(scratch, dir);
    join_cstr(f1, dir, "alpha.txt");
    join_cstr(f2, dir, "beta.txt");
    write_bytes(cstr_of(f1), "alpha\n");
    write_bytes(cstr_of(f2), "beta\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "scratch\n", 14, 70);
    keys(&fx, "i!<Esc>");

    open_dirty_pair(&fx, f1, f2);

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

    fx_destroy(&fx);
    ByteBuffer* files[] = { f2, f1 };
    clean_files(scratch, files, 2U);
    ByteBuffer* dirs[] = { dir };
    clean_dirs(scratch, dirs, 1U);
    arena_destroy(scratch);
}

/** verify that resizing to tiny dimensions keeps the visible cursor in bounds. */
static void check_tiny_sizes(Fx* fx) {
    const u16 sizes[][2] = {
        { 4, 10 },
        { 2, 7 },
        { 1, 1 },
        { 0, 0 },
    };
    for (u32 index = 0; index < 4U; index += 1U) {
        u16 rows = sizes[index][0];
        u16 cols = sizes[index][1];
        cell_grid_destroy(fx->grid);
        ws_resize(fx->ws, rows, cols);
        TEST_ASSERT(cell_grid_create(test_allocator(), rows, cols, &fx->grid) == STATUS_OK);
        fx_render(fx);
        if (rows > 0U && cols > 0U) {
            TEST_ASSERT(fx->cursor.visible);
            TEST_ASSERT(fx->cursor.row < rows && fx->cursor.col < cols);
        }
    }
}

/** verify picker rendering, highlighting, scrolling, and tiny terminals. */
static void test_picker_render(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = make_buf();
    ByteBuffer* files[12];
    for (u32 i = 0; i < 12U; i += 1U) {
        files[i] = make_buf();
    }
    make_temp_dir(scratch, dir);
    for (u32 i = 0; i < 12U; i += 1U) {
        char name[32];
        snprintf(name, sizeof(name), "item_%02u.txt", i);
        join_cstr(files[i], dir, name);
        write_bytes(cstr_of(files[i]), "body\n");
    }

    Fx fx = { 0 };
    fx_init_sized(&fx, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\n", 15, 50);
    TEST_ASSERT(picker_open_files(fx.ws, fx.frame, byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(render_cursor_shape(fx.ws) == CURSOR_BAR_STEADY);

    keys(&fx, "item");
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;

    u16 box_w = 40U;
    u16 box_h = 12U;
    u16 box_x = 5U;
    u16 box_y = 1U;
    TEST_ASSERT(fx_cell_is(&fx, box_y, box_x, "\xE2\x94\x8C"));
    TEST_ASSERT(fx_cell_is(&fx, box_y, u16_from_u32(box_x + box_w - 1U), "\xE2\x94\x90"));
    TEST_ASSERT(fx_cell_is(&fx, u16_from_u32(box_y + 2U), box_x, "\xE2\x94\x9C"));
    TEST_ASSERT(fx_cell_is(&fx, u16_from_u32(box_y + box_h - 1U), box_x, "\xE2\x94\x94"));
    TEST_ASSERT(row_contains(&fx, box_y, "Files (12/12)"));
    TEST_ASSERT(fx_cell_is(&fx, u16_from_u32(box_y + 1U), u16_from_u32(box_x + 1U), ">"));
    TEST_ASSERT(fx.cursor.visible);
    TEST_ASSERT(fx.cursor.row == box_y + 1U);
    TEST_ASSERT(fx.cursor.col == box_x + 3U + 4U);

    u16 first_row = u16_from_u32(box_y + 3U);
    u16 second_row = u16_from_u32(box_y + 4U);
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

    check_tiny_sizes(&fx);

    keys(&fx, "<Esc>");
    fx_destroy(&fx);
    clean_files(scratch, files, 12U);
    ByteBuffer* dirs[] = { dir };
    clean_dirs(scratch, dirs, 1U);
    arena_destroy(scratch);
}

/** register and run picker behavior tests. */
int main(void) {
    static const TestCase cases[] = {
        { "file_discovery_skips_git_cache_and_symlink_cycles", test_file_discovery },
        { "file_discovery_respects_gitignore", test_file_gitignore },
        { "fuzzy_matching_and_ranking", test_fuzzy_ranking },
        { "file_picker_interactive_open_split_and_cancel", test_file_picker },
        { "buffer_picker_dirty_and_unnamed", test_buffer_picker },
        { "picker_rendering_and_tiny_terminals", test_picker_render },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
