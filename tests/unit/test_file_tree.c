/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "ui/theme.h"
#include "editor/tree.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp_test_internal.h"
#include "term/grid.h"
#include "ui/file_tree.h"
#include "ui/gitignore.h"
#include "ui/icons.h"
#include "ui/ui_options.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr uint16_t TREE_FX_ROWS = 24;
constexpr uint16_t TREE_FX_COLS = 100;
constexpr uint32_t LIST_CAP = 4096;

typedef struct {
    char dir[128];
} TmpDir;

static void tmp_make(TmpDir* t) {
    test_fmt(t->dir, sizeof(t->dir), "/tmp/novus-tree-XXXXXX");
    TEST_ASSERT(mkdtemp(t->dir) != nullptr);
}

static void tmp_remove(const TmpDir* t) {
    char cmd[300];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static void tmp_path(const TmpDir* t, const char* rel, char* out, uint64_t cap) {
    test_fmt(out, cap, "%s/%s", t->dir, rel);
}

static void tmp_write(const TmpDir* t, const char* rel, const char* text) {
    char path[400];
    tmp_path(t, rel, path, sizeof(path));
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fwrite(text, 1, strlen(text), f) == strlen(text));
    TEST_ASSERT(fclose(f) == 0);
}

static void tmp_mkdir(const TmpDir* t, const char* rel) {
    char path[400];
    tmp_path(t, rel, path, sizeof(path));
    TEST_ASSERT(mkdir(path, 0755) == 0);
}

static bool tmp_exists(const TmpDir* t, const char* rel) {
    char path[400];
    tmp_path(t, rel, path, sizeof(path));
    struct stat sb;
    return lstat(path, &sb) == 0;
}

static bool tmp_has_text(const TmpDir* t, const char* rel, const char* want) {
    char path[400];
    tmp_path(t, rel, path, sizeof(path));
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        return false;
    }
    char buf[256] = { 0 };
    size_t n = fread(buf, 1, sizeof(buf) - 1U, f);
    fclose(f);
    return n == strlen(want) && memcmp(buf, want, n) == 0;
}

static void make_project(const TmpDir* t) {
    tmp_write(t, ".gitignore", "# build output\nbuild/\n*.log\n!keep.log\n");
    tmp_write(t, ".hidden", "h\n");
    tmp_mkdir(t, ".git");
    tmp_write(t, ".git/HEAD", "ref: refs/heads/main\n");
    tmp_mkdir(t, "alpha");
    tmp_write(t, "alpha/inner.txt", "inner\n");
    tmp_mkdir(t, "alpha/deep");
    tmp_write(t, "alpha/deep/leaf.c", "int leaf;\n");
    tmp_write(t, "Beta.md", "# beta\n");
    tmp_mkdir(t, "build");
    tmp_write(t, "build/out.o", "obj\n");
    tmp_write(t, "file10.txt", "ten\n");
    tmp_write(t, "file2.txt", "two\n");
    tmp_write(t, "keep.log", "keep\n");
    tmp_write(t, "noise.log", "noise\n");
    tmp_write(t, "zeta.c", "int zeta;\n");
}

static IgnoreVerdict verdict(const char* rules, const char* path, bool is_dir) {
    IgnoreSet* set = nullptr;
    TEST_ASSERT(ignore_set_create(allocator_heap(), &set) == STATUS_OK);
    TEST_ASSERT(ignore_set_parse(set, slice_from_cstr(rules)) == STATUS_OK);
    IgnoreVerdict got = ignore_set_match(set, slice_from_cstr(path), is_dir);
    ignore_set_destroy(set);
    return got;
}

static bool excluded(const char* rules, const char* path, bool is_dir) {
    return verdict(rules, path, is_dir) == IGNORE_EXCLUDED;
}

static void test_gitignore_basics(void) {
    TEST_ASSERT(verdict("", "a", false) == IGNORE_UNSET);
    TEST_ASSERT(verdict("# comment\n\n   \n", "comment", false) == IGNORE_UNSET);
    TEST_ASSERT(excluded("foo\n", "foo", false));
    TEST_ASSERT(excluded("foo\n", "a/b/foo", false));
    TEST_ASSERT(!excluded("foo\n", "foobar", false));
    TEST_ASSERT(excluded("*.log\n", "x.log", false));
    TEST_ASSERT(excluded("*.log\n", "deep/er/x.log", false));
    TEST_ASSERT(!excluded("*.log\n", "x.logs", false));
    TEST_ASSERT(excluded("f?o\n", "fxo", false));
    TEST_ASSERT(!excluded("f?o\n", "fo", false));
    TEST_ASSERT(!excluded("f?o\n", "fxxo", false));
    TEST_ASSERT(excluded("a*b\n", "ab", false));
    TEST_ASSERT(excluded("a*b\n", "axxxb", false));
    TEST_ASSERT(excluded("*x*y*\n", "1x2y3", false));
    TEST_ASSERT(!excluded("*x*y*\n", "1y2x3", false));
    TEST_ASSERT(excluded("f\xC3\xA9?\n", "f\xC3\xA9z", false));
    TEST_ASSERT(excluded("caf?\n", "caf\xC3\xA9", false));
    TEST_ASSERT(excluded("a\r\nb\r\n", "b", false));
    TEST_ASSERT(excluded("trail   \n", "trail", false));
    TEST_ASSERT(excluded("keep\\ \n", "keep ", false));
    TEST_ASSERT(excluded("\\#hash\n", "#hash", false));
    TEST_ASSERT(excluded("\\!bang\n", "!bang", false));
    TEST_ASSERT(excluded("[ab]c\n", "bc", false));
    TEST_ASSERT(!excluded("[ab]c\n", "cc", false));
    TEST_ASSERT(excluded("[a-c]x\n", "bx", false));
    TEST_ASSERT(excluded("[!a-c]x\n", "dx", false));
    TEST_ASSERT(!excluded("[!a-c]x\n", "bx", false));
    TEST_ASSERT(excluded("[^a]x\n", "bx", false));
    TEST_ASSERT(excluded("[]]x\n", "]x", false));
    TEST_ASSERT(excluded("a[b\n", "a[b", false));
    TEST_ASSERT(excluded("\\*star\n", "*star", false));
    TEST_ASSERT(!excluded("\\*star\n", "xstar", false));
}

static void test_gitignore_anchoring_and_dir_only(void) {
    TEST_ASSERT(excluded("/top\n", "top", false));
    TEST_ASSERT(!excluded("/top\n", "sub/top", false));
    TEST_ASSERT(excluded("sub/file\n", "sub/file", false));
    TEST_ASSERT(!excluded("sub/file\n", "other/sub/file", false));
    TEST_ASSERT(!excluded("sub/file\n", "file", false));
    TEST_ASSERT(excluded("build/\n", "build", true));
    TEST_ASSERT(!excluded("build/\n", "build", false));
    TEST_ASSERT(excluded("build/\n", "x/build", true));
    TEST_ASSERT(excluded("build/\n", "build/out.o", false));
    TEST_ASSERT(excluded("/build/\n", "build", true));
    TEST_ASSERT(!excluded("/build/\n", "x/build", true));
    TEST_ASSERT(excluded("a/*.c\n", "a/x.c", false));
    TEST_ASSERT(!excluded("a/*.c\n", "a/b/x.c", false));
    TEST_ASSERT(excluded("docs/*/img/\n", "docs/en/img", true));
    TEST_ASSERT(!excluded("docs/*/img/\n", "docs/en/img", false));
}

static void test_gitignore_negation(void) {
    TEST_ASSERT(verdict("*.log\n!keep.log\n", "keep.log", false) == IGNORE_INCLUDED);
    TEST_ASSERT(excluded("*.log\n!keep.log\n", "noise.log", false));
    TEST_ASSERT(excluded("!keep.log\n*.log\n", "keep.log", false));
    TEST_ASSERT(verdict("!only\n", "only", false) == IGNORE_INCLUDED);
    TEST_ASSERT(excluded("build/\n!build/keep.txt\n", "build/keep.txt", false));
    TEST_ASSERT(verdict("*\n!src/\n!src/*.c\n", "src", true) == IGNORE_INCLUDED);
    TEST_ASSERT(verdict("*\n!src/\n!src/*.c\n", "src/a.c", false) == IGNORE_INCLUDED);
    TEST_ASSERT(excluded("*\n!src/\n!src/*.c\n", "src/a.h", false));
    TEST_ASSERT(excluded("a\n!a\na\n", "a", false));
}

static void test_gitignore_double_star(void) {
    TEST_ASSERT(excluded("**/foo\n", "foo", false));
    TEST_ASSERT(excluded("**/foo\n", "a/b/foo", false));
    TEST_ASSERT(!excluded("**/foo\n", "a/b/foobar", false));
    TEST_ASSERT(excluded("a/**\n", "a/x", false));
    TEST_ASSERT(excluded("a/**\n", "a/x/y/z", false));
    TEST_ASSERT(!excluded("a/**\n", "a", true));
    TEST_ASSERT(!excluded("a/**\n", "b/x", false));
    TEST_ASSERT(excluded("a/**/b\n", "a/b", false));
    TEST_ASSERT(excluded("a/**/b\n", "a/x/b", false));
    TEST_ASSERT(excluded("a/**/b\n", "a/x/y/b", false));
    TEST_ASSERT(!excluded("a/**/b\n", "a/x/y/c", false));
    TEST_ASSERT(!excluded("a/**/b\n", "x/a/b", false));
    TEST_ASSERT(excluded("**/a/**/b\n", "x/a/y/b", false));
    TEST_ASSERT(excluded("**\n", "anything/at/all", false));
    TEST_ASSERT(excluded("/**\n", "x", false));
    TEST_ASSERT(excluded("a**b\n", "axxb", false));
    TEST_ASSERT(excluded("**/build/\n", "p/q/build", true));
}

static void test_gitignore_ancestors_and_caps(void) {
    TEST_ASSERT(excluded("dir/\n", "dir/sub/file", false));
    TEST_ASSERT(excluded("dir/\n!dir/sub/file\n", "dir/sub/file", false));
    TEST_ASSERT(verdict("x\n", "", false) == IGNORE_UNSET);

    char long_rule[IGNORE_PATTERN_MAX + 8U];
    memset(long_rule, 'a', sizeof(long_rule));
    long_rule[sizeof(long_rule) - 2U] = '\n';
    long_rule[sizeof(long_rule) - 1U] = '\0';
    IgnoreSet* set = nullptr;
    TEST_ASSERT(ignore_set_create(allocator_heap(), &set) == STATUS_OK);
    TEST_ASSERT(ignore_set_parse(set, slice_from_cstr(long_rule)) == STATUS_OK);
    TEST_ASSERT(ignore_set_count(set) == 0);
    TEST_ASSERT(ignore_set_parse(set, slice_from_cstr("ok\n")) == STATUS_OK);
    TEST_ASSERT(ignore_set_count(set) == 1U);
    ignore_set_destroy(set);

    char deep[800];
    uint64_t at = 0;
    for (uint32_t i = 0; i < IGNORE_SEGS_MAX + 4U && at + 3U < sizeof(deep); i += 1U) {
        deep[at] = 'd';
        deep[at + 1U] = '/';
        at += 2U;
    }
    deep[at] = 'f';
    deep[at + 1U] = '\0';
    TEST_ASSERT(verdict("f\n", deep, false) == IGNORE_UNSET);
}

static void test_name_order_and_plainness(void) {
    ByteSlice a = slice_from_cstr("file2.txt");
    ByteSlice b = slice_from_cstr("file10.txt");
    TEST_ASSERT(ftree_name_compare(a, b) < 0);
    TEST_ASSERT(ftree_name_compare(b, a) > 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("apple"), slice_from_cstr("Banana")) < 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("a1"), slice_from_cstr("a01")) < 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("a01"), slice_from_cstr("a001")) < 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("A"), slice_from_cstr("a")) < 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("a"), slice_from_cstr("a")) == 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("ab"), slice_from_cstr("abc")) < 0);
    TEST_ASSERT(ftree_name_compare(slice_from_cstr("x9y"), slice_from_cstr("x10y")) < 0);

    TEST_ASSERT(ftree_name_plain(slice_from_cstr("plain name.txt")));
    TEST_ASSERT(ftree_name_plain(slice_from_cstr("caf\xC3\xA9")));
    TEST_ASSERT(!ftree_name_plain(slice_empty()));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr(".")));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr("..")));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr("a/b")));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr(
        "a\x01"
        "b"
    )));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr("a\x1b[0m")));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr("bad\xFF")));
    TEST_ASSERT(!ftree_name_plain(slice_from_cstr("c1\xC2\x85")));
}

static void test_fs_wrappers(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    char dir[400];
    char file[400];
    char moved[400];
    tmp_path(&t, "d", dir, sizeof(dir));
    tmp_path(&t, "d/f", file, sizeof(file));
    tmp_path(&t, "d/g", moved, sizeof(moved));
    ByteSlice dir_s = slice_from_cstr(dir);
    ByteSlice file_s = slice_from_cstr(file);
    ByteSlice moved_s = slice_from_cstr(moved);
    FsKind kind = FS_KIND_FILE;

    TEST_ASSERT(fs_path_kind(scratch, dir_s, &kind) == STATUS_OK && kind == FS_KIND_NONE);
    TEST_ASSERT(fs_mkdir(scratch, dir_s, 0755) == STATUS_OK);
    TEST_ASSERT(fs_mkdir(scratch, dir_s, 0755) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(fs_path_kind(scratch, dir_s, &kind) == STATUS_OK && kind == FS_KIND_DIR);
    char orphan[400];
    tmp_path(&t, "nope/child", orphan, sizeof(orphan));
    TEST_ASSERT(fs_mkdir(scratch, slice_from_cstr(orphan), 0755) == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(fs_create_file(scratch, file_s, 0644) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, file_s, 0644) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(fs_path_kind(scratch, file_s, &kind) == STATUS_OK && kind == FS_KIND_FILE);

    TEST_ASSERT(fs_create_symlink(scratch, slice_from_cstr("f"), moved_s) == STATUS_OK);
    TEST_ASSERT(fs_path_kind(scratch, moved_s, &kind) == STATUS_OK && kind == FS_KIND_SYMLINK);
    TEST_ASSERT(fs_rename(scratch, file_s, moved_s) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(fs_unlink(scratch, moved_s) == STATUS_OK);
    TEST_ASSERT(fs_rename(scratch, file_s, moved_s) == STATUS_OK);
    TEST_ASSERT(fs_path_kind(scratch, file_s, &kind) == STATUS_OK && kind == FS_KIND_NONE);
    TEST_ASSERT(fs_rename(scratch, file_s, slice_from_cstr(orphan)) == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(fs_rmdir(scratch, dir_s) != STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, moved_s) == STATUS_OK);
    TEST_ASSERT(fs_rmdir(scratch, dir_s) == STATUS_OK);

    ByteBuffer* cwd = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &cwd) == STATUS_OK);
    TEST_ASSERT(fs_getcwd(cwd) == STATUS_OK);
    ByteSlice cwd_sl = byte_buffer_slice(cwd);
    TEST_ASSERT(cwd_sl.len > 0 && cwd_sl.ptr[0] == '/');
    byte_buffer_destroy(cwd);
    tmp_remove(&t);
    arena_destroy(scratch);
}

static void list_all(const FileTree* tree, Arena* scratch, char* out, uint64_t cap) {
    uint64_t at = 0;
    uint32_t count = ftree_count(tree);
    for (uint32_t i = 0; i < count; i += 1U) {
        ByteSlice rel = slice_empty();
        TEST_ASSERT(ftree_rel_path(tree, i, scratch, &rel) == STATUS_OK);
        TEST_ASSERT(at + rel.len + 2U < cap);
        memcpy(out + at, rel.ptr, rel.len);
        at += rel.len;
        out[at] = '\n';
        at += 1U;
    }
    out[at] = '\0';
}

static uint32_t index_of(const FileTree* tree, Arena* scratch, const char* rel_path) {
    uint32_t count = ftree_count(tree);
    for (uint32_t i = 0; i < count; i += 1U) {
        ByteSlice rel = slice_empty();
        TEST_ASSERT(ftree_rel_path(tree, i, scratch, &rel) == STATUS_OK);
        if (slice_eq(rel, slice_from_cstr(rel_path))) {
            return i;
        }
    }
    return FTREE_NONE;
}

static void test_listing_order_hidden_and_ignore(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    make_project(&t);
    FileTree* tree = nullptr;
    TEST_ASSERT(ftree_create(allocator_heap(), &tree) == STATUS_OK);
    char text[LIST_CAP];

    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    list_all(tree, scratch, text, sizeof(text));
    TEST_ASSERT(strcmp(text, "alpha\nBeta.md\nfile2.txt\nfile10.txt\nkeep.log\nzeta.c\n") == 0);
    TEST_ASSERT(ftree_entry(tree, 0)->is_dir && !ftree_entry(tree, 0)->expanded);
    TEST_ASSERT(ftree_entry(tree, 5)->is_last && !ftree_entry(tree, 4)->is_last);

    TEST_ASSERT(ftree_expand(tree, scratch, 0, false) == STATUS_OK);
    list_all(tree, scratch, text, sizeof(text));
    TEST_ASSERT(strstr(text, "alpha\nalpha/deep\nalpha/inner.txt\nBeta.md\n") == text);
    TEST_ASSERT(strstr(text, "leaf.c") == nullptr);
    TEST_ASSERT(ftree_entry(tree, 1)->depth == 1U && ftree_parent(tree, 1) == 0U);
    TEST_ASSERT(ftree_subtree_end(tree, 0) == 3U);

    TEST_ASSERT(ftree_expand(tree, scratch, 1, false) == STATUS_OK);
    TEST_ASSERT(index_of(tree, scratch, "alpha/deep/leaf.c") == 2U);
    ftree_set_selected(tree, 2U);
    ftree_collapse(tree, 0);
    TEST_ASSERT(ftree_count(tree) == 6U);
    TEST_ASSERT(ftree_selected(tree) == 0U);
    TEST_ASSERT(ftree_expand(tree, scratch, 0, false) == STATUS_OK);
    TEST_ASSERT(index_of(tree, scratch, "alpha/deep/leaf.c") == FTREE_NONE);

    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), true) == STATUS_OK);
    list_all(tree, scratch, text, sizeof(text));
    TEST_ASSERT(
        strcmp(
            text, "alpha\nbuild\n.gitignore\n.hidden\nBeta.md\nfile2.txt\nfile10.txt\nkeep.log\n"
                  "noise.log\nzeta.c\n"
        )
        == 0
    );

    tmp_write(&t, "alpha/.gitignore", "inner.txt\n/deep/leaf.c\n");
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    TEST_ASSERT(ftree_expand(tree, scratch, 0, false) == STATUS_OK);
    list_all(tree, scratch, text, sizeof(text));
    TEST_ASSERT(strstr(text, "alpha\nalpha/deep\nBeta.md\n") == text);
    TEST_ASSERT(ftree_expand(tree, scratch, 1, false) == STATUS_OK);
    TEST_ASSERT(index_of(tree, scratch, "alpha/deep/leaf.c") == FTREE_NONE);

    tmp_write(&t, "alpha/.gitignore", "!*.txt\n");
    tmp_write(&t, ".gitignore", "*.txt\n*.log\n");
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    TEST_ASSERT(index_of(tree, scratch, "file2.txt") == FTREE_NONE);
    TEST_ASSERT(ftree_expand(tree, scratch, 0, false) == STATUS_OK);
    TEST_ASSERT(index_of(tree, scratch, "alpha/inner.txt") != FTREE_NONE);

    ftree_destroy(tree);
    tmp_remove(&t);
    arena_destroy(scratch);
}

static void test_refresh_and_reveal(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    make_project(&t);
    FileTree* tree = nullptr;
    TEST_ASSERT(ftree_create(allocator_heap(), &tree) == STATUS_OK);
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    char abs[400];
    tmp_path(&t, "alpha/deep/leaf.c", abs, sizeof(abs));
    uint32_t idx = FTREE_NONE;
    TEST_ASSERT(ftree_reveal(tree, scratch, slice_from_cstr(abs), false, &idx) == STATUS_OK);
    ByteSlice rel = slice_empty();
    TEST_ASSERT(ftree_rel_path(tree, idx, scratch, &rel) == STATUS_OK);
    TEST_ASSERT(slice_eq(rel, slice_from_cstr("alpha/deep/leaf.c")));
    TEST_ASSERT(ftree_entry(tree, 0)->expanded && ftree_entry(tree, 1)->expanded);

    ftree_set_selected(tree, idx);
    tmp_write(&t, "alpha/deep/aaa.c", "x\n");
    tmp_write(&t, "newtop.txt", "x\n");
    TEST_ASSERT(ftree_refresh(tree, scratch, false) == STATUS_OK);
    char text[LIST_CAP];
    list_all(tree, scratch, text, sizeof(text));
    TEST_ASSERT(strstr(text, "alpha/deep/aaa.c\nalpha/deep/leaf.c\n") != nullptr);
    TEST_ASSERT(strstr(text, "newtop.txt") != nullptr);
    TEST_ASSERT(ftree_entry(tree, 0)->expanded && ftree_entry(tree, 1)->expanded);
    ByteSlice sel = slice_empty();
    TEST_ASSERT(ftree_rel_path(tree, ftree_selected(tree), scratch, &sel) == STATUS_OK);
    TEST_ASSERT(slice_eq(sel, slice_from_cstr("alpha/deep/leaf.c")));

    char gone[400];
    tmp_path(&t, "alpha/deep", gone, sizeof(gone));
    TEST_ASSERT(unlink(gone) != 0);
    char f1[400];
    char f2[400];
    tmp_path(&t, "alpha/deep/aaa.c", f1, sizeof(f1));
    tmp_path(&t, "alpha/deep/leaf.c", f2, sizeof(f2));
    TEST_ASSERT(unlink(f1) == 0 && unlink(f2) == 0 && rmdir(gone) == 0);
    TEST_ASSERT(ftree_refresh(tree, scratch, false) == STATUS_OK);
    TEST_ASSERT(index_of(tree, scratch, "alpha/deep") == FTREE_NONE);
    TEST_ASSERT(ftree_selected(tree) < ftree_count(tree));

    char ignored[400];
    tmp_path(&t, "build/out.o", ignored, sizeof(ignored));
    TEST_ASSERT(
        ftree_reveal(tree, scratch, slice_from_cstr(ignored), false, &idx) == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(ftree_refresh(tree, scratch, true) == STATUS_OK);
    TEST_ASSERT(ftree_reveal(tree, scratch, slice_from_cstr(ignored), true, &idx) == STATUS_OK);
    TEST_ASSERT(
        ftree_reveal(tree, scratch, slice_from_cstr("/etc/passwd"), true, &idx)
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        ftree_reveal(tree, scratch, slice_from_cstr(t.dir), true, &idx) == STATUS_ERR_NOT_FOUND
    );
    ftree_destroy(tree);
    tmp_remove(&t);
    arena_destroy(scratch);
}

static void test_odd_names_and_depth_cap(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    tmp_write(&t, "ctl\x01name", "x");
    tmp_write(&t, "bad\xFF\xFEname", "x");
    tmp_write(&t, "esc\x1b[31mred", "x");
    FileTree* tree = nullptr;
    TEST_ASSERT(ftree_create(allocator_heap(), &tree) == STATUS_OK);
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    TEST_ASSERT(ftree_count(tree) == 3U);
    for (uint32_t i = 0; i < 3U; i += 1U) {
        TEST_ASSERT(!ftree_name_plain(ftree_name(tree, ftree_entry(tree, i))));
    }
    ftree_destroy(tree);
    tmp_remove(&t);

    tmp_make(&t);
    char path[2048];
    uint64_t at = (uint64_t)snprintf(path, sizeof(path), "%s", t.dir);
    for (uint32_t i = 0; i < FTREE_MAX_DEPTH + 6U; i += 1U) {
        at += (uint64_t)snprintf(path + at, sizeof(path) - at, "/d");
        TEST_ASSERT(mkdir(path, 0755) == 0);
    }
    TEST_ASSERT(ftree_create(allocator_heap(), &tree) == STATUS_OK);
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    uint32_t levels = 1;
    ExecStatus st = STATUS_OK;
    while (levels < FTREE_MAX_DEPTH + 6U) {
        st = ftree_expand(tree, scratch, ftree_count(tree) - 1U, false);
        if (st != STATUS_OK) {
            break;
        }
        levels += 1U;
    }
    TEST_ASSERT(st == STATUS_ERR_OVERFLOW);
    TEST_ASSERT(levels <= FTREE_MAX_DEPTH);
    ByteSlice deepest = slice_empty();
    TEST_ASSERT(ftree_path(tree, ftree_count(tree) - 1U, scratch, &deepest) == STATUS_OK);
    ftree_destroy(tree);
    tmp_remove(&t);
    arena_destroy(scratch);
}

typedef struct {
    Fx fx;
    TmpDir tmp;
} TreeFx;

static void ex(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
}

static ExecStatus ex_status(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    return ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line));
}

static void cmdline(Fx* fx, const char* line) {
    keys(fx, ":");
    keys(fx, line);
    keys(fx, "<CR>");
}

static bool message_has(const Fx* fx, const char* needle) {
    ByteSlice hay = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static void tree_fx_init_sized(TreeFx* tf, uint16_t rows, uint16_t cols) {
    *tf = (TreeFx){ 0 };
    tmp_make(&tf->tmp);
    make_project(&tf->tmp);
    fx_init_sized(&tf->fx, "", rows, cols);
    char line[200];
    test_fmt(line, sizeof(line), "tree %s", tf->tmp.dir);
    ex(&tf->fx, line);
    TEST_ASSERT(tf->fx.ws->tree.visible && tf->fx.ws->tree.focused);
}

static void tree_fx_init(TreeFx* tf) {
    tree_fx_init_sized(tf, TREE_FX_ROWS, TREE_FX_COLS);
}

static void tree_fx_destroy(TreeFx* tf) {
    fx_destroy(&tf->fx);
    tmp_remove(&tf->tmp);
}

static const FileTree* model(const TreeFx* tf) {
    return tf->fx.ws->tree.model;
}

static uint32_t selected(const TreeFx* tf) {
    return ftree_selected(model(tf));
}

static bool selected_is(TreeFx* tf, const char* rel) {
    ByteSlice got = slice_empty();
    arena_reset(tf->fx.frame);
    TEST_ASSERT(ftree_rel_path(model(tf), selected(tf), tf->fx.frame, &got) == STATUS_OK);
    return slice_eq(got, slice_from_cstr(rel));
}

static void select_rel(TreeFx* tf, const char* rel) {
    arena_reset(tf->fx.frame);
    uint32_t idx = index_of(model(tf), tf->fx.frame, rel);
    TEST_ASSERT(idx != FTREE_NONE);
    ftree_set_selected(tf->fx.ws->tree.model, idx);
}

static bool focused_path_is(const TreeFx* tf, const char* rel) {
    const BufferSlot* slot = ws_focused_buffer_const(tf->fx.ws);
    char want[400];
    test_fmt(want, sizeof(want), "%s/%s", tf->tmp.dir, rel);
    return slice_eq(byte_buffer_slice(slot->real_path), slice_from_cstr(want));
}

static void test_navigation_keys(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 30U);
    TEST_ASSERT(selected(&tf) == 0U && selected_is(&tf, "alpha"));
    keys(fx, "j");
    TEST_ASSERT(selected_is(&tf, "Beta.md"));
    keys(fx, "2j");
    TEST_ASSERT(selected_is(&tf, "file10.txt"));
    keys(fx, "k");
    TEST_ASSERT(selected_is(&tf, "file2.txt"));
    keys(fx, "99k");
    TEST_ASSERT(selected(&tf) == 0U);
    keys(fx, "G");
    TEST_ASSERT(selected_is(&tf, "zeta.c"));
    keys(fx, "99j");
    TEST_ASSERT(selected_is(&tf, "zeta.c"));
    keys(fx, "gg");
    TEST_ASSERT(selected(&tf) == 0U);
    keys(fx, "G");
    keys(fx, "<Home>");
    TEST_ASSERT(selected(&tf) == 0U);
    keys(fx, "<End>");
    TEST_ASSERT(selected_is(&tf, "zeta.c"));
    keys(fx, "<Up><Up>");
    TEST_ASSERT(selected_is(&tf, "file10.txt"));
    keys(fx, "<Down>");
    TEST_ASSERT(selected_is(&tf, "keep.log"));
    keys(fx, "gx");
    TEST_ASSERT(selected_is(&tf, "keep.log"));

    keys(fx, "gg");
    keys(fx, "l");
    TEST_ASSERT(ftree_entry(model(&tf), 0)->expanded);
    TEST_ASSERT(selected(&tf) == 0U);
    keys(fx, "l");
    TEST_ASSERT(selected_is(&tf, "alpha/deep"));
    keys(fx, "<Right>");
    TEST_ASSERT(ftree_entry(model(&tf), 1)->expanded && selected_is(&tf, "alpha/deep"));
    keys(fx, "<Right>");
    TEST_ASSERT(selected_is(&tf, "alpha/deep/leaf.c"));
    keys(fx, "h");
    TEST_ASSERT(selected_is(&tf, "alpha/deep"));
    keys(fx, "h");
    TEST_ASSERT(!ftree_entry(model(&tf), 1)->expanded);
    keys(fx, "h");
    TEST_ASSERT(selected_is(&tf, "alpha"));
    keys(fx, "h");
    TEST_ASSERT(!ftree_entry(model(&tf), 0)->expanded);
    keys(fx, "h");
    TEST_ASSERT(selected_is(&tf, "alpha"));
    keys(fx, "<CR>");
    TEST_ASSERT(ftree_entry(model(&tf), 0)->expanded);
    keys(fx, "<CR>");
    TEST_ASSERT(!ftree_entry(model(&tf), 0)->expanded);
    keys(fx, "<Right><Left>");
    TEST_ASSERT(!ftree_entry(model(&tf), 0)->expanded);

    keys(fx, "<Esc>");
    TEST_ASSERT(!fx->ws->tree.focused && fx->ws->tree.visible);
    keys(fx, "j");
    TEST_ASSERT(selected(&tf) == 0U);
    keys(fx, " e");
    TEST_ASSERT(fx->ws->tree.focused);
    keys(fx, " e");
    TEST_ASSERT(!fx->ws->tree.focused && fx->ws->tree.visible);
    keys(fx, " e");
    TEST_ASSERT(fx->ws->tree.focused);
    keys(fx, " x");
    TEST_ASSERT(fx->ws->tree.focused && fx->ws->modal.mode == MODE_NORMAL);
    keys(fx, "<Esc>");
    TEST_ASSERT(!fx->ws->tree.focused);
    tree_fx_destroy(&tf);
}

static void test_scroll_keeps_selection_visible(void) {
    TreeFx tf;
    tree_fx_init_sized(&tf, 12, TREE_FX_COLS);
    Fx* fx = &tf.fx;
    for (uint32_t i = 0; i < 30U; i += 1U) {
        char name[32];
        test_fmt(name, sizeof(name), "many%02u.txt", i);
        tmp_write(&tf.tmp, name, "x");
    }
    keys(fx, "R");
    uint32_t rows = tree_list_rows(fx->ws);
    TEST_ASSERT(rows + 2U + fx->ws->view_dims.reserved_rows + fx->ws->view_dims.top_rows == 12U);
    keys(fx, "G");
    TEST_ASSERT(selected(&tf) + 1U == ftree_count(model(&tf)));
    TEST_ASSERT(ftree_scroll(model(&tf)) + rows == ftree_count(model(&tf)));
    keys(fx, "gg");
    TEST_ASSERT(ftree_scroll(model(&tf)) == 0U);
    keys(fx, "<PgDn>");
    TEST_ASSERT(selected(&tf) == rows / 2U);
    keys(fx, "<PgUp>");
    TEST_ASSERT(selected(&tf) == 0U);
    for (uint32_t i = 0; i < rows + 3U; i += 1U) {
        keys(fx, "j");
    }
    TEST_ASSERT(selected(&tf) >= ftree_scroll(model(&tf)));
    TEST_ASSERT(selected(&tf) < ftree_scroll(model(&tf)) + rows);
    fx_render(fx);
    tree_fx_destroy(&tf);
}

static void test_open_file_into_last_view(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    TEST_ASSERT(ws_buffer_count(fx->ws) == 1U);
    select_rel(&tf, "zeta.c");
    keys(fx, "l");
    TEST_ASSERT(!fx->ws->tree.focused);
    TEST_ASSERT(focused_path_is(&tf, "zeta.c"));
    TEST_ASSERT(ws_buffer_count(fx->ws) == 1U);
    TEST_ASSERT(message_has(fx, "zeta.c"));
    FX_TEXT(fx, "int zeta;\n");

    ex(fx, "vsplit");
    ViewId left = session_focus(fx->ws->session);
    keys(fx, " e");
    select_rel(&tf, "Beta.md");
    keys(fx, "<CR>");
    TEST_ASSERT(view_id_eq(session_focus(fx->ws->session), left));
    TEST_ASSERT(focused_path_is(&tf, "Beta.md"));
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    ViewId other = ws_view_cycle(fx->ws, left, true);
    TEST_ASSERT(!view_id_eq(other, left));
    const View* lv = ws_view_const(fx->ws, left);
    const View* ov = ws_view_const(fx->ws, other);
    TEST_ASSERT(!buffer_id_eq(ov->buffer, lv->buffer));

    keys(fx, " e");
    select_rel(&tf, "Beta.md");
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "Beta.md") && ws_buffer_count(fx->ws) == 2U);

    char missing[400];
    test_fmt(missing, sizeof(missing), "%s/file2.txt", tf.tmp.dir);
    keys(fx, " e");
    select_rel(&tf, "file2.txt");
    TEST_ASSERT(unlink(missing) == 0);
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "file2.txt"));
    keys(fx, " e");
    keys(fx, "R");
    TEST_ASSERT(index_of(model(&tf), fx->frame, "file2.txt") == FTREE_NONE);
    tree_fx_destroy(&tf);
}

static void test_scratch_replacement(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "e %s/zeta.c", tf.tmp.dir);
    ex(fx, cmd);
    TEST_ASSERT(ws_buffer_count(fx->ws) == 1U);
    TEST_ASSERT(focused_path_is(&tf, "zeta.c"));
    test_fmt(cmd, sizeof(cmd), "e %s/Beta.md", tf.tmp.dir);
    ex(fx, cmd);
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    tree_fx_destroy(&tf);

    tree_fx_init(&tf);
    fx = &tf.fx;
    keys(fx, "<Esc>");
    keys(fx, "ihello<Esc>");
    TEST_ASSERT(ws_focused_dirty(fx->ws));
    test_fmt(cmd, sizeof(cmd), "e %s/zeta.c", tf.tmp.dir);
    ex(fx, cmd);
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    tree_fx_destroy(&tf);

    tree_fx_init(&tf);
    fx = &tf.fx;
    keys(fx, "<Esc>");
    ex(fx, "vsplit");
    test_fmt(cmd, sizeof(cmd), "e %s/zeta.c", tf.tmp.dir);
    ex(fx, cmd);
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    tree_fx_destroy(&tf);

    tree_fx_init(&tf);
    fx = &tf.fx;
    keys(fx, "<Esc>");
    ex(fx, "enew");
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    test_fmt(cmd, sizeof(cmd), "e %s/zeta.c", tf.tmp.dir);
    ex(fx, cmd);
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    TEST_ASSERT(focused_path_is(&tf, "zeta.c"));
    ex(fx, "bnext");
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    tree_fx_destroy(&tf);

    Fx plain;
    fx_init(&plain, "");
    TmpDir tmp;
    tmp_make(&tmp);
    tmp_write(&tmp, "one.txt", "one\n");
    test_fmt(cmd, sizeof(cmd), "e %s/one.txt", tmp.dir);
    ex(&plain, cmd);
    TEST_ASSERT(ws_buffer_count(plain.ws) == 1U);
    ex(&plain, "enew");
    ex(&plain, "b 1");
    TEST_ASSERT(ws_buffer_count(plain.ws) == 2U);
    fx_destroy(&plain);
    tmp_remove(&tmp);
}

static void clear_prompt(Fx* fx) {
    while (byte_buffer_length(fx->ws->prompt.text) > 0) {
        keys(fx, "<BS>");
    }
}

static void test_add_file_and_directory(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "alpha");
    keys(fx, "a");
    TEST_ASSERT(fx->ws->modal.mode == MODE_COMMAND && fx->ws->prompt.kind == PROMPT_TREE_ADD);
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx->ws->prompt.text), slice_from_cstr("alpha/")));
    keys(fx, "new.txt<CR>");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && fx->ws->tree.focused);
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/new.txt"));
    TEST_ASSERT(tmp_has_text(&tf.tmp, "alpha/new.txt", ""));
    TEST_ASSERT(selected_is(&tf, "alpha/new.txt"));
    TEST_ASSERT(message_has(fx, "created") && !fx->ws->msg_log->message_is_error);

    select_rel(&tf, "Beta.md");
    keys(fx, "a");
    TEST_ASSERT(byte_buffer_length(fx->ws->prompt.text) == 0);
    keys(fx, "x/y/z/<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "x/y/z"));
    TEST_ASSERT(selected_is(&tf, "x/y/z"));
    TEST_ASSERT(message_has(fx, "created directory"));

    keys(fx, "a");
    keys(fx, "x/y/deep/file.rs<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "x/y/z/x/y/deep/file.rs"));

    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, "Beta.md<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "already exists"));
    TEST_ASSERT(fx->ws->tree.focused && fx->ws->modal.mode == MODE_NORMAL);

    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, "../evil<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "invalid name"));
    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, "/abs<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "relative"));
    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, "<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "empty"));
    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, "Beta.md/inside<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "not a directory"));
    TEST_ASSERT(!tmp_exists(&tf.tmp, "Beta.md/inside"));

    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, "cancelled.txt<Esc>");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "cancelled.txt"));
    TEST_ASSERT(fx->ws->tree.focused && fx->ws->modal.mode == MODE_NORMAL);

    keys(fx, "a");
    clear_prompt(fx);
    keys(fx, ".dotfile<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, ".dotfile"));
    tree_fx_destroy(&tf);
}

static void test_rename(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "file2.txt");
    keys(fx, "r");
    TEST_ASSERT(fx->ws->prompt.kind == PROMPT_TREE_RENAME);
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx->ws->prompt.text), slice_from_cstr("file2.txt")));
    clear_prompt(fx);
    keys(fx, "renamed.txt<CR>");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "file2.txt"));
    TEST_ASSERT(tmp_has_text(&tf.tmp, "renamed.txt", "two\n"));
    TEST_ASSERT(selected_is(&tf, "renamed.txt"));
    TEST_ASSERT(message_has(fx, "renamed") && !fx->ws->msg_log->message_is_error);

    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "Beta.md<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "already exists"));
    TEST_ASSERT(tmp_has_text(&tf.tmp, "renamed.txt", "two\n"));

    keys(fx, "r<CR>");
    TEST_ASSERT(message_has(fx, "unchanged"));

    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "moved/sub/again.txt<CR>");
    TEST_ASSERT(tmp_has_text(&tf.tmp, "moved/sub/again.txt", "two\n"));
    TEST_ASSERT(selected_is(&tf, "moved/sub/again.txt"));

    select_rel(&tf, "alpha");
    keys(fx, "r");
    keys(fx, "/inside<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error);
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "alpha/deep/alpha<CR>");
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "into itself"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/deep/leaf.c"));
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "omega<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "omega/deep/leaf.c") && !tmp_exists(&tf.tmp, "alpha"));
    tree_fx_destroy(&tf);
}

static void test_rename_updates_open_buffers(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "zeta.c");
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "zeta.c"));
    BufferId id = ws_focused_view_const(fx->ws)->buffer;
    keys(fx, " e");
    select_rel(&tf, "zeta.c");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "zed.c<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "zed.c") && !tmp_exists(&tf.tmp, "zeta.c"));
    TEST_ASSERT(focused_path_is(&tf, "zed.c"));
    const BufferSlot* slot = ws_buffer_const(fx->ws, id);
    TEST_ASSERT(slice_ends_with(buffer_file_path(slot->buf), slice_from_cstr("/zed.c")));
    TEST_ASSERT(!ws_buffer_dirty(fx->ws, id));
    FX_TEXT(fx, "int zeta;\n");

    keys(fx, "<Esc>");
    keys(fx, "Ax<Esc>");
    TEST_ASSERT(ws_buffer_dirty(fx->ws, id));
    cmdline(fx, "w");
    TEST_ASSERT(!fx->ws->msg_log->message_is_error);
    TEST_ASSERT(tmp_has_text(&tf.tmp, "zed.c", "int zeta;x\n"));
    TEST_ASSERT(!tmp_exists(&tf.tmp, "zeta.c"));

    keys(fx, " e");
    select_rel(&tf, "zed.c");
    keys(fx, "d");
    TEST_ASSERT(fx->ws->modal.mode == MODE_COMMAND);
    keys(fx, "n");
    select_rel(&tf, "alpha");
    keys(fx, "l");
    select_rel(&tf, "alpha/inner.txt");
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "alpha/inner.txt"));
    BufferId inner = ws_focused_view_const(fx->ws)->buffer;
    keys(fx, " e");
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "gamma/inner.txt"));
    TEST_ASSERT(focused_path_is(&tf, "gamma/inner.txt"));
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(fx->ws)->buffer, inner));
    tree_fx_destroy(&tf);
}

static void test_dirty_buffers_block_operations(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "alpha");
    keys(fx, "l");
    select_rel(&tf, "alpha/inner.txt");
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "alpha/inner.txt"));
    keys(fx, "ix<Esc>");
    TEST_ASSERT(ws_focused_dirty(fx->ws));
    keys(fx, " e");
    select_rel(&tf, "alpha/inner.txt");

    keys(fx, "r");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "unsaved changes"));
    keys(fx, "d");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "unsaved changes"));

    select_rel(&tf, "alpha");
    keys(fx, "d");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && message_has(fx, "unsaved changes"));
    keys(fx, "r");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && message_has(fx, "unsaved changes"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/inner.txt"));

    keys(fx, "<Esc>");
    cmdline(fx, "w");
    keys(fx, " e");
    select_rel(&tf, "alpha");
    keys(fx, "r");
    TEST_ASSERT(fx->ws->modal.mode == MODE_COMMAND);
    keys(fx, "<Esc>");

    keys(fx, "<Esc>");
    keys(fx, "ix<Esc>");
    keys(fx, " e");
    select_rel(&tf, "alpha");
    keys(fx, "d");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
    tree_fx_destroy(&tf);
}

static void test_delete(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "file10.txt");
    keys(fx, "d");
    TEST_ASSERT(fx->ws->modal.mode == MODE_COMMAND && fx->ws->prompt.kind == PROMPT_TREE_DELETE);
    keys(fx, "n");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && fx->ws->tree.focused);
    TEST_ASSERT(tmp_exists(&tf.tmp, "file10.txt") && message_has(fx, "cancelled"));
    keys(fx, "d<Esc>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "file10.txt") && fx->ws->modal.mode == MODE_NORMAL);
    keys(fx, "d<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "file10.txt"));
    keys(fx, "dx");
    TEST_ASSERT(tmp_exists(&tf.tmp, "file10.txt"));
    keys(fx, "dy");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "file10.txt"));
    TEST_ASSERT(message_has(fx, "deleted file10.txt") && !fx->ws->msg_log->message_is_error);
    TEST_ASSERT(index_of(model(&tf), fx->frame, "file10.txt") == FTREE_NONE);

    char outside[400];
    char link[400];
    test_fmt(outside, sizeof(outside), "%s/outside.txt", tf.tmp.dir);
    tmp_write(&tf.tmp, "outside.txt", "keep me\n");
    tmp_mkdir(&tf.tmp, "victim");
    tmp_mkdir(&tf.tmp, "victim/a");
    tmp_mkdir(&tf.tmp, "victim/a/b");
    tmp_write(&tf.tmp, "victim/a/b/f1", "1");
    tmp_write(&tf.tmp, "victim/a/f2", "2");
    tmp_write(&tf.tmp, "victim/f3", "3");
    tmp_write(&tf.tmp, "victim/.hidden", "4");
    tmp_mkdir(&tf.tmp, "victim/empty");
    test_fmt(link, sizeof(link), "%s/victim/a/link", tf.tmp.dir);
    TEST_ASSERT(symlink(outside, link) == 0);
    char dirlink[400];
    test_fmt(dirlink, sizeof(dirlink), "%s/victim/dirlink", tf.tmp.dir);
    TEST_ASSERT(symlink(tf.tmp.dir, dirlink) == 0);
    keys(fx, "R");
    select_rel(&tf, "victim");
    keys(fx, "d");
    TEST_ASSERT(fx->ws->modal.mode == MODE_COMMAND);
    keys(fx, "y");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "victim"));
    TEST_ASSERT(tmp_has_text(&tf.tmp, "outside.txt", "keep me\n"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/deep/leaf.c"));
    TEST_ASSERT(message_has(fx, "deleted victim/") && message_has(fx, "items"));

    select_rel(&tf, "zeta.c");
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "zeta.c"));
    TEST_ASSERT(ws_buffer_count(fx->ws) == 1U);
    keys(fx, " e");
    select_rel(&tf, "zeta.c");
    keys(fx, "dy");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "zeta.c"));
    TEST_ASSERT(ws_buffer_count(fx->ws) == 1U);
    TEST_ASSERT(buffer_file_path(ws_focused_buffer_const(fx->ws)->buf).len == 0);

    select_rel(&tf, "Beta.md");
    keys(fx, "l");
    keys(fx, " e");
    select_rel(&tf, "alpha");
    keys(fx, "l");
    select_rel(&tf, "alpha/inner.txt");
    keys(fx, "l");
    keys(fx, " e");
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    select_rel(&tf, "alpha");
    keys(fx, "dy");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "alpha"));
    TEST_ASSERT(ws_buffer_count(fx->ws) == 1U);
    TEST_ASSERT(focused_path_is(&tf, "Beta.md"));
    tree_fx_destroy(&tf);
}

static void test_reveal_on_focus(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    keys(fx, "<Esc>");
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "e %s/alpha/deep/leaf.c", tf.tmp.dir);
    cmdline(fx, cmd + 0);
    TEST_ASSERT(focused_path_is(&tf, "alpha/deep/leaf.c"));
    TEST_ASSERT(selected_is(&tf, "alpha/deep/leaf.c"));
    TEST_ASSERT(ftree_entry(model(&tf), 0)->expanded && ftree_entry(model(&tf), 1)->expanded);

    test_fmt(cmd, sizeof(cmd), "e %s/zeta.c", tf.tmp.dir);
    cmdline(fx, cmd);
    TEST_ASSERT(selected_is(&tf, "zeta.c"));
    cmdline(fx, "bprev");
    TEST_ASSERT(selected_is(&tf, "alpha/deep/leaf.c"));

    cmdline(fx, "set notree_follow");
    TEST_ASSERT(!fx->ws->options.ui.tree_follow);
    test_fmt(cmd, sizeof(cmd), "e %s/Beta.md", tf.tmp.dir);
    cmdline(fx, cmd);
    TEST_ASSERT(selected_is(&tf, "alpha/deep/leaf.c"));
    cmdline(fx, "set tree_follow");
    cmdline(fx, "bnext");
    cmdline(fx, "bnext");
    TEST_ASSERT(
        selected_is(&tf, "alpha/deep/leaf.c") || selected_is(&tf, "zeta.c")
        || selected_is(&tf, "Beta.md")
    );

    ex(fx, "split");
    test_fmt(cmd, sizeof(cmd), "e %s/file2.txt", tf.tmp.dir);
    cmdline(fx, cmd);
    TEST_ASSERT(selected_is(&tf, "file2.txt"));
    keys(fx, "<C-w>");
    keys(fx, "w");
    TEST_ASSERT(!selected_is(&tf, "file2.txt"));

    keys(fx, ":tree-toggle<CR>");
    TEST_ASSERT(!fx->ws->tree.visible);
    cmdline(fx, "bnext");
    keys(fx, ":tree-toggle<CR>");
    TEST_ASSERT(fx->ws->tree.visible && !fx->ws->tree.focused);
    TEST_ASSERT(
        selected_is(&tf, "alpha/deep/leaf.c")
        || byte_buffer_length(ws_focused_buffer_const(fx->ws)->real_path) > 0
    );
    tree_fx_destroy(&tf);
}

static bool row_has_in(const Fx* fx, uint16_t row, uint16_t cols, const char* needle) {
    uint8_t text[1024];
    uint64_t len = 0;
    for (uint16_t c = 0; c < cols; c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        for (uint64_t i = 0; i < b.len && len + 1U < sizeof(text); i += 1U) {
            text[len] = b.ptr[i];
            len += 1U;
        }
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

static bool row_has(const Fx* fx, uint16_t row, const char* needle) {
    return row_has_in(fx, row, fx->ws->view_dims.cols, needle);
}

static bool tree_row_has(const Fx* fx, uint16_t row, const char* needle) {
    return row_has_in(fx, row, fx->ws->view_dims.tree_cols, needle);
}

static int32_t find_row(const Fx* fx, const char* needle) {
    for (uint16_t r = fx->ws->view_dims.top_rows; r < fx->ws->view_dims.rows; r += 1U) {
        if (tree_row_has(fx, r, needle)) {
            return (int32_t)r;
        }
    }
    return -1;
}

static const Cell* cell_after(const Fx* fx, uint16_t row, const char* name) {
    ByteSlice want = slice_from_cstr(name);
    for (uint16_t c = 0; c + want.len <= fx->ws->view_dims.tree_cols; c += 1U) {
        bool same = true;
        for (uint64_t i = 0; i < want.len && same; i += 1U) {
            ByteSlice b = cell_grid_cell_bytes(
                fx->grid, cell_grid_at(fx->grid, row, u16_from_u64((uint64_t)c + i))
            );
            same = b.len == 1U && b.ptr[0] == want.ptr[i];
        }
        if (same) {
            return cell_grid_at(fx->grid, row, c);
        }
    }
    return nullptr;
}

static void use_look(Fx* fx, bool icons) {
    fx->ws->options.ui = ui_options_default();
    fx->ws->options.ui.icons = icons;
    fx->ws->options.ui.clock = false;
    theme_reset_default(fx->ws->theme);
    ws_resize(fx->ws, fx->ws->view_dims.rows, fx->ws->view_dims.cols);
}

static void test_render_ascii_and_nerd(void) {
    static const uint16_t WIDTHS_UNDER_TEST[] = { 60, 100, 140 };
    for (uint32_t w = 0; w < 3U; w += 1U) {
        for (uint32_t pass = 0; pass < 2U; pass += 1U) {
            bool icons = pass == 1U;
            TreeFx tf;
            tree_fx_init_sized(&tf, 20, WIDTHS_UNDER_TEST[w]);
            Fx* fx = &tf.fx;
            use_look(fx, icons);
            keys(fx, "l");
            keys(fx, "l");
            fx_render(fx);
            uint16_t cols = fx->ws->view_dims.tree_cols;
            uint16_t want_cols = WIDTHS_UNDER_TEST[w] / 2U < 30U ? WIDTHS_UNDER_TEST[w] / 2U : 30U;
            TEST_ASSERT(cols == want_cols);
            TEST_ASSERT(row_has(fx, 0, "novus-tree-"));
            int32_t alpha = find_row(fx, "alpha");
            int32_t deep = find_row(fx, "deep");
            int32_t inner = find_row(fx, "inner.txt");
            int32_t zeta = find_row(fx, "zeta.c");
            TEST_ASSERT(alpha == 1 && deep == 2 && inner == 3 && zeta == 8);
            TEST_ASSERT(find_row(fx, "noise.log") < 0 && find_row(fx, "build") < 0);
            TEST_ASSERT(find_row(fx, ".hidden") < 0);
            TEST_ASSERT(row_has(fx, 19, " TREE "));
            TEST_ASSERT(fx_cell_is(fx, 5, cols, icons ? "\xE2\x94\x82" : "\xE2\x94\x82"));
            TEST_ASSERT(fx_cell_is(fx, 12, cols, "\xE2\x94\x82"));
            if (icons) {
                TEST_ASSERT(row_has(fx, (uint16_t)deep, "\xE2\x94\x9C"));
                TEST_ASSERT(row_has(fx, (uint16_t)inner, "\xE2\x94\x94"));
                TEST_ASSERT(row_has(fx, (uint16_t)alpha, "\xEF\x81\xBC"));
                TEST_ASSERT(row_has(fx, (uint16_t)deep, "\xEF\x81\xBB"));
                TEST_ASSERT(row_has(fx, (uint16_t)zeta, "\xEE\x98\x9E"));
            } else {
                TEST_ASSERT(row_has(fx, (uint16_t)deep, "+ >"));
                TEST_ASSERT(row_has(fx, (uint16_t)inner, "` "));
                TEST_ASSERT(row_has(fx, (uint16_t)alpha, "v alpha"));
            }
            const ViewRect rect = ws_focused_view_const(fx->ws)->rect;
            TEST_ASSERT(rect.x == cols + 1U);
            TEST_ASSERT((uint32_t)rect.x + rect.w == WIDTHS_UNDER_TEST[w]);
            const Cell* selected_cell = cell_after(fx, (uint16_t)deep, "deep");
            TEST_ASSERT(selected_cell != nullptr);
            TEST_ASSERT(color_eq(
                selected_cell->bg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_SELECTED_BG)
            ));
            const Cell* plain_cell = cell_after(fx, (uint16_t)zeta, "zeta.c");
            TEST_ASSERT(plain_cell != nullptr);
            TEST_ASSERT(
                color_eq(plain_cell->bg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_BG))
            );
            TEST_ASSERT(
                color_eq(plain_cell->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_FILE_FG))
            );
            const Cell* dir_cell = cell_after(fx, (uint16_t)alpha, "alpha");
            TEST_ASSERT(
                dir_cell != nullptr
                && color_eq(dir_cell->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_DIR_FG))
            );
            TEST_ASSERT(!fx->cursor.visible);
            tree_fx_destroy(&tf);
        }
    }
}

static void test_render_long_names_and_odd_bytes(void) {
    TreeFx tf;
    tree_fx_init_sized(&tf, 16, TREE_FX_COLS);
    Fx* fx = &tf.fx;
    use_look(fx, false);
    tmp_write(&tf.tmp, "a-really-long-file-name-that-cannot-fit-in-thirty-columns.txt", "x");
    tmp_write(&tf.tmp, "ctl\x01name", "x");
    tmp_write(&tf.tmp, "bad\xFF\xFEname", "x");
    tmp_write(&tf.tmp, "esc\x1b[31mred", "x");
    tmp_write(
        &tf.tmp,
        "wide\xE6\x97\xA5\xE6\x9C\xAC\xE6\x97\xA5\xE6\x9C\xAC\xE6\x97\xA5\xE6\x9C\xAC"
        "\xE6\x97\xA5\xE6\x9C\xAC",
        "x"
    );
    keys(fx, "R");
    fx_render(fx);
    TEST_ASSERT(find_row(fx, "a-really-long-file-name") > 0);
    TEST_ASSERT(find_row(fx, "~") > 0);
    TEST_ASSERT(find_row(fx, "ctl?name") > 0);
    TEST_ASSERT(find_row(fx, "bad") > 0);
    for (uint16_t r = 0; r < fx->ws->view_dims.rows; r += 1U) {
        for (uint16_t c = 0; c <= fx->ws->view_dims.tree_cols; c += 1U) {
            ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, r, c));
            for (uint64_t i = 0; i < b.len; i += 1U) {
                TEST_ASSERT(b.ptr[i] >= 0x20U && b.ptr[i] != 0x7FU);
            }
        }
    }
    select_rel(&tf, "ctl\x01name");
    keys(fx, "r");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && fx->ws->msg_log->message_is_error);
    tree_fx_destroy(&tf);
}

static void test_highlighting_open_modified_diagnostics(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    use_look(fx, false);
    select_rel(&tf, "alpha");
    keys(fx, "l");
    select_rel(&tf, "alpha/deep");
    keys(fx, "l");
    select_rel(&tf, "alpha/deep/leaf.c");
    keys(fx, "l");
    TEST_ASSERT(focused_path_is(&tf, "alpha/deep/leaf.c"));
    BufferId leaf = ws_focused_view_const(fx->ws)->buffer;
    keys(fx, " e");
    select_rel(&tf, "zeta.c");
    keys(fx, "l");
    BufferId zeta = ws_focused_view_const(fx->ws)->buffer;
    TEST_ASSERT(ws_buffer_count(fx->ws) == 2U);
    keys(fx, " e");
    fx_render(fx);

    int32_t leaf_row = find_row(fx, "leaf.c");
    int32_t zeta_row = find_row(fx, "zeta.c");
    int32_t beta_row = find_row(fx, "Beta.md");
    TEST_ASSERT(leaf_row > 0 && zeta_row > 0 && beta_row > 0);
    const Cell* c_zeta = cell_after(fx, (uint16_t)zeta_row, "zeta.c");
    const Cell* c_leaf = cell_after(fx, (uint16_t)leaf_row, "leaf.c");
    const Cell* c_beta = cell_after(fx, (uint16_t)beta_row, "Beta.md");
    TEST_ASSERT(c_zeta != nullptr && c_leaf != nullptr && c_beta != nullptr);
    TEST_ASSERT(color_eq(c_zeta->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_CURRENT_FG)));
    TEST_ASSERT((c_zeta->attrs & CELL_ATTR_BOLD) != 0);
    TEST_ASSERT(color_eq(c_leaf->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_OPEN_FG)));
    TEST_ASSERT(color_eq(c_beta->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_FILE_FG)));

    BufferSlot* slot = ws_buffer(fx->ws, leaf);
    ByteSlice msg = slice_from_cstr("bad");
    LspDiagSet* diags = lsp_doc_diags_mut(slot->lsp);
    TEST_ASSERT(lsp_diags_push(diags, 0, 2, LSP_SEV_WARNING, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(fx);
    leaf_row = find_row(fx, "leaf.c");
    c_leaf = cell_after(fx, (uint16_t)leaf_row, "leaf.c");
    TEST_ASSERT(color_eq(c_leaf->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_WARNING_FG)));
    TEST_ASSERT(row_has(fx, (uint16_t)leaf_row, "W "));
    int32_t deep_row = find_row(fx, "deep");
    int32_t alpha_row = find_row(fx, "alpha");
    TEST_ASSERT(color_eq(
        cell_after(fx, (uint16_t)deep_row, "deep")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_WARNING_FG)
    ));
    TEST_ASSERT(color_eq(
        cell_after(fx, (uint16_t)alpha_row, "alpha")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_WARNING_FG)
    ));
    TEST_ASSERT(row_has(fx, (uint16_t)alpha_row, "W "));
    TEST_ASSERT(!row_has(fx, (uint16_t)find_row(fx, "Beta.md"), "W "));

    TEST_ASSERT(lsp_diags_push(diags, 3, 4, LSP_SEV_ERROR, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(fx);
    leaf_row = find_row(fx, "leaf.c");
    TEST_ASSERT(color_eq(
        cell_after(fx, (uint16_t)leaf_row, "leaf.c")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_ERROR_FG)
    ));
    alpha_row = find_row(fx, "alpha");
    TEST_ASSERT(color_eq(
        cell_after(fx, (uint16_t)alpha_row, "alpha")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_ERROR_FG)
    ));
    TEST_ASSERT(row_has(fx, (uint16_t)alpha_row, "E "));

    ws_focus_view(fx->ws, session_focus(fx->ws->session));
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(fx->ws)->buffer, zeta));
    TEST_ASSERT(!ws_buffer_dirty(fx->ws, zeta));
    keys(fx, "<Esc>");
    keys(fx, "ix<Esc>");
    TEST_ASSERT(ws_buffer_dirty(fx->ws, zeta));
    fx_render(fx);
    zeta_row = find_row(fx, "zeta.c");
    TEST_ASSERT(row_has(fx, (uint16_t)zeta_row, "+"));
    TEST_ASSERT(!row_has(fx, (uint16_t)beta_row, "+ "));
    TEST_ASSERT(!ws_buffer_dirty(fx->ws, leaf));

    ex(fx, "palette tree_error_fg #010203");
    fx_render(fx);
    leaf_row = find_row(fx, "leaf.c");
    TEST_ASSERT(color_eq(cell_after(fx, (uint16_t)leaf_row, "leaf.c")->fg, color_rgb(1, 2, 3)));
    tree_fx_destroy(&tf);
}

static void test_narrow_terminal_autohide(void) {
    TreeFx tf;
    tree_fx_init_sized(&tf, 20, 100);
    Fx* fx = &tf.fx;
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 30U);
    ws_resize(fx->ws, 20, 59);
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 0U);
    TEST_ASSERT(fx->ws->tree.visible && !fx->ws->tree.focused);
    TEST_ASSERT(ws_focused_view_const(fx->ws)->rect.x == 0U);
    TEST_ASSERT(ws_focused_view_const(fx->ws)->rect.w == 59U);
    cell_grid_destroy(fx->grid);
    TEST_ASSERT(cell_grid_create(allocator_heap(), 20, 59, &fx->grid) == STATUS_OK);
    fx_render(fx);
    TEST_ASSERT(find_row(fx, "Beta.md") < 0);
    keys(fx, " e");
    TEST_ASSERT(!fx->ws->tree.focused);
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "too narrow"));
    ws_resize(fx->ws, 20, 60);
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 30U);
    keys(fx, " e");
    TEST_ASSERT(fx->ws->tree.focused);
    ws_resize(fx->ws, 20, 61);
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 30U);
    ws_resize(fx->ws, 3, 100);
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 0U);
    ws_resize(fx->ws, 20, 100);
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 30U);

    cmdline(fx, "set tree_width 20");
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 20U);
    TEST_ASSERT(ws_focused_view_const(fx->ws)->rect.x == 21U);
    cmdline(fx, "set tree_width 80");
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 50U);
    ws_resize(fx->ws, 20, 70);
    TEST_ASSERT(fx->ws->view_dims.tree_cols == 35U);
    TEST_ASSERT(ex_status(fx, "set tree_width 5") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_status(fx, "set tree_width 500") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_status(fx, "set tree_width abc") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_status(fx, "set tree_width") == STATUS_ERR_INVALID);
    TEST_ASSERT(fx->ws->msg_log->message_is_error);
    tree_fx_destroy(&tf);
}

static void test_commands_and_options(void) {
    Fx fx;
    fx_init_sized(&fx, "", TREE_FX_ROWS, TREE_FX_COLS);
    TmpDir tmp;
    tmp_make(&tmp);
    make_project(&tmp);
    char line[300];
    TEST_ASSERT(!fx.ws->tree.visible);

    ex(&fx, "tree-toggle");
    TEST_ASSERT(fx.ws->tree.visible && !fx.ws->tree.focused && fx.ws->view_dims.tree_cols == 30U);
    ex(&fx, "tree-focus");
    TEST_ASSERT(fx.ws->tree.focused);
    ex(&fx, "tree");
    TEST_ASSERT(!fx.ws->tree.visible && !fx.ws->tree.focused && fx.ws->view_dims.tree_cols == 0U);
    TEST_ASSERT(message_has(&fx, "closed"));
    ex(&fx, "tree");
    TEST_ASSERT(fx.ws->tree.visible && fx.ws->tree.focused);
    ex(&fx, "tree-toggle");
    TEST_ASSERT(!fx.ws->tree.visible);

    test_fmt(line, sizeof(line), "tree %s/alpha", tmp.dir);
    ex(&fx, line);
    TEST_ASSERT(fx.ws->tree.visible && fx.ws->tree.focused);
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 2U);
    TEST_ASSERT(slice_ends_with(ftree_root(fx.ws->tree.model), slice_from_cstr("/alpha")));
    TEST_ASSERT(message_has(&fx, "tree root"));

    test_fmt(line, sizeof(line), "tree %s", tmp.dir);
    ex(&fx, line);
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 6U);
    test_fmt(line, sizeof(line), "tree %s/nope", tmp.dir);
    TEST_ASSERT(ex_status(&fx, line) == STATUS_OK);
    TEST_ASSERT(fx.ws->msg_log->message_is_error && message_has(&fx, "not found"));
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 6U);
    test_fmt(line, sizeof(line), "tree %s/Beta.md", tmp.dir);
    TEST_ASSERT(ex_status(&fx, line) == STATUS_OK);
    TEST_ASSERT(fx.ws->msg_log->message_is_error && message_has(&fx, "not a directory"));
    TEST_ASSERT(ex_status(&fx, "tree a b") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_status(&fx, "tree-focus x") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_status(&fx, "tree! x") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_status(&fx, "tree \"\"") == STATUS_ERR_INVALID);

    char extra[400];
    test_fmt(extra, sizeof(extra), "%s/.dot.txt", tmp.dir);
    tmp_write(&tmp, ".dot.txt", "x");
    ex(&fx, "tree-refresh");
    TEST_ASSERT(message_has(&fx, "refreshed"));
    TEST_ASSERT(index_of(fx.ws->tree.model, fx.frame, ".dot.txt") == FTREE_NONE);
    cmdline(&fx, "set tree_hidden");
    TEST_ASSERT(fx.ws->options.ui.tree_hidden);
    TEST_ASSERT(index_of(fx.ws->tree.model, fx.frame, ".dot.txt") != FTREE_NONE);
    TEST_ASSERT(index_of(fx.ws->tree.model, fx.frame, "noise.log") != FTREE_NONE);
    TEST_ASSERT(index_of(fx.ws->tree.model, fx.frame, ".git") == FTREE_NONE);
    cmdline(&fx, "set notree_hidden");
    TEST_ASSERT(index_of(fx.ws->tree.model, fx.frame, ".dot.txt") == FTREE_NONE);
    cmdline(&fx, "set tree_hidden true");
    TEST_ASSERT(fx.ws->options.ui.tree_hidden);
    cmdline(&fx, "set tree_hidden false");
    TEST_ASSERT(!fx.ws->options.ui.tree_hidden);
    TEST_ASSERT(ex_status(&fx, "set tree_hidden maybe") == STATUS_ERR_INVALID);

    ex(&fx, "map normal <space>t tree_focus");
    ex(&fx, "map normal <space>y :tree-toggle");
    keys(&fx, "<Esc>");
    keys(&fx, " y");
    TEST_ASSERT(!fx.ws->tree.visible);
    keys(&fx, " t");
    TEST_ASSERT(fx.ws->tree.visible && fx.ws->tree.focused);

    ex(&fx, "palette tree_bg #112233");
    TEST_ASSERT(
        color_eq(theme_role_color(fx.ws->theme, THEME_ROLE_TREE_BG), color_rgb(0x11, 0x22, 0x33))
    );
    TEST_ASSERT(ex_status(&fx, "palette tree_nope #112233") == STATUS_ERR_INVALID);
    fx_destroy(&fx);
    tmp_remove(&tmp);
}

static void test_palette_slots_in_every_preset(void) {
    static const char* const SLOTS[] = {
        "tree_bg",          "tree_fg",          "tree_dir_fg",     "tree_file_fg",
        "tree_selected_bg", "tree_selected_fg", "tree_open_fg",    "tree_current_fg",
        "tree_modified_fg", "tree_error_fg",    "tree_warning_fg", "tree_guide_fg",
    };
    uint32_t found = 0;
    for (uint32_t i = 0; i < theme_slot_count(); i += 1U) {
        ByteSlice name = theme_slot_name(i);
        for (uint32_t s = 0; s < sizeof(SLOTS) / sizeof(SLOTS[0]); s += 1U) {
            found += slice_eq(name, slice_from_cstr(SLOTS[s])) ? 1U : 0U;
        }
    }
    TEST_ASSERT(found == 12U);
    Theme* theme = nullptr;
    TEST_ASSERT(theme_create(allocator_heap(), &theme) == STATUS_OK);
    Theme* copy = nullptr;
    TEST_ASSERT(theme_create(allocator_heap(), &copy) == STATUS_OK);
    for (uint32_t p = 0; p < theme_preset_count(); p += 1U) {
        TEST_ASSERT(theme_load_preset(theme, theme_preset_name(p)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_DIR_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_ERROR_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_WARNING_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_GUIDE_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_SELECTED_BG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_OPEN_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_CURRENT_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_MODIFIED_FG)));
        for (uint32_t s = 0; s < sizeof(SLOTS) / sizeof(SLOTS[0]); s += 1U) {
            theme_copy(copy, theme);
            TEST_ASSERT(theme_set_slot(copy, slice_from_cstr(SLOTS[s]), color_rgb(9, 8, 7)));
        }
    }
    theme_reset_default(theme);
    TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_BG)));
    TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_FILE_FG)));
    theme_destroy(copy);
    theme_destroy(theme);
}

static void test_prompt_rendering_and_label(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "Beta.md");
    keys(fx, "d");
    fx_render(fx);
    TEST_ASSERT(row_has(fx, (uint16_t)(fx->ws->view_dims.rows - 1U), "delete Beta.md? [y/N]:"));
    keys(fx, "n");
    select_rel(&tf, "alpha");
    keys(fx, "d");
    fx_render(fx);
    TEST_ASSERT(row_has(fx, (uint16_t)(fx->ws->view_dims.rows - 1U), "delete dir alpha? [y/N]:"));
    keys(fx, "n");
    keys(fx, "a");
    fx_render(fx);
    TEST_ASSERT(row_has(fx, (uint16_t)(fx->ws->view_dims.rows - 1U), "add:alpha/"));
    keys(fx, "<Esc>");
    keys(fx, "r");
    fx_render(fx);
    TEST_ASSERT(row_has(fx, (uint16_t)(fx->ws->view_dims.rows - 1U), "rename to:alpha"));
    keys(fx, "<Esc>");
    tree_fx_destroy(&tf);
}

static void test_tree_with_other_modes_and_empty_dir(void) {
    Fx fx;
    fx_init_sized(&fx, "", TREE_FX_ROWS, TREE_FX_COLS);
    TmpDir tmp;
    tmp_make(&tmp);
    char line[300];
    test_fmt(line, sizeof(line), "tree %s", tmp.dir);
    ex(&fx, line);
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 0U);
    keys(&fx, "jjkhlGgg<CR>R");
    keys(&fx, "d");
    keys(&fx, "r");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_render(&fx);
    TEST_ASSERT(find_row(&fx, "(empty)") > 0);
    keys(&fx, "a");
    keys(&fx, "first.txt<CR>");
    TEST_ASSERT(tmp_exists(&tmp, "first.txt"));
    TEST_ASSERT(ftree_count(fx.ws->tree.model) == 1U);
    fx_paste(&fx, "ignored");
    TEST_ASSERT(fx.ws->tree.focused);
    fx_destroy(&fx);
    tmp_remove(&tmp);
}

int main(void) {
    static const TestCase cases[] = {
        { "gitignore_basics", test_gitignore_basics },
        { "gitignore_anchoring_and_dir_only", test_gitignore_anchoring_and_dir_only },
        { "gitignore_negation", test_gitignore_negation },
        { "gitignore_double_star", test_gitignore_double_star },
        { "gitignore_ancestors_and_caps", test_gitignore_ancestors_and_caps },
        { "name_order_and_plainness", test_name_order_and_plainness },
        { "fs_wrappers", test_fs_wrappers },
        { "listing_order_hidden_and_ignore", test_listing_order_hidden_and_ignore },
        { "refresh_and_reveal", test_refresh_and_reveal },
        { "odd_names_and_depth_cap", test_odd_names_and_depth_cap },
        { "navigation_keys", test_navigation_keys },
        { "scroll_keeps_selection_visible", test_scroll_keeps_selection_visible },
        { "open_file_into_last_view", test_open_file_into_last_view },
        { "scratch_replacement", test_scratch_replacement },
        { "add_file_and_directory", test_add_file_and_directory },
        { "rename", test_rename },
        { "rename_updates_open_buffers", test_rename_updates_open_buffers },
        { "dirty_buffers_block_operations", test_dirty_buffers_block_operations },
        { "delete", test_delete },
        { "reveal_on_focus", test_reveal_on_focus },
        { "render_ascii_and_nerd", test_render_ascii_and_nerd },
        { "render_long_names_and_odd_bytes", test_render_long_names_and_odd_bytes },
        { "highlighting_open_modified_diagnostics", test_highlighting_open_modified_diagnostics },
        { "narrow_terminal_autohide", test_narrow_terminal_autohide },
        { "commands_and_options", test_commands_and_options },
        { "palette_slots_in_every_preset", test_palette_slots_in_every_preset },
        { "prompt_rendering_and_label", test_prompt_rendering_and_label },
        { "tree_with_other_modes_and_empty_dir", test_tree_with_other_modes_and_empty_dir },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
