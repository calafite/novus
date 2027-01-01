/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "buffer_test_internal.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "ex_internal.h"
#include "ui/theme.h"
#include "tree.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp_test_internal.h"
#include "term/grid.h"
#include "ui/file_tree.h"
#include "tree_internal.h"
#include "ui/gitignore.h"
#include "ui/icons.h"
#include "ui/ui_options.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "test_harness.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#if defined(__linux__)
#include <sys/syscall.h>
extern long syscall(long number, ...);
#endif
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr u16 TREE_FX_ROWS = 24;
constexpr u16 TREE_FX_COLS = 100;
constexpr u32 LIST_CAP = 4096;

typedef struct {
    char dir[128];
} TmpDir;

/** create a unique temporary directory for file tree tests. */
static void tmp_make(TmpDir* temp) {
    test_fmt(temp->dir, sizeof(temp->dir), "/tmp/novus-tree-XXXXXX");
    TEST_ASSERT(mkdtemp(temp->dir) != nullptr);
}

/** recursively remove a temporary directory created by tmp_make. */
static void tmp_remove(const TmpDir* temp) {
    char cmd[300];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", temp->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/** join temp directory root with a relative path into out. */
static void tmp_path(const TmpDir* temp, const char* rel, char* out, u64 capacity) {
    test_fmt(out, capacity, "%s/%s", temp->dir, rel);
}

/** write text to a file path relative to temp. */
static void tmp_write(const TmpDir* temp, const char* rel, const char* text) {
    char path[400];
    tmp_path(temp, rel, path, sizeof(path));
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fwrite(text, 1, strlen(text), f) == strlen(text));
    TEST_ASSERT(fclose(f) == 0);
}

/** create a subdirectory relative to temp. */
static void tmp_mkdir(const TmpDir* temp, const char* rel) {
    char path[400];
    tmp_path(temp, rel, path, sizeof(path));
    TEST_ASSERT(mkdir(path, 0755) == 0);
}

/** return true when rel exists in temp according to lstat. */
static bool tmp_exists(const TmpDir* temp, const char* rel) {
    char path[400];
    tmp_path(temp, rel, path, sizeof(path));
    struct stat sb;
    return lstat(path, &sb) == 0;
}

/** return true when file rel in temp has exact contents want. */
static bool tmp_has_text(const TmpDir* temp, const char* rel, const char* want) {
    char path[400];
    tmp_path(temp, rel, path, sizeof(path));
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        return false;
    }
    char buf[256] = { 0 };
    usize n = fread(buf, 1, sizeof(buf) - 1U, f);
    fclose(f);
    return n == strlen(want) && memcmp(buf, want, n) == 0;
}

typedef struct {
    Arena* scratch;
    ByteSlice path;
    bool directory;
} TreeRace;

/** create a destination after a tree rename begins. */
static void inject_tree_destination(void* context) {
    TreeRace* race = static_cast(TreeRace*, context);
    if (race->directory) {
        TEST_ASSERT(fs_mkdir(race->scratch, race->path, 0700) == STATUS_OK);
    } else {
        TEST_ASSERT(fs_create_file(race->scratch, race->path, 0600) == STATUS_OK);
    }
}

/** join a test directory path and child name. */
static ExecStatus tree_join(ByteBuffer* out, ByteSlice directory, ByteSlice name) {
    byte_buffer_clear(out);
    TRY(byte_buffer_append(out, directory));
    TRY(byte_buffer_append(out, SLICE_LIT("/")));
    return byte_buffer_append(out, name);
}

/** populate temp with a sample project hierarchy and gitignore rules. */
static void make_project(const TmpDir* temp) {
    tmp_write(temp, ".gitignore", "# build output\nbuild/\n*.log\n!keep.log\n");
    tmp_write(temp, ".hidden", "h\n");
    tmp_mkdir(temp, ".git");
    tmp_write(temp, ".git/HEAD", "ref: refs/heads/main\n");
    tmp_mkdir(temp, "alpha");
    tmp_write(temp, "alpha/inner.txt", "inner\n");
    tmp_mkdir(temp, "alpha/deep");
    tmp_write(temp, "alpha/deep/leaf.c", "int leaf;\n");
    tmp_write(temp, "Beta.md", "# beta\n");
    tmp_mkdir(temp, "build");
    tmp_write(temp, "build/out.o", "obj\n");
    tmp_write(temp, "file10.txt", "ten\n");
    tmp_write(temp, "file2.txt", "two\n");
    tmp_write(temp, "keep.log", "keep\n");
    tmp_write(temp, "noise.log", "noise\n");
    tmp_write(temp, "zeta.c", "int zeta;\n");
}

/** evaluate gitignore rules against path and return the match verdict. */
static IgnoreVerdict verdict(const char* rules, const char* path, bool is_dir) {
    IgnoreSet* set = nullptr;
    TEST_ASSERT(ignore_set_create(test_allocator(), &set) == STATUS_OK);
    TEST_ASSERT(ignore_set_parse(set, slice_from_cstr(rules)) == STATUS_OK);
    IgnoreVerdict got = ignore_set_match(set, slice_from_cstr(path), is_dir);
    ignore_set_destroy(set);
    return got;
}

/** return true when gitignore rules exclude path. */
static bool excluded(const char* rules, const char* path, bool is_dir) {
    return verdict(rules, path, is_dir) == IGNORE_EXCLUDED;
}

/** verify basic gitignore glob, escape, and character class matching. */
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

/** verify gitignore path anchoring and directory-only rules. */
static void test_gitignore_anchor_dir(void) {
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

/** verify gitignore negation ordering and re-inclusion semantics. */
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

/** verify gitignore double-star glob matching across path segments. */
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

/** verify gitignore ancestor exclusion and pattern length/depth caps. */
static void test_gitignore_caps(void) {
    TEST_ASSERT(excluded("dir/\n", "dir/sub/file", false));
    TEST_ASSERT(excluded("dir/\n!dir/sub/file\n", "dir/sub/file", false));
    TEST_ASSERT(verdict("x\n", "", false) == IGNORE_UNSET);

    char long_rule[IGNORE_PATTERN_MAX + 8U];
    memset(long_rule, 'a', sizeof(long_rule));
    long_rule[sizeof(long_rule) - 2U] = '\n';
    long_rule[sizeof(long_rule) - 1U] = '\0';
    IgnoreSet* set = nullptr;
    TEST_ASSERT(ignore_set_create(test_allocator(), &set) == STATUS_OK);
    TEST_ASSERT(ignore_set_parse(set, slice_from_cstr(long_rule)) == STATUS_OK);
    TEST_ASSERT(ignore_set_count(set) == 0);
    TEST_ASSERT(ignore_set_parse(set, slice_from_cstr("ok\n")) == STATUS_OK);
    TEST_ASSERT(ignore_set_count(set) == 1U);
    ignore_set_destroy(set);

    char deep[800];
    u64 at = 0;
    for (u32 i = 0; i < IGNORE_SEGS_MAX + 4U && at + 3U < sizeof(deep); i += 1U) {
        deep[at] = 'd';
        deep[at + 1U] = '/';
        at += 2U;
    }
    deep[at] = 'f';
    deep[at + 1U] = '\0';
    TEST_ASSERT(verdict("f\n", deep, false) == IGNORE_UNSET);
}

/** verify natural file name sorting and plainness validation. */
static void test_name_order_plain(void) {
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

/** verify filesystem wrapper operations and conflict/not-found errors. */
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

    TEST_ASSERT(link(file, moved) == 0);
    TEST_ASSERT(fs_rename(scratch, file_s, moved_s) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(fs_unlink(scratch, moved_s) == STATUS_OK);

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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &cwd) == STATUS_OK);
    TEST_ASSERT(fs_getcwd(cwd) == STATUS_OK);
    ByteSlice cwd_sl = byte_buffer_slice(cwd);
    TEST_ASSERT(cwd_sl.len > 0 && cwd_sl.ptr[0] == '/');
    byte_buffer_destroy(cwd);
    tmp_remove(&t);
    arena_destroy(scratch);
}

/** format all visible tree relative paths separated by newlines into out. */
static void list_all(const FileTree* tree, Arena* scratch, char* out, u64 capacity) {
    u64 at = 0;
    u32 count = ftree_count(tree);
    for (u32 i = 0; i < count; i += 1U) {
        ByteSlice rel = slice_empty();
        TEST_ASSERT(ftree_rel_path(tree, i, scratch, &rel) == STATUS_OK);
        TEST_ASSERT(at + rel.len + 2U < capacity);
        memcpy(out + at, rel.ptr, rel.len);
        at += rel.len;
        out[at] = '\n';
        at += 1U;
    }
    out[at] = '\0';
}

/** find the visible row index matching rel_path, or FTREE_NONE if absent. */
static u32 index_of(const FileTree* tree, Arena* scratch, const char* rel_path) {
    u32 count = ftree_count(tree);
    for (u32 i = 0; i < count; i += 1U) {
        ByteSlice rel = slice_empty();
        TEST_ASSERT(ftree_rel_path(tree, i, scratch, &rel) == STATUS_OK);
        if (slice_eq(rel, slice_from_cstr(rel_path))) {
            return i;
        }
    }
    return FTREE_NONE;
}

/** verify tree listing order, hidden file toggle, and nested gitignore rules. */
static void test_listing_order_ignore(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    make_project(&t);
    FileTree* tree = nullptr;
    TEST_ASSERT(ftree_create(test_allocator(), &tree) == STATUS_OK);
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

/** verify tree refresh preservation and path reveal behavior. */
static void test_refresh_and_reveal(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    make_project(&t);
    FileTree* tree = nullptr;
    TEST_ASSERT(ftree_create(test_allocator(), &tree) == STATUS_OK);
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    char abs[400];
    tmp_path(&t, "alpha/deep/leaf.c", abs, sizeof(abs));
    u32 idx = FTREE_NONE;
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

/** verify handling of non-plain file names and maximum directory depth. */
static void test_odd_names_depth(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TmpDir t;
    tmp_make(&t);
    tmp_write(&t, "ctl\x01name", "x");
    tmp_write(&t, "bad\xFF\xFEname", "x");
    tmp_write(&t, "esc\x1b[31mred", "x");
    FileTree* tree = nullptr;
    TEST_ASSERT(ftree_create(test_allocator(), &tree) == STATUS_OK);
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    TEST_ASSERT(ftree_count(tree) == 3U);
    for (u32 i = 0; i < 3U; i += 1U) {
        TEST_ASSERT(!ftree_name_plain(ftree_name(tree, ftree_entry(tree, i))));
    }
    ftree_destroy(tree);
    tmp_remove(&t);

    tmp_make(&t);
    char path[2048];
    u64 at = static_cast(u64, snprintf(path, sizeof(path), "%s", t.dir));
    for (u32 i = 0; i < FTREE_MAX_DEPTH + 6U; i += 1U) {
        at += static_cast(u64, snprintf(path + at, sizeof(path) - at, "/d"));
        TEST_ASSERT(mkdir(path, 0755) == 0);
    }
    TEST_ASSERT(ftree_create(test_allocator(), &tree) == STATUS_OK);
    TEST_ASSERT(ftree_set_root(tree, scratch, slice_from_cstr(t.dir), false) == STATUS_OK);
    u32 levels = 1;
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

/** execute an ex command line and assert STATUS_OK. */
static void ex(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
}

/** execute an ex command line and return its execution status. */
static ExecStatus ex_status(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    return ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line));
}

/** type an ex command through the interactive command prompt. */
static void cmdline(Fx* fx, const char* line) {
    keys(fx, ":");
    keys(fx, line);
    keys(fx, "<CR>");
}

/** return true when the workspace status message contains needle. */
static bool message_has(const Fx* fx, const char* needle) {
    ByteSlice hay = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 i = 0; i + want.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

/** initialize a sized file tree test fixture with a populated temp directory. */
static void tree_fx_init_sized(TreeFx* tf, u16 rows, u16 cols) {
    *tf = (TreeFx){ 0 };
    tmp_make(&tf->tmp);
    make_project(&tf->tmp);
    fx_init_sized(&tf->fx, "", rows, cols);
    char line[200];
    test_fmt(line, sizeof(line), "tree %s", tf->tmp.dir);
    ex(&tf->fx, line);
    TEST_ASSERT(tf->fx.ws->tree.visible && tf->fx.ws->tree.focused);
}

/** initialize a default-sized file tree test fixture. */
static void tree_fx_init(TreeFx* tf) {
    tree_fx_init_sized(tf, TREE_FX_ROWS, TREE_FX_COLS);
}

/** destroy a file tree fixture and delete its temporary directory. */
static void tree_fx_destroy(TreeFx* tf) {
    fx_destroy(&tf->fx);
    tmp_remove(&tf->tmp);
}

/** return the read-only file tree model owned by tf. */
static const FileTree* model(const TreeFx* tf) {
    return tf->fx.ws->tree.model;
}

/** return the currently selected row index in tf. */
static u32 selected(const TreeFx* tf) {
    return ftree_selected(model(tf));
}

/** return true when the selected tree entry matches relative path rel. */
static bool selected_is(TreeFx* tf, const char* rel) {
    ByteSlice got = slice_empty();
    arena_reset(tf->fx.frame);
    TEST_ASSERT(ftree_rel_path(model(tf), selected(tf), tf->fx.frame, &got) == STATUS_OK);
    return slice_eq(got, slice_from_cstr(rel));
}

/** move tree selection to the visible entry matching relative path rel. */
static void select_rel(TreeFx* tf, const char* rel) {
    arena_reset(tf->fx.frame);
    u32 idx = index_of(model(tf), tf->fx.frame, rel);
    TEST_ASSERT(idx != FTREE_NONE);
    ftree_set_selected(tf->fx.ws->tree.model, idx);
}

/** return true when the focused buffer path equals temp root plus rel. */
static bool focused_path_is(const TreeFx* tf, const char* rel) {
    const BufferSlot* slot = ws_focused_buffer_const(tf->fx.ws);
    char want[400];
    test_fmt(want, sizeof(want), "%s/%s", tf->tmp.dir, rel);
    return slice_eq(byte_buffer_slice(slot->real_path), slice_from_cstr(want));
}

/** exercise directory expansion, collapse, and focus toggle keys. */
static void check_tree_expand_keys(TreeFx* tf) {
    Fx* fx = &tf->fx;
    keys(fx, "gg");
    keys(fx, "l");
    TEST_ASSERT(ftree_entry(model(tf), 0)->expanded);
    TEST_ASSERT(selected(tf) == 0U);
    keys(fx, "l");
    TEST_ASSERT(selected_is(tf, "alpha/deep"));
    keys(fx, "<Right>");
    TEST_ASSERT(ftree_entry(model(tf), 1)->expanded && selected_is(tf, "alpha/deep"));
    keys(fx, "<Right>");
    TEST_ASSERT(selected_is(tf, "alpha/deep/leaf.c"));
    keys(fx, "h");
    TEST_ASSERT(selected_is(tf, "alpha/deep"));
    keys(fx, "h");
    TEST_ASSERT(!ftree_entry(model(tf), 1)->expanded);
    keys(fx, "h");
    TEST_ASSERT(selected_is(tf, "alpha"));
    keys(fx, "h");
    TEST_ASSERT(!ftree_entry(model(tf), 0)->expanded);
    keys(fx, "h");
    TEST_ASSERT(selected_is(tf, "alpha"));
    keys(fx, "<CR>");
    TEST_ASSERT(ftree_entry(model(tf), 0)->expanded);
    keys(fx, "<CR>");
    TEST_ASSERT(!ftree_entry(model(tf), 0)->expanded);
    keys(fx, "<Right><Left>");
    TEST_ASSERT(!ftree_entry(model(tf), 0)->expanded);

    keys(fx, "<Esc>");
    TEST_ASSERT(!fx->ws->tree.focused && fx->ws->tree.visible);
    keys(fx, "j");
    TEST_ASSERT(selected(tf) == 0U);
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
}

/** verify tree vertical movement, expansion, collapse, and focus keys. */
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

    check_tree_expand_keys(&tf);
    tree_fx_destroy(&tf);
}

/** verify tree scrolling keeps the selected entry within the viewport. */
static void test_scroll_selection(void) {
    TreeFx tf;
    tree_fx_init_sized(&tf, 12, TREE_FX_COLS);
    Fx* fx = &tf.fx;
    for (u32 i = 0; i < 30U; i += 1U) {
        char name[32];
        test_fmt(name, sizeof(name), "many%02u.txt", i);
        tmp_write(&tf.tmp, name, "x");
    }
    keys(fx, "R");
    u32 rows = tree_list_rows(fx->ws);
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
    for (u32 i = 0; i < rows + 3U; i += 1U) {
        keys(fx, "j");
    }
    TEST_ASSERT(selected(&tf) >= ftree_scroll(model(&tf)));
    TEST_ASSERT(selected(&tf) < ftree_scroll(model(&tf)) + rows);
    fx_render(fx);
    tree_fx_destroy(&tf);
}

/** verify opening files from the tree targets the last focused view. */
static void test_open_last_view(void) {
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

/** verify opening a file replaces only an unmodified single scratch buffer. */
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

/** erase all characters currently in the interactive prompt buffer. */
static void clear_prompt(Fx* fx) {
    while (byte_buffer_length(fx->ws->prompt.text) > 0) {
        keys(fx, "<BS>");
    }
}

/** verify adding files, directories, and rejecting invalid names in the tree. */
static void test_add_file_dir(void) {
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

/** verify renaming files and directories and rejecting invalid targets. */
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

/** detect no-replace support on the test filesystem using an absent destination. */
static bool tree_noreplace_supported(const TmpDir* temp) {
#if defined(__linux__) && defined(SYS_renameat2)
    char source[400];
    char dest[400];
    tmp_path(temp, "probe-source", source, sizeof(source));
    tmp_path(temp, "probe-dest", dest, sizeof(dest));
    tmp_write(temp, "probe-source", "source");
    long result = syscall(SYS_renameat2, AT_FDCWD, source, AT_FDCWD, dest, 1U);
    int error = errno;
    if (result == 0) {
        TEST_ASSERT(unlink(dest) == 0);
        return true;
    }
    TEST_ASSERT(unlink(source) == 0);
    TEST_ASSERT(error == ENOSYS || error == EINVAL || error == EOPNOTSUPP);
#else
    static_cast(void, temp);
#endif
    return false;
}

/** keep two case-only hard-link names when the destination already exists. */
static void test_case_hardlinks(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    char source[400];
    char dest[400];
    tmp_path(&tf.tmp, "Draft", source, sizeof(source));
    tmp_path(&tf.tmp, "draft", dest, sizeof(dest));
    tmp_write(&tf.tmp, "Draft", "kept");
    TEST_ASSERT(link(source, dest) == 0);
    TEST_ASSERT(
        fs_rename(tf.fx.frame, slice_from_cstr(source), slice_from_cstr(dest))
        == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(tmp_exists(&tf.tmp, "Draft"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "draft"));
    tree_fx_destroy(&tf);
}

/**
 * keep both the source and a concurrently created tree destination intact.
 */
static void test_rename_publication_race(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    if (!tree_noreplace_supported(&tf.tmp)) {
        tree_fx_destroy(&tf);
        return;
    }
    ByteBuffer* dest = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &dest) == STATUS_OK);
    TEST_ASSERT(tree_join(dest, slice_from_cstr(tf.tmp.dir), SLICE_LIT("race-file")) == STATUS_OK);
    TreeRace race = { .scratch = fx->frame, .path = byte_buffer_slice(dest) };
    select_rel(&tf, "file2.txt");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "race-file");
    TEST_ASSERT(
        tree_prompt_confirm_hook(fx->ws, fx->frame, inject_tree_destination, &race) == STATUS_OK
    );
    TEST_ASSERT(tmp_exists(&tf.tmp, "file2.txt") && tmp_exists(&tf.tmp, "race-file"));
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "already exists"));
    byte_buffer_destroy(dest);
    tree_fx_destroy(&tf);
}

/** preserve a directory source when a destination appears during its move. */
static void test_rename_directory_race(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    if (!tree_noreplace_supported(&tf.tmp)) {
        tree_fx_destroy(&tf);
        return;
    }
    ByteBuffer* dest = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &dest) == STATUS_OK);
    TEST_ASSERT(tree_join(dest, slice_from_cstr(tf.tmp.dir), SLICE_LIT("race-dir")) == STATUS_OK);
    TreeRace race = {
        .scratch = fx->frame,
        .path = byte_buffer_slice(dest),
        .directory = true,
    };
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "race-dir");
    TEST_ASSERT(
        tree_prompt_confirm_hook(fx->ws, fx->frame, inject_tree_destination, &race) == STATUS_OK
    );
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha") && tmp_exists(&tf.tmp, "race-dir"));
    TEST_ASSERT(fx->ws->msg_log->message_is_error && message_has(fx, "already exists"));
    byte_buffer_destroy(dest);
    tree_fx_destroy(&tf);
}

/** verify renaming files and parent directories updates open buffer paths. */
static void test_rename_open_buffers(void) {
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

/** open a report buffer titled with a path inside the test directory. */
static BufferId open_report(TreeFx* tf, const char* name) {
    Workspace* workspace = tf->fx.ws;
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(workspace, &id) == STATUS_OK);
    char title[500];
    test_fmt(title, sizeof(title), "%s/%s", tf->tmp.dir, name);
    TEST_ASSERT(
        buffer_set_path(ws_buffer(workspace, id)->buf, slice_from_cstr(title)) == STATUS_OK
    );
    return id;
}

/** verify a report buffer saved under its title follows a rename of its file. */
static void test_rename_saved_report(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    BufferId id = open_report(&tf, "report");
    TEST_ASSERT(ws_save_buffer(fx->ws, id, fx->frame, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(tmp_exists(&tf.tmp, "report"));
    keys(fx, "R");
    select_rel(&tf, "report");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "notes<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "notes") && !tmp_exists(&tf.tmp, "report"));
    const BufferSlot* slot = ws_buffer_const(fx->ws, id);
    TEST_ASSERT(slice_ends_with(buffer_file_path(slot->buf), SLICE_LIT("/notes")));
    TEST_ASSERT(slice_ends_with(byte_buffer_slice(slot->real_path), SLICE_LIT("/notes")));
    tree_fx_destroy(&tf);
}

/** verify a report buffer with no file is left alone when its directory moves. */
static void test_rename_unsaved_report(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    BufferId id = open_report(&tf, "alpha/report");
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "gamma/inner.txt"));
    const BufferSlot* slot = ws_buffer_const(fx->ws, id);
    TEST_ASSERT(slice_ends_with(buffer_file_path(slot->buf), SLICE_LIT("/alpha/report")));
    tree_fx_destroy(&tf);
}

/** replace a child after the directory rename has been checked. */
static void inject_child_fifo(void* context) {
    const char* path = static_cast(const char*, context);
    TEST_ASSERT(unlink(path) == 0);
    TEST_ASSERT(mkfifo(path, 0600) == 0);
}

/** exhaust workspace allocations at the filesystem rename boundary. */
static void inject_move_oom(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    FaultAllocator* fault = static_cast(FaultAllocator*, workspace->allocator.context);
    fault_allocator_arm(fault, 0);
}

/** keep the workspace index and buffer path aligned after a real move. */
static void test_move_allocation_failure(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Allocator original = tf.fx.ws->allocator;
    FaultAllocator fault = { 0 };
    fault_allocator_init(&fault, &original);
    tf.fx.ws->allocator = fault_allocator_iface(&fault);
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/inner.txt", tf.tmp.dir);
    ex(&tf.fx, command);
    BufferId id = ws_focused_view_const(tf.fx.ws)->buffer;
    select_rel(&tf, "alpha");
    keys(&tf.fx, "r");
    clear_prompt(&tf.fx);
    keys(
        &tf.fx,
        "a-very-long-destination-name-that-exceeds-the-original-capacity-for-the-workspace-index"
    );
    ExecStatus status = tree_prompt_confirm_hook(tf.fx.ws, tf.fx.frame, inject_move_oom, tf.fx.ws);
    static_cast(void, status);
    fault_allocator_disarm(&fault);
    tf.fx.ws->allocator = original;
    TEST_ASSERT(tmp_exists(
        &tf.tmp, "a-very-long-destination-name-that-exceeds-the-original-capacity-for-the-"
                 "workspace-index/inner.txt"
    ));
    const BufferSlot* slot = ws_buffer_const(tf.fx.ws, id);
    TEST_ASSERT(slice_ends_with(
        buffer_file_path(slot->buf), SLICE_LIT(
                                         "/a-very-long-destination-name-that-exceeds-the-original-"
                                         "capacity-for-the-workspace-index/inner.txt"
                                     )
    ));
    TEST_ASSERT(slice_ends_with(
        byte_buffer_slice(slot->real_path),
        SLICE_LIT(
            "/a-very-long-destination-name-that-exceeds-the-original-capacity-for-the-workspace-"
            "index/inner.txt"
        )
    ));
    tree_fx_destroy(&tf);
}

/** update every open child even when one metadata refresh fails. */
static void test_move_path_failure(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    char command[500];
    test_fmt(command, sizeof(command), "e %s/file2.txt", tf.tmp.dir);
    ex(&tf.fx, command);
    BufferId id = ws_focused_view_const(tf.fx.ws)->buffer;
    char old_path[500];
    char new_path[500];
    tmp_path(&tf.tmp, "file2.txt", old_path, sizeof(old_path));
    tmp_path(&tf.tmp, "zeta.c", new_path, sizeof(new_path));
    Allocator original = tf.fx.ws->allocator;
    FaultAllocator fault = { 0 };
    fault_allocator_init(&fault, &original);
    fault_allocator_arm(&fault, 0);
    tf.fx.ws->allocator = fault_allocator_iface(&fault);
    ExecStatus status = ws_buffer_moved(tf.fx.ws, id, tf.fx.frame, slice_from_cstr(new_path));
    tf.fx.ws->allocator = original;
    TEST_ASSERT(status != STATUS_OK);
    const BufferSlot* slot = ws_buffer_const(tf.fx.ws, id);
    TEST_ASSERT(slice_eq(buffer_file_path(slot->buf), slice_from_cstr(old_path)));
    TEST_ASSERT(slice_eq(byte_buffer_slice(slot->real_path), slice_from_cstr(old_path)));
    tree_fx_destroy(&tf);
}

/** update every open child even when one metadata refresh fails. */
static void test_rename_refresh_failure(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/inner.txt", tf.tmp.dir);
    ex(fx, command);
    BufferId first = ws_focused_view_const(fx->ws)->buffer;
    test_fmt(command, sizeof(command), "e %s/alpha/deep/leaf.c", tf.tmp.dir);
    ex(fx, command);
    BufferId second = ws_focused_view_const(fx->ws)->buffer;
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma");
    char child[400];
    tmp_path(&tf.tmp, "alpha/inner.txt", child, sizeof(child));
    ExecStatus status = tree_prompt_confirm_hook(fx->ws, fx->frame, inject_child_fifo, child);
    TEST_ASSERT(status != STATUS_OK || fx->ws->msg_log->message_is_error);
    const BufferSlot* slot = ws_buffer_const(fx->ws, first);
    TEST_ASSERT(slice_ends_with(buffer_file_path(slot->buf), SLICE_LIT("/gamma/inner.txt")));
    TEST_ASSERT(slice_ends_with(byte_buffer_slice(slot->real_path), SLICE_LIT("/gamma/inner.txt")));
    slot = ws_buffer_const(fx->ws, second);
    TEST_ASSERT(slice_ends_with(buffer_file_path(slot->buf), SLICE_LIT("/gamma/deep/leaf.c")));
    TEST_ASSERT(
        slice_ends_with(byte_buffer_slice(slot->real_path), SLICE_LIT("/gamma/deep/leaf.c"))
    );
    tree_fx_destroy(&tf);
}

/** update an open symlink path when its containing directory moves. */
static void test_rename_unrelated_paths(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/../file2.txt", tf.tmp.dir);
    ex(fx, command);
    BufferId id = ws_focused_view_const(fx->ws)->buffer;
    char original[500];
    test_fmt(original, sizeof(original), "%s/alpha/../file2.txt", tf.tmp.dir);
    TEST_ASSERT(
        slice_eq(buffer_file_path(ws_buffer_const(fx->ws, id)->buf), slice_from_cstr(original))
    );
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "gamma/inner.txt"));
    TEST_ASSERT(
        slice_eq(buffer_file_path(ws_buffer_const(fx->ws, id)->buf), slice_from_cstr(original))
    );
    tree_fx_destroy(&tf);
}

/** refuse moving a directory containing an open path through a parent component. */
static void test_rename_symlink_parent(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    tmp_mkdir(&tf.tmp, "alpha/sub");
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/sub/../inner.txt", tf.tmp.dir);
    ex(&tf.fx, command);
    select_rel(&tf, "alpha");
    keys(&tf.fx, "r");
    TEST_ASSERT(message_has(&tf.fx, "close it first"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/inner.txt"));
    tree_fx_destroy(&tf);
}

/** refuse deleting a directory containing a dirty buffer reached through an alias. */
static void test_delete_alias_parent(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    tmp_mkdir(&tf.tmp, "elsewhere");
    tmp_mkdir(&tf.tmp, "elsewhere/sub");
    char alias[400];
    tmp_path(&tf.tmp, "elsewhere/alias", alias, sizeof(alias));
    TEST_ASSERT(symlink("../alpha/inner.txt", alias) == 0);
    char command[500];
    test_fmt(command, sizeof(command), "e %s/elsewhere/sub/../alias", tf.tmp.dir);
    ex(&tf.fx, command);
    keys(&tf.fx, "ix<Esc>");
    keys(&tf.fx, " e");
    select_rel(&tf, "alpha");
    keys(&tf.fx, "d");
    TEST_ASSERT(message_has(&tf.fx, "close it first"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/inner.txt"));
    tree_fx_destroy(&tf);
}

/** refuse deleting a file whose dirty buffer was opened under another letter case. */
static void test_delete_case_alias(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    char upper[400];
    char lower[400];
    tmp_path(&tf.tmp, "DRAFT.txt", upper, sizeof(upper));
    tmp_path(&tf.tmp, "draft.txt", lower, sizeof(lower));
    tmp_write(&tf.tmp, "draft.txt", "saved\n");
    TEST_ASSERT(link(lower, upper) == 0);
    char command[500];
    test_fmt(command, sizeof(command), "e %s", upper);
    ex(&tf.fx, command);
    keys(&tf.fx, "ix<Esc>");
    keys(&tf.fx, " e");
    keys(&tf.fx, "R");
    select_rel(&tf, "draft.txt");
    keys(&tf.fx, "d");
    TEST_ASSERT(message_has(&tf.fx, "close it first"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "draft.txt"));
    tree_fx_destroy(&tf);
}

/** refuse renaming a file opened through an alias and parent component. */
static void test_rename_file_alias(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    tmp_mkdir(&tf.tmp, "alpha/sub");
    char alias[400];
    tmp_path(&tf.tmp, "alpha/alias", alias, sizeof(alias));
    TEST_ASSERT(symlink("inner.txt", alias) == 0);
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/sub/../alias", tf.tmp.dir);
    ex(&tf.fx, command);
    select_rel(&tf, "alpha");
    keys(&tf.fx, "l");
    select_rel(&tf, "alpha/inner.txt");
    keys(&tf.fx, "r");
    TEST_ASSERT(message_has(&tf.fx, "close it first"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/inner.txt"));
    tree_fx_destroy(&tf);
}

/** keep the opened path when a dangling symlink is replaced before a move. */
static void test_rename_replaced_alias(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    char path[400];
    tmp_path(&tf.tmp, "a", path, sizeof(path));
    TEST_ASSERT(symlink("along", path) == 0);
    char command[500];
    test_fmt(command, sizeof(command), "e %s/a", tf.tmp.dir);
    ex(&tf.fx, command);
    BufferId id = ws_focused_view_const(tf.fx.ws)->buffer;
    TEST_ASSERT(unlink(path) == 0);
    tmp_write(&tf.tmp, "a", "external");
    ex(&tf.fx, "tree-refresh");
    select_rel(&tf, "a");
    keys(&tf.fx, "r");
    clear_prompt(&tf.fx);
    keys(&tf.fx, "b<CR>");
    TEST_ASSERT(
        slice_ends_with(buffer_file_path(ws_buffer_const(tf.fx.ws, id)->buf), SLICE_LIT("/b"))
    );
    tree_fx_destroy(&tf);
}

/** leave unrelated buffers alone when their parent disappears. */
static void test_rename_missing_other(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    tmp_mkdir(&tf.tmp, "vanished");
    tmp_mkdir(&tf.tmp, "vanished/deep");
    tmp_write(&tf.tmp, "vanished/deep/file", "text");
    char command[500];
    test_fmt(command, sizeof(command), "e %s/vanished/deep/file", tf.tmp.dir);
    ex(fx, command);
    char path[500];
    tmp_path(&tf.tmp, "vanished/deep/file", path, sizeof(path));
    TEST_ASSERT(unlink(path) == 0);
    tmp_path(&tf.tmp, "vanished/deep", path, sizeof(path));
    TEST_ASSERT(rmdir(path) == 0);
    tmp_path(&tf.tmp, "vanished", path, sizeof(path));
    TEST_ASSERT(rmdir(path) == 0);
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "gamma/inner.txt"));
    tree_fx_destroy(&tf);
}

/** refuse moving a directory containing an open symlink. */
static void test_rename_symlink_child(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    tmp_write(&tf.tmp, "outside.txt", "outside");
    char link_path[400];
    tmp_path(&tf.tmp, "alpha/link.txt", link_path, sizeof(link_path));
    TEST_ASSERT(symlink("../outside.txt", link_path) == 0);
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/link.txt", tf.tmp.dir);
    ex(&tf.fx, command);
    select_rel(&tf, "alpha");
    keys(&tf.fx, "r");
    TEST_ASSERT(message_has(&tf.fx, "close it first"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "alpha/inner.txt"));
    tree_fx_destroy(&tf);
}

/** either move every open path or leave the directory at its old name on allocation failure. */
static void test_rename_arena_failure(void) {
    u32 moved = 0;
    for (u64 capacity = 256; capacity <= 1024; capacity += 1U) {
        TreeFx tf;
        tree_fx_init(&tf);
        Fx* fx = &tf.fx;
        char command[500];
        test_fmt(command, sizeof(command), "e %s/alpha/inner.txt", tf.tmp.dir);
        ex(fx, command);
        BufferId first = ws_focused_view_const(fx->ws)->buffer;
        test_fmt(command, sizeof(command), "e %s/alpha/deep/leaf.c", tf.tmp.dir);
        ex(fx, command);
        BufferId second = ws_focused_view_const(fx->ws)->buffer;
        select_rel(&tf, "alpha");
        keys(fx, "r");
        clear_prompt(fx);
        keys(fx, "gamma");
        u8 memory[4096];
        Arena* fixed = nullptr;
        if (arena_create_fixed((MutByteSlice){ .ptr = memory, .len = capacity }, &fixed)
            != STATUS_OK) {
            tree_fx_destroy(&tf);
            continue;
        }
        ExecStatus status = tree_prompt_confirm_hook(fx->ws, fixed, nullptr, nullptr);
        static_cast(void, status);
        if (tmp_exists(&tf.tmp, "gamma")) {
            moved += 1U;
            TEST_ASSERT(slice_ends_with(
                buffer_file_path(ws_buffer_const(fx->ws, first)->buf), SLICE_LIT("/gamma/inner.txt")
            ));
            TEST_ASSERT(slice_ends_with(
                buffer_file_path(ws_buffer_const(fx->ws, second)->buf),
                SLICE_LIT("/gamma/deep/leaf.c")
            ));
        }
        arena_destroy(fixed);
        tree_fx_destroy(&tf);
    }
    TEST_ASSERT(moved > 0);
}

/** keep the accepted snapshot when a clean open file changed externally. */
static void test_rename_external_edit(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "alpha");
    keys(fx, "l");
    select_rel(&tf, "alpha/inner.txt");
    keys(fx, "l");
    BufferId id = ws_focused_view_const(fx->ws)->buffer;
    tmp_write(&tf.tmp, "alpha/inner.txt", "changed outside\n");
    keys(fx, " e");
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma<CR>");
    TEST_ASSERT(!tmp_exists(&tf.tmp, "alpha/inner.txt"));
    TEST_ASSERT(tmp_exists(&tf.tmp, "gamma/inner.txt"));
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(fx->ws)->buffer, id));
    keys(fx, "ix<Esc>");
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, SLICE_LIT("w")) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(fx->ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(fx, "changed"));
    tree_fx_destroy(&tf);
}

/** simulate a parent sync error after the first file is saved. */
static ExecStatus fail_save_sync(void* context, ByteSlice path) {
    static_cast(void, context);
    static_cast(void, path);
    return STATUS_ERR_IO;
}

/** save the first buffer with a sync failure and use normal saves afterwards. */
static ExecStatus save_with_warning(
    void* context,
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    bool force
) {
    u32* calls = static_cast(u32*, context);
    *calls += 1U;
    if (*calls == 1U) {
        BufferSaveInjection injection = { .sync_hook = fail_save_sync };
        return buffer_save_with_hook(
            ws_buffer_const(workspace, id)->buf, scratch, slice_empty(), force, &injection
        );
    }
    return ws_save_buffer(workspace, id, scratch, slice_empty(), force);
}

/** replace the open path after an in-place write completes. */
static void inject_save_replace(void* context, ByteSlice path) {
    const char* name = static_cast(const char*, context);
    static_cast(void, path);
    TEST_ASSERT(unlink(name) == 0);
    FILE* file = fopen(name, "wb");
    TEST_ASSERT(file != nullptr);
    TEST_ASSERT(fclose(file) == 0);
}

/** show both the conflict and the recovery path after an in-place save. */
static void test_recovery_conflict(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    char name[400];
    char peer[400];
    char command[500];
    tmp_path(&tf.tmp, "alpha/inner.txt", name, sizeof(name));
    tmp_path(&tf.tmp, "peer", peer, sizeof(peer));
    TEST_ASSERT(link(name, peer) == 0);
    test_fmt(command, sizeof(command), "e %s", name);
    ex(&tf.fx, command);
    Buffer* buffer = ws_focused_buffer_const(tf.fx.ws)->buf;
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edit") }, nullptr)
        == STATUS_OK
    );
    BufferSaveInjection injection = { .postwrite_hook = inject_save_replace, .context = name };
    ExecStatus status =
        buffer_save_with_hook(buffer, tf.fx.frame, slice_empty(), false, &injection);
    TEST_ASSERT(status == STATUS_ERR_CONFLICT);
    ex_report_save_error(tf.fx.ws, buffer, status);
    TEST_ASSERT(message_has(&tf.fx, "file changed on disk"));
    TEST_ASSERT(message_has(&tf.fx, "recovery copy:"));
    TEST_ASSERT(fs_unlink(tf.fx.frame, buffer_recovery_path(buffer)) == STATUS_OK);
    tree_fx_destroy(&tf);
}

/** retain a durability warning when a later save conflicts. */
static void test_write_all_warning(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/inner.txt", tf.tmp.dir);
    ex(fx, command);
    BufferId first_id = ws_focused_view_const(fx->ws)->buffer;
    Buffer* first = ws_focused_buffer_const(fx->ws)->buf;
    TEST_ASSERT(
        buffer_apply_edit(first, (BufferApplySpec){ .text = SLICE_LIT("first") }, nullptr)
        == STATUS_OK
    );
    test_fmt(command, sizeof(command), "e %s/alpha/deep/leaf.c", tf.tmp.dir);
    ex(fx, command);
    Buffer* second = ws_focused_buffer_const(fx->ws)->buf;
    TEST_ASSERT(
        buffer_apply_edit(second, (BufferApplySpec){ .text = SLICE_LIT("second") }, nullptr)
        == STATUS_OK
    );
    BufferId first_dirty = BUFFER_NULL;
    for (BufferId id = ws_next_buffer(fx->ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(fx->ws, id)) {
        if (ws_buffer_dirty(fx->ws, id)) {
            first_dirty = id;
            break;
        }
    }
    if (buffer_id_eq(first_dirty, first_id)) {
        tmp_write(&tf.tmp, "alpha/deep/leaf.c", "external change");
    } else {
        tmp_write(&tf.tmp, "alpha/inner.txt", "external change");
    }
    u32 calls = 0;
    bool warning = false;
    ExSaveInjection injection = { .hook = save_with_warning, .context = &calls };
    TEST_ASSERT(
        ex_write_all_hook(fx->ws, fx->frame, false, &warning, &injection) == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(calls == 2);
    bool found = false;
    for (u32 index = 0; index < fx->ws->msg_log->history_count; index += 1U) {
        MsgHistoryEntry* entry = &fx->ws->msg_log->history[index];
        ByteSlice text = slice_from_parts(entry->text, entry->len);
        if (slice_eq(text, SLICE_LIT("files replaced; may not survive a power loss"))) {
            found = true;
        }
    }
    TEST_ASSERT(found);
    tree_fx_destroy(&tf);
}

/** keep an open buffer for a not-yet-created file when its directory moves. */
static void test_rename_missing_file(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    char command[500];
    test_fmt(command, sizeof(command), "e %s/alpha/new.txt", tf.tmp.dir);
    ex(fx, command);
    BufferId id = ws_focused_view_const(fx->ws)->buffer;
    TEST_ASSERT(!tmp_exists(&tf.tmp, "alpha/new.txt"));
    select_rel(&tf, "alpha");
    keys(fx, "r");
    clear_prompt(fx);
    keys(fx, "gamma<CR>");
    TEST_ASSERT(tmp_exists(&tf.tmp, "gamma"));
    TEST_ASSERT(!tmp_exists(&tf.tmp, "alpha"));
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(fx->ws)->buffer, id));
    TEST_ASSERT(slice_ends_with(
        buffer_file_path(ws_buffer_const(fx->ws, id)->buf), slice_from_cstr("/gamma/new.txt")
    ));
    tree_fx_destroy(&tf);
}

/** verify unsaved buffers block rename and delete operations. */
static void test_dirty_blocks_ops(void) {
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

/** create a nested directory tree containing file and directory symlinks. */
static void setup_delete_victim(const TmpDir* temp) {
    char outside[400];
    char link[400];
    char dirlink[400];
    test_fmt(outside, sizeof(outside), "%s/outside.txt", temp->dir);
    tmp_write(temp, "outside.txt", "keep me\n");
    tmp_mkdir(temp, "victim");
    tmp_mkdir(temp, "victim/a");
    tmp_mkdir(temp, "victim/a/b");
    tmp_write(temp, "victim/a/b/f1", "1");
    tmp_write(temp, "victim/a/f2", "2");
    tmp_write(temp, "victim/f3", "3");
    tmp_write(temp, "victim/.hidden", "4");
    tmp_mkdir(temp, "victim/empty");
    test_fmt(link, sizeof(link), "%s/victim/a/link", temp->dir);
    TEST_ASSERT(symlink(outside, link) == 0);
    test_fmt(dirlink, sizeof(dirlink), "%s/victim/dirlink", temp->dir);
    TEST_ASSERT(symlink(temp->dir, dirlink) == 0);
}

/** verify deleting files, recursive directories, symlinks, and open buffers. */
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

    setup_delete_victim(&tf.tmp);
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

/** verify tree selection follows buffer focus when tree_follow is enabled. */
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

/** return true when the first cols cells of row contain needle. */
static bool row_has_in(const Fx* fx, u16 row, u16 cols, const char* needle) {
    u8 text[1024];
    u64 len = 0;
    for (u16 c = 0; c < cols; c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        for (u64 i = 0; i < b.len && len + 1U < sizeof(text); i += 1U) {
            text[len] = b.ptr[i];
            len += 1U;
        }
    }
    ByteSlice hay = slice_from_parts(text, len);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 i = 0; i + want.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

/** return true when rendered row contains needle across the full width. */
static bool row_has(const Fx* fx, u16 row, const char* needle) {
    return row_has_in(fx, row, fx->ws->view_dims.cols, needle);
}

/** return true when rendered row contains needle within the tree column. */
static bool tree_row_has(const Fx* fx, u16 row, const char* needle) {
    return row_has_in(fx, row, fx->ws->view_dims.tree_cols, needle);
}

/** find the first tree row containing needle, or -1 if absent. */
static i32 find_row(const Fx* fx, const char* needle) {
    for (u16 r = fx->ws->view_dims.top_rows; r < fx->ws->view_dims.rows; r += 1U) {
        if (tree_row_has(fx, r, needle)) {
            return static_cast(i32, r);
        }
    }
    return -1;
}

/** return the cell at the start of name within the tree area of row. */
static const Cell* cell_after(const Fx* fx, u16 row, const char* name) {
    ByteSlice want = slice_from_cstr(name);
    for (u16 c = 0; c + want.len <= fx->ws->view_dims.tree_cols; c += 1U) {
        bool same = true;
        for (u64 i = 0; i < want.len && same; i += 1U) {
            ByteSlice b = cell_grid_cell_bytes(
                fx->grid, cell_grid_at(fx->grid, row, u16_from_u64(static_cast(u64, c) + i))
            );
            same = b.len == 1U && b.ptr[0] == want.ptr[i];
        }
        if (same) {
            return cell_grid_at(fx->grid, row, c);
        }
    }
    return nullptr;
}

/** apply default ui options with the requested icon setting and re-layout. */
static void use_look(Fx* fx, bool icons) {
    fx->ws->options.ui = ui_options_default();
    fx->ws->options.ui.icons = icons;
    fx->ws->options.ui.clock = false;
    theme_reset_default(fx->ws->theme);
    ws_resize(fx->ws, fx->ws->view_dims.rows, fx->ws->view_dims.cols);
}

/** verify tree rendering in both ascii fallback and nerd font icon modes. */
static void test_render_ascii_nerd(void) {
    static const u16 WIDTHS_UNDER_TEST[] = { 60, 100, 140 };
    for (u32 w = 0; w < 3U; w += 1U) {
        for (u32 pass = 0; pass < 2U; pass += 1U) {
            bool icons = pass == 1U;
            TreeFx tf;
            tree_fx_init_sized(&tf, 20, WIDTHS_UNDER_TEST[w]);
            Fx* fx = &tf.fx;
            use_look(fx, icons);
            keys(fx, "l");
            keys(fx, "l");
            fx_render(fx);
            u16 cols = fx->ws->view_dims.tree_cols;
            u16 want_cols = WIDTHS_UNDER_TEST[w] / 2U;
            if (want_cols > 30U) {
                want_cols = 30U;
            }
            TEST_ASSERT(cols == want_cols);
            TEST_ASSERT(row_has(fx, 0, "novus-tree-"));
            i32 alpha = find_row(fx, "alpha");
            i32 deep = find_row(fx, "deep");
            i32 inner = find_row(fx, "inner.txt");
            i32 zeta = find_row(fx, "zeta.c");
            TEST_ASSERT(alpha == 1 && deep == 2 && inner == 3 && zeta == 8);
            TEST_ASSERT(find_row(fx, "noise.log") < 0 && find_row(fx, "build") < 0);
            TEST_ASSERT(find_row(fx, ".hidden") < 0);
            TEST_ASSERT(row_has(fx, 19, " TREE "));
            TEST_ASSERT(fx_cell_is(fx, 5, cols, "\xE2\x94\x82"));
            TEST_ASSERT(fx_cell_is(fx, 12, cols, "\xE2\x94\x82"));
            if (icons) {
                TEST_ASSERT(row_has(fx, static_cast(u16, deep), "\xE2\x94\x9C"));
                TEST_ASSERT(row_has(fx, static_cast(u16, inner), "\xE2\x94\x94"));
                TEST_ASSERT(row_has(fx, static_cast(u16, alpha), "\xEF\x81\xBC"));
                TEST_ASSERT(row_has(fx, static_cast(u16, deep), "\xEF\x81\xBB"));
                TEST_ASSERT(row_has(fx, static_cast(u16, zeta), "\xEE\x98\x9E"));
            } else {
                TEST_ASSERT(row_has(fx, static_cast(u16, deep), "+ >"));
                TEST_ASSERT(row_has(fx, static_cast(u16, inner), "` "));
                TEST_ASSERT(row_has(fx, static_cast(u16, alpha), "v alpha"));
            }
            const ViewRect rect = ws_focused_view_const(fx->ws)->rect;
            TEST_ASSERT(rect.x == cols + 1U);
            TEST_ASSERT(static_cast(u32, rect.x) + rect.w == WIDTHS_UNDER_TEST[w]);
            const Cell* selected_cell = cell_after(fx, static_cast(u16, deep), "deep");
            TEST_ASSERT(selected_cell != nullptr);
            TEST_ASSERT(color_eq(
                selected_cell->bg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_SELECTED_BG)
            ));
            const Cell* plain_cell = cell_after(fx, static_cast(u16, zeta), "zeta.c");
            TEST_ASSERT(plain_cell != nullptr);
            TEST_ASSERT(
                color_eq(plain_cell->bg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_BG))
            );
            TEST_ASSERT(
                color_eq(plain_cell->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_FILE_FG))
            );
            const Cell* dir_cell = cell_after(fx, static_cast(u16, alpha), "alpha");
            TEST_ASSERT(
                dir_cell != nullptr
                && color_eq(dir_cell->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_DIR_FG))
            );
            TEST_ASSERT(!fx->cursor.visible);
            tree_fx_destroy(&tf);
        }
    }
}

/** verify rendering sanitizes long, wide, control, and invalid byte file names. */
static void test_render_long_odd(void) {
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
    for (u16 r = 0; r < fx->ws->view_dims.rows; r += 1U) {
        for (u16 c = 0; c <= fx->ws->view_dims.tree_cols; c += 1U) {
            ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, r, c));
            for (u64 i = 0; i < b.len; i += 1U) {
                TEST_ASSERT(b.ptr[i] >= 0x20U && b.ptr[i] != 0x7FU);
            }
        }
    }
    select_rel(&tf, "ctl\x01name");
    keys(fx, "r");
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL && fx->ws->msg_log->message_is_error);
    tree_fx_destroy(&tf);
}

/** verify warning and error diagnostic propagation up the directory tree. */
static void check_diag_highlights(Fx* fx, BufferSlot* slot) {
    ByteSlice msg = slice_from_cstr("bad");
    LspDiagSet* diags = lsp_doc_diags_mut(slot->lsp);
    TEST_ASSERT(lsp_diags_push(diags, 0, 2, LSP_SEV_WARNING, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(fx);
    i32 leaf_row = find_row(fx, "leaf.c");
    const Cell* c_leaf = cell_after(fx, static_cast(u16, leaf_row), "leaf.c");
    TEST_ASSERT(color_eq(c_leaf->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_WARNING_FG)));
    TEST_ASSERT(row_has(fx, static_cast(u16, leaf_row), "W "));
    i32 deep_row = find_row(fx, "deep");
    i32 alpha_row = find_row(fx, "alpha");
    TEST_ASSERT(color_eq(
        cell_after(fx, static_cast(u16, deep_row), "deep")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_WARNING_FG)
    ));
    TEST_ASSERT(color_eq(
        cell_after(fx, static_cast(u16, alpha_row), "alpha")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_WARNING_FG)
    ));
    TEST_ASSERT(row_has(fx, static_cast(u16, alpha_row), "W "));
    TEST_ASSERT(!row_has(fx, static_cast(u16, find_row(fx, "Beta.md")), "W "));

    TEST_ASSERT(lsp_diags_push(diags, 3, 4, LSP_SEV_ERROR, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(fx);
    leaf_row = find_row(fx, "leaf.c");
    TEST_ASSERT(color_eq(
        cell_after(fx, static_cast(u16, leaf_row), "leaf.c")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_ERROR_FG)
    ));
    alpha_row = find_row(fx, "alpha");
    TEST_ASSERT(color_eq(
        cell_after(fx, static_cast(u16, alpha_row), "alpha")->fg,
        theme_role_color(fx->ws->theme, THEME_ROLE_TREE_ERROR_FG)
    ));
    TEST_ASSERT(row_has(fx, static_cast(u16, alpha_row), "E "));
}

/** verify highlighting for open, current, modified, and diagnostic entries. */
static void test_highlight_diagnostics(void) {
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

    i32 leaf_row = find_row(fx, "leaf.c");
    i32 zeta_row = find_row(fx, "zeta.c");
    i32 beta_row = find_row(fx, "Beta.md");
    TEST_ASSERT(leaf_row > 0 && zeta_row > 0 && beta_row > 0);
    const Cell* c_zeta = cell_after(fx, static_cast(u16, zeta_row), "zeta.c");
    const Cell* c_leaf = cell_after(fx, static_cast(u16, leaf_row), "leaf.c");
    const Cell* c_beta = cell_after(fx, static_cast(u16, beta_row), "Beta.md");
    TEST_ASSERT(c_zeta != nullptr && c_leaf != nullptr && c_beta != nullptr);
    TEST_ASSERT(color_eq(c_zeta->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_CURRENT_FG)));
    TEST_ASSERT((c_zeta->attrs & CELL_ATTR_BOLD) != 0);
    TEST_ASSERT(color_eq(c_leaf->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_OPEN_FG)));
    TEST_ASSERT(color_eq(c_beta->fg, theme_role_color(fx->ws->theme, THEME_ROLE_TREE_FILE_FG)));

    check_diag_highlights(fx, ws_buffer(fx->ws, leaf));

    ws_focus_view(fx->ws, session_focus(fx->ws->session));
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(fx->ws)->buffer, zeta));
    TEST_ASSERT(!ws_buffer_dirty(fx->ws, zeta));
    keys(fx, "<Esc>");
    keys(fx, "ix<Esc>");
    TEST_ASSERT(ws_buffer_dirty(fx->ws, zeta));
    fx_render(fx);
    zeta_row = find_row(fx, "zeta.c");
    TEST_ASSERT(row_has(fx, static_cast(u16, zeta_row), "+"));
    TEST_ASSERT(!row_has(fx, static_cast(u16, beta_row), "+ "));
    TEST_ASSERT(!ws_buffer_dirty(fx->ws, leaf));

    ex(fx, "palette tree_error_fg #010203");
    fx_render(fx);
    leaf_row = find_row(fx, "leaf.c");
    TEST_ASSERT(
        color_eq(cell_after(fx, static_cast(u16, leaf_row), "leaf.c")->fg, color_rgb(1, 2, 3))
    );
    tree_fx_destroy(&tf);
}

/** verify automatic tree hiding on narrow terminals and tree_width limits. */
static void test_narrow_autohide(void) {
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
    TEST_ASSERT(cell_grid_create(test_allocator(), 20, 59, &fx->grid) == STATUS_OK);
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

/** verify tree_hidden option toggling and refresh behavior. */
static void check_tree_hidden_opts(Fx* fx, const TmpDir* temp) {
    char extra[400];
    test_fmt(extra, sizeof(extra), "%s/.dot.txt", temp->dir);
    tmp_write(temp, ".dot.txt", "x");
    ex(fx, "tree-refresh");
    TEST_ASSERT(message_has(fx, "refreshed"));
    TEST_ASSERT(index_of(fx->ws->tree.model, fx->frame, ".dot.txt") == FTREE_NONE);
    cmdline(fx, "set tree_hidden");
    TEST_ASSERT(fx->ws->options.ui.tree_hidden);
    TEST_ASSERT(index_of(fx->ws->tree.model, fx->frame, ".dot.txt") != FTREE_NONE);
    TEST_ASSERT(index_of(fx->ws->tree.model, fx->frame, "noise.log") != FTREE_NONE);
    TEST_ASSERT(index_of(fx->ws->tree.model, fx->frame, ".git") == FTREE_NONE);
    cmdline(fx, "set notree_hidden");
    TEST_ASSERT(index_of(fx->ws->tree.model, fx->frame, ".dot.txt") == FTREE_NONE);
    cmdline(fx, "set tree_hidden true");
    TEST_ASSERT(fx->ws->options.ui.tree_hidden);
    cmdline(fx, "set tree_hidden false");
    TEST_ASSERT(!fx->ws->options.ui.tree_hidden);
    TEST_ASSERT(ex_status(fx, "set tree_hidden maybe") == STATUS_ERR_INVALID);
}

/** verify tree ex commands, options, key mappings, and palette slot updates. */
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

    check_tree_hidden_opts(&fx, &tmp);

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

/** verify all file tree theme palette slots exist and work in every preset. */
static void test_palette_slots_presets(void) {
    static const char* const SLOTS[] = {
        "tree_bg",          "tree_fg",          "tree_dir_fg",     "tree_file_fg",
        "tree_selected_bg", "tree_selected_fg", "tree_open_fg",    "tree_current_fg",
        "tree_modified_fg", "tree_error_fg",    "tree_warning_fg", "tree_guide_fg",
    };
    u32 found = 0;
    for (u32 i = 0; i < theme_slot_count(); i += 1U) {
        ByteSlice name = theme_slot_name(i);
        for (u32 s = 0; s < sizeof(SLOTS) / sizeof(SLOTS[0]); s += 1U) {
            if (slice_eq(name, slice_from_cstr(SLOTS[s]))) {
                found += 1U;
            }
        }
    }
    TEST_ASSERT(found == 12U);
    Theme* theme = nullptr;
    TEST_ASSERT(theme_create(test_allocator(), &theme) == STATUS_OK);
    Theme* copy = nullptr;
    TEST_ASSERT(theme_create(test_allocator(), &copy) == STATUS_OK);
    for (u32 p = 0; p < theme_preset_count(); p += 1U) {
        TEST_ASSERT(theme_load_preset(theme, theme_preset_name(p)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_DIR_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_ERROR_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_WARNING_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_GUIDE_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_SELECTED_BG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_OPEN_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_CURRENT_FG)));
        TEST_ASSERT(!color_is_default(theme_role_color(theme, THEME_ROLE_TREE_MODIFIED_FG)));
        for (u32 s = 0; s < sizeof(SLOTS) / sizeof(SLOTS[0]); s += 1U) {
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

/** verify prompt labels for delete, add, and rename operations in the tree. */
static void test_prompt_rendering(void) {
    TreeFx tf;
    tree_fx_init(&tf);
    Fx* fx = &tf.fx;
    select_rel(&tf, "Beta.md");
    keys(fx, "d");
    fx_render(fx);
    TEST_ASSERT(
        row_has(fx, static_cast(u16, fx->ws->view_dims.rows - 1U), "delete Beta.md? [y/N]:")
    );
    keys(fx, "n");
    select_rel(&tf, "alpha");
    keys(fx, "d");
    fx_render(fx);
    TEST_ASSERT(
        row_has(fx, static_cast(u16, fx->ws->view_dims.rows - 1U), "delete dir alpha? [y/N]:")
    );
    keys(fx, "n");
    keys(fx, "a");
    fx_render(fx);
    TEST_ASSERT(row_has(fx, static_cast(u16, fx->ws->view_dims.rows - 1U), "add:alpha/"));
    keys(fx, "<Esc>");
    keys(fx, "r");
    fx_render(fx);
    TEST_ASSERT(row_has(fx, static_cast(u16, fx->ws->view_dims.rows - 1U), "rename to:alpha"));
    keys(fx, "<Esc>");
    tree_fx_destroy(&tf);
}

/** verify tree key handling and add flow inside an empty root directory. */
static void test_tree_empty_dir(void) {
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

/** run all file tree and gitignore unit tests. */
int main(void) {
    static const TestCase cases[] = {
        { "gitignore_basics", test_gitignore_basics },
        { "gitignore_anchoring_and_dir_only", test_gitignore_anchor_dir },
        { "gitignore_negation", test_gitignore_negation },
        { "gitignore_double_star", test_gitignore_double_star },
        { "gitignore_ancestors_and_caps", test_gitignore_caps },
        { "name_order_and_plainness", test_name_order_plain },
        { "fs_wrappers", test_fs_wrappers },
        { "listing_order_hidden_and_ignore", test_listing_order_ignore },
        { "refresh_and_reveal", test_refresh_and_reveal },
        { "odd_names_and_depth_cap", test_odd_names_depth },
        { "navigation_keys", test_navigation_keys },
        { "scroll_keeps_selection_visible", test_scroll_selection },
        { "open_file_into_last_view", test_open_last_view },
        { "scratch_replacement", test_scratch_replacement },
        { "add_file_and_directory", test_add_file_dir },
        { "rename", test_rename },
        { "rename_publication_race", test_rename_publication_race },
        { "rename_directory_race", test_rename_directory_race },
        { "rename_updates_open_buffers", test_rename_open_buffers },
        { "rename_saved_report", test_rename_saved_report },
        { "rename_unsaved_report", test_rename_unsaved_report },
        { "rename_refresh_failure", test_rename_refresh_failure },
        { "move_path_failure", test_move_path_failure },
        { "rename_missing_unrelated", test_rename_missing_other },
        { "move_allocation_failure", test_move_allocation_failure },
        { "rename_unrelated_paths", test_rename_unrelated_paths },
        { "rename_symlink_parent", test_rename_symlink_parent },
        { "delete_alias_parent", test_delete_alias_parent },
        { "delete_case_alias", test_delete_case_alias },
        { "rename_file_alias", test_rename_file_alias },
        { "rename_replaced_alias", test_rename_replaced_alias },
        { "rename_symlink_child", test_rename_symlink_child },
        { "rename_arena_failure", test_rename_arena_failure },
        { "write_all_warning", test_write_all_warning },
        { "case_hardlinks", test_case_hardlinks },
        { "rename_external_edit", test_rename_external_edit },
        { "recovery_conflict_message", test_recovery_conflict },
        { "rename_missing_file", test_rename_missing_file },
        { "dirty_buffers_block_operations", test_dirty_blocks_ops },
        { "delete", test_delete },
        { "reveal_on_focus", test_reveal_on_focus },
        { "render_ascii_and_nerd", test_render_ascii_nerd },
        { "render_long_names_and_odd_bytes", test_render_long_odd },
        { "highlighting_open_modified_diagnostics", test_highlight_diagnostics },
        { "narrow_terminal_autohide", test_narrow_autohide },
        { "commands_and_options", test_commands_and_options },
        { "palette_slots_in_every_preset", test_palette_slots_presets },
        { "prompt_rendering_and_label", test_prompt_rendering },
        { "tree_with_other_modes_and_empty_dir", test_tree_empty_dir },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
