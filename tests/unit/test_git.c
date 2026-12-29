/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-29
 */
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "git/gitdiff.h"
#include "gitsigns.h"
#include "lsp/diag.h"
#include "lsp_test_internal.h"
#include "term/layout.h"
#include "test_harness.h"
#include "ui/theme.h"
#include "ui/ui_options.h"
#include "workspace_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

constexpr u64 PARSE_ARENA = 1U << 20;
constexpr u64 SERVICE_GUARD_NS = 10ULL * 1000000000ULL;

/**
 * parse diff text into an arena-backed hunk list and fail the test on any error.
 *
 * @param arena arena allocator backing the returned hunk list
 * @param text null-terminated unified diff text
 * @return parsed hunk list
 */
static GitHunkList* parse(Arena* arena, const char* text) {
    GitHunkList* list = nullptr;
    TEST_ASSERT(
        git_diff_parse(allocator_from_arena(arena), slice_from_cstr(text), &list) == STATUS_OK
    );
    return list;
}

/**
 * assert that one parsed hunk matches its expected start line, count, and kind.
 *
 * @param list parsed hunk list
 * @param hunk_index zero-based index into list
 * @param start expected one-based start line
 * @param count expected line count
 * @param kind expected hunk kind
 */
static void expect_hunk(
    const GitHunkList* list,
    u32 hunk_index,
    u32 start,
    u32 count,
    GitHunkKind kind
) {
    TEST_ASSERT(hunk_index < git_hunk_list_count(list));
    GitHunk hunk = git_hunk_list_at(list, hunk_index);
    TEST_ASSERT(hunk.start_line == start);
    TEST_ASSERT(hunk.line_count == count);
    TEST_ASSERT(hunk.kind == kind);
}

/**
 * verify that pure insertions are reported as added regions at the new line numbers.
 */
static void test_parse_added(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -5,0 +6,2 @@\n+a\n+b\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 6, 2, GIT_HUNK_ADDED);
    git_hunk_list_destroy(list);
    list = parse(arena, "@@ -0,0 +1 @@\n+only\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 1, 1, GIT_HUNK_ADDED);
    git_hunk_list_destroy(list);
    arena_destroy(arena);
}

/**
 * verify that pure deletions are reported with a zero count and the line they sit on.
 */
static void test_parse_removed(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -5,2 +4,0 @@\n-x\n-y\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 4, 0, GIT_HUNK_REMOVED);
    list = parse(arena, "@@ -1,3 +0,0 @@\n-x\n-y\n-z\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 1, 0, GIT_HUNK_REMOVED);
    list = parse(arena, "@@ -7 +6,0 @@\n-x\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 6, 0, GIT_HUNK_REMOVED);
    arena_destroy(arena);
}

/**
 * verify that replaced lines are reported as modified regions with or without counts.
 */
static void test_parse_modified(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -3 +3 @@\n-old\n+new\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 3, 1, GIT_HUNK_MODIFIED);
    list = parse(arena, "@@ -2,3 +2,2 @@ fn main()\n-a\n-b\n-c\n+d\n+e\n");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 2, 2, GIT_HUNK_MODIFIED);
    arena_destroy(arena);
}

/**
 * verify that a realistic diff with file headers and several regions yields them in order.
 */
static void test_parse_full_output(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(
        arena, "diff --git a/f.c b/f.c\n"
               "index 83db48f..bf2a1c3 100644\n"
               "--- a/f.c\n"
               "+++ b/f.c\n"
               "@@ -2,0 +3,2 @@ int main(void) {\n"
               "+  one();\n"
               "+  two();\n"
               "@@ -10 +12 @@\n"
               "-  old();\n"
               "+  new();\n"
               "@@ -20,3 +22,0 @@ tail\n"
               "-  gone();\n"
               "-  gone();\n"
               "-  gone();\n"
    );
    TEST_ASSERT(git_hunk_list_count(list) == 3);
    expect_hunk(list, 0, 3, 2, GIT_HUNK_ADDED);
    expect_hunk(list, 1, 12, 1, GIT_HUNK_MODIFIED);
    expect_hunk(list, 2, 22, 0, GIT_HUNK_REMOVED);
    arena_destroy(arena);
}

/**
 * verify that no-newline marker lines record per-side flags without disturbing parsing.
 */
static void test_parse_no_newline(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(
        arena, "@@ -1 +1 @@\n"
               "-a\n"
               "\\ No newline at end of file\n"
               "+b\n"
               "\\ No newline at end of file"
    );
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    expect_hunk(list, 0, 1, 1, GIT_HUNK_MODIFIED);
    GitHunk both = git_hunk_list_at(list, 0);
    TEST_ASSERT(both.old_no_nl);
    TEST_ASSERT(both.new_no_nl);

    list = parse(
        arena, "@@ -1 +1 @@\n"
               "-a\n"
               "\\ No newline at end of file\n"
               "+a\n"
    );
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    GitHunk old_only = git_hunk_list_at(list, 0);
    TEST_ASSERT(old_only.old_no_nl);
    TEST_ASSERT(!old_only.new_no_nl);

    list = parse(
        arena, "@@ -1,0 +2 @@\n"
               "+b\n"
               "\\ No newline at end of file\n"
    );
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    GitHunk new_only = git_hunk_list_at(list, 0);
    TEST_ASSERT(!new_only.old_no_nl);
    TEST_ASSERT(new_only.new_no_nl);

    list = parse(arena, "@@ -1 +1 @@");
    TEST_ASSERT(git_hunk_list_count(list) == 1);
    GitHunk neither = git_hunk_list_at(list, 0);
    TEST_ASSERT(!neither.old_no_nl);
    TEST_ASSERT(!neither.new_no_nl);
    arena_destroy(arena);
}

/**
 * verify that malformed, empty, overflowing, and binary input yield an empty hunk list.
 */
static void test_parse_garbage(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    const char* const bad_inputs[] = {
        "",
        "\n\n\n",
        "fatal: not a git repository (or any of the parent directories): .git\n",
        "@@",
        "@@ -",
        "@@ -1,2 +",
        "@@ -a,b +c,d @@\n",
        "@@ -1,0 +1,0 @@\n",
        "@@ -99999999999 +1 @@\n",
        "@@ -1,2 +99999999999,1 @@\n",
        "@@ -1,2 +0,1 @@\n",
        "@@@ -1,2 -1,2 +1,3 @@@\n",
        " @@ -1 +1 @@\n",
        "@@ -1 +1\n",
    };
    for (u32 index = 0; index < sizeof(bad_inputs) / sizeof(bad_inputs[0]); index += 1U) {
        GitHunkList* list = parse(arena, bad_inputs[index]);
        TEST_ASSERT(git_hunk_list_count(list) == 0);
    }
    u8 noise[512];
    for (u32 index = 0; index < sizeof(noise); index += 1U) {
        noise[index] = static_cast(u8, (index * 131U + 17U) % 251U);
    }
    GitHunkList* list = nullptr;
    TEST_ASSERT(
        git_diff_parse(allocator_from_arena(arena), slice_from_parts(noise, sizeof(noise)), &list)
        == STATUS_OK
    );
    TEST_ASSERT(git_hunk_list_count(list) == 0);
    arena_destroy(arena);
}

/**
 * verify that out-of-order headers are dropped and the list stops at GIT_HUNK_MAX.
 */
static void test_parse_order_bounds(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -9 +9 @@\n@@ -2 +2 @@\n@@ -20 +20 @@\n");
    TEST_ASSERT(git_hunk_list_count(list) == 2);
    expect_hunk(list, 0, 9, 1, GIT_HUNK_MODIFIED);
    expect_hunk(list, 1, 20, 1, GIT_HUNK_MODIFIED);

    u64 headers = static_cast(u64, GIT_HUNK_MAX) + 100U;
    ByteBuffer* big = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &big) == STATUS_OK);
    for (u64 index = 0; index < headers; index += 1U) {
        char line[64];
        test_fmt(line, sizeof(line), "@@ -%" PRIu64 " +%" PRIu64 " @@\n", index + 1U, index + 1U);
        TEST_ASSERT(byte_buffer_append(big, slice_from_cstr(line)) == STATUS_OK);
    }
    TEST_ASSERT(git_diff_parse(test_allocator(), byte_buffer_slice(big), &list) == STATUS_OK);
    TEST_ASSERT(git_hunk_list_count(list) == GIT_HUNK_MAX);
    expect_hunk(list, GIT_HUNK_MAX - 1U, GIT_HUNK_MAX, 1, GIT_HUNK_MODIFIED);
    git_hunk_list_destroy(list);
    byte_buffer_destroy(big);
    arena_destroy(arena);
}

/**
 * verify next and previous hunk lookups and null safety at list boundaries.
 */
static void test_hunk_neighbors(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -2 +2 @@\n@@ -5 +5,0 @@\n@@ -9,0 +10 @@\n");
    u32 count = git_hunk_list_count(list);
    TEST_ASSERT(count == 3);
    TEST_ASSERT(git_hunk_next(list, 1) == 0);
    TEST_ASSERT(git_hunk_next(list, 2) == 1);
    TEST_ASSERT(git_hunk_next(list, 9) == 2);
    TEST_ASSERT(git_hunk_next(list, 10) == count);
    TEST_ASSERT(git_hunk_prev(list, 2) == count);
    TEST_ASSERT(git_hunk_prev(list, 3) == 0);
    TEST_ASSERT(git_hunk_prev(list, 6) == 1);
    TEST_ASSERT(git_hunk_prev(list, 100) == 2);
    TEST_ASSERT(git_hunk_list_count(nullptr) == 0);
    TEST_ASSERT(git_hunk_next(nullptr, 1) == 0);
    TEST_ASSERT(git_hunk_prev(nullptr, 1) == 0);
    git_hunk_list_destroy(nullptr);
    arena_destroy(arena);
}

/**
 * install parsed hunks directly into the focused buffer slot.
 *
 * @param fixture active editor test fixture
 * @param diff null-terminated unified diff text
 */
static void set_hunks(Fx* fixture, const char* diff) {
    GitSignSlot* signs = &fx_slot(fixture)->signs;
    git_hunk_list_destroy(signs->hunks);
    signs->hunks = nullptr;
    TEST_ASSERT(
        git_diff_parse(test_allocator(), slice_from_cstr(diff), &signs->hunks) == STATUS_OK
    );
    signs->count = git_hunk_list_count(signs->hunks);
}

/**
 * configure the fixture with line numbers enabled and no extra tabline chrome.
 *
 * @param fixture active editor test fixture
 */
static void sign_look(Fx* fixture) {
    fixture->ws->options.ui = ui_options_default();
    fixture->ws->options.ui.powerline = false;
    fixture->ws->options.ui.tabline = TABLINE_NEVER;
    theme_reset_default(fixture->ws->theme);
    ws_relayout(fixture->ws);
    fx_view(fixture)->cfg.show_line_numbers = true;
}

/**
 * return the screen column where gutter git signs are drawn.
 *
 * @param fixture active editor test fixture
 * @return zero-based screen column index
 */
static u16 sign_col(const Fx* fixture) {
    u16 gutter = layout_gutter_width(
        fx_buf_c(fixture), &fx_view_c(fixture)->cfg, fx_view_c(fixture)->rect.w
    );
    TEST_ASSERT(gutter > 0);
    return static_cast(u16, fx_view_c(fixture)->rect.x + gutter - 1U);
}

/**
 * return the screen row corresponding to a zero-based buffer line when unscrolled.
 *
 * @param fixture active editor test fixture
 * @param line zero-based buffer line number
 * @return zero-based screen row index
 */
static u16 text_row(const Fx* fixture, u16 line) {
    return static_cast(u16, fx_view_c(fixture)->rect.y + line);
}

/**
 * report whether the cell at row and column uses expected_fg as its foreground color.
 *
 * @param fixture active editor test fixture
 * @param row zero-based screen row
 * @param column zero-based screen column
 * @param expected_fg expected foreground color
 * @return true when colors match
 */
static bool sign_fg_is(const Fx* fixture, u16 row, u16 column, CellColor expected_fg) {
    return color_eq(cell_grid_at(fixture->grid, row, column)->fg, expected_fg);
}

static const char* const SIX_LINES = "a\nb\nc\nd\ne\nf";
static const char* const SAMPLE_HUNKS = "@@ -0,0 +1,1 @@\n@@ -3,2 +3,2 @@\n@@ -6,1 +6,0 @@\n";

/**
 * verify that each hunk kind draws its glyph in its theme color on the expected lines.
 */
static void test_render_signs_colors(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, SIX_LINES);
    sign_look(&fixture);
    set_hunks(&fixture, SAMPLE_HUNKS);
    fx_render(&fixture);
    u16 column = sign_col(&fixture);
    const Theme* theme = fixture.ws->theme;
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 0), column, "+"));
    TEST_ASSERT(sign_fg_is(
        &fixture, text_row(&fixture, 0), column, theme_role_color(theme, THEME_ROLE_GIT_ADD)
    ));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 1), column, " "));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 2), column, "~"));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 3), column, "~"));
    TEST_ASSERT(sign_fg_is(
        &fixture, text_row(&fixture, 3), column, theme_role_color(theme, THEME_ROLE_GIT_CHANGE)
    ));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 4), column, " "));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 5), column, "_"));
    TEST_ASSERT(sign_fg_is(
        &fixture, text_row(&fixture, 5), column, theme_role_color(theme, THEME_ROLE_GIT_DELETE)
    ));
    fx_destroy(&fixture);
}

/**
 * verify that toggling git_signs off hides gutter marks and toggling it on restores them.
 */
static void test_render_signs_hidden(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, SIX_LINES);
    sign_look(&fixture);
    set_hunks(&fixture, SAMPLE_HUNKS);
    keys(&fixture, ":set nogit_signs<CR>");
    TEST_ASSERT(!fixture.ws->options.ui.git_signs);
    fx_render(&fixture);
    u16 column = sign_col(&fixture);
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 0), column, " "));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 2), column, " "));
    keys(&fixture, ":set git_signs<CR>");
    TEST_ASSERT(fixture.ws->options.ui.git_signs);
    fx_render(&fixture);
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 0), column, "+"));
    fx_destroy(&fixture);
}

/**
 * verify that diagnostics override git signs on shared lines while other signs remain visible.
 */
static void test_render_diagnostics_win(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, SIX_LINES);
    sign_look(&fixture);
    set_hunks(&fixture, SAMPLE_HUNKS);
    LspDiagSet* diags = lsp_doc_diags_mut(fx_slot(&fixture)->lsp);
    ByteSlice msg = slice_from_cstr("careful");
    TEST_ASSERT(lsp_diags_push(diags, 4, 5, LSP_SEV_WARNING, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_push(diags, 10, 11, LSP_SEV_ERROR, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(&fixture);
    u16 column = sign_col(&fixture);
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 0), column, "+"));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 2), column, "W"));
    TEST_ASSERT(sign_fg_is(
        &fixture, text_row(&fixture, 2), column,
        theme_role_color(fixture.ws->theme, THEME_ROLE_DIAG_WARNING)
    ));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 3), column, "~"));
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 5), column, "E"));
    fx_destroy(&fixture);
}

/**
 * return the one-based line number of the primary cursor.
 *
 * @param fixture active editor test fixture
 * @return one-based line index
 */
static u64 cursor_line(const Fx* fixture) {
    u64 line = 0;
    u64 start = 0;
    u64 head = sel_set_primary(fx_view_c(fixture)->sel).head;
    TEST_ASSERT(buffer_line_at(fx_buf_c(fixture), head, &line, &start) == STATUS_OK);
    return line + 1U;
}

/**
 * verify next and previous hunk navigation keys clamp at ends and record jump-list entries.
 */
static void test_hunk_navigation(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, SIX_LINES);
    sign_look(&fixture);
    keys(&fixture, "]g");
    TEST_ASSERT(cursor_line(&fixture) == 1);
    set_hunks(&fixture, SAMPLE_HUNKS);
    keys(&fixture, "]g");
    TEST_ASSERT(cursor_line(&fixture) == 3);
    keys(&fixture, "]g");
    TEST_ASSERT(cursor_line(&fixture) == 6);
    keys(&fixture, "]g");
    TEST_ASSERT(cursor_line(&fixture) == 6);
    keys(&fixture, "[g");
    TEST_ASSERT(cursor_line(&fixture) == 3);
    keys(&fixture, "j[g");
    TEST_ASSERT(cursor_line(&fixture) == 3);
    keys(&fixture, "[g");
    TEST_ASSERT(cursor_line(&fixture) == 1);
    keys(&fixture, "[g");
    TEST_ASSERT(cursor_line(&fixture) == 1);
    keys(&fixture, "<C-o>");
    TEST_ASSERT(cursor_line(&fixture) == 3);
    fx_destroy(&fixture);
}

typedef struct {
    char dir[128];
} TmpDir;

/**
 * create a fresh temporary directory for git service tests.
 *
 * @param temp output struct receiving the created directory path
 */
static void tmp_make(TmpDir* temp) {
    test_fmt(temp->dir, sizeof(temp->dir), "/tmp/novus-git-XXXXXX");
    TEST_ASSERT(mkdtemp(temp->dir) != nullptr);
}

/**
 * remove a temporary directory and everything inside it.
 *
 * @param temp temporary directory handle to delete
 */
static void tmp_remove(const TmpDir* temp) {
    char command[300];
    test_fmt(command, sizeof(command), "rm -rf '%s'", temp->dir);
    TEST_ASSERT(system(command) == 0);
}

/**
 * report whether git is installed so repository integration tests can skip cleanly.
 *
 * @return true when git --version exits zero
 */
static bool git_available(void) {
    return system("git --version >/dev/null 2>&1") == 0;
}

/**
 * poll gsigns_service until the focused buffer refresh settles within the timeout guard.
 *
 * @param fixture active editor test fixture
 */
static void settle(Fx* fixture) {
    u64 begin = fs_monotonic_ns();
    for (;;) {
        u64 now = fs_monotonic_ns();
        TEST_ASSERT(now - begin < SERVICE_GUARD_NS);
        bool changed = false;
        arena_reset(fixture->frame);
        TEST_ASSERT(gsigns_service(fixture->ws, fixture->frame, now, &changed) == STATUS_OK);
        if (!gsigns_has_active(fixture->ws) && !fx_slot(fixture)->signs.stale) {
            return;
        }
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 5L * 1000000L };
        nanosleep(&nap, nullptr);
    }
}

/**
 * verify that a real repository produces expected hunks, save marks stale, and untracked files stay
 * empty.
 */
static void test_service_real_repo(void) {
    if (!git_available()) {
        return;
    }
    TmpDir temp = { 0 };
    tmp_make(&temp);
    char command[1024];
    test_fmt(
        command, sizeof(command),
        "cd '%s' && git init -q . && printf 'one\\ntwo\\nthree\\nfour\\nfive\\n' > f.txt && "
        "git add f.txt && git -c user.name=t -c user.email=t@t -c commit.gpgsign=false "
        "commit -q -m init && printf 'one\\nTWO\\nthree\\nfive\\nsix\\n' > f.txt && "
        "printf 'x\\n' > loose.txt",
        temp.dir
    );
    TEST_ASSERT(system(command) == 0);

    Fx fixture = { 0 };
    fx_init(&fixture, "");
    sign_look(&fixture);
    test_fmt(command, sizeof(command), ":e %s/f.txt<CR>", temp.dir);
    keys(&fixture, command);
    TEST_ASSERT(fx_slot(&fixture)->signs.stale);
    settle(&fixture);
    const GitHunkList* list = gsign_slot_list(&fx_slot(&fixture)->signs);
    TEST_ASSERT(git_hunk_list_count(list) == 3);
    expect_hunk(list, 0, 2, 1, GIT_HUNK_MODIFIED);
    expect_hunk(list, 1, 3, 0, GIT_HUNK_REMOVED);
    GitHunkKind last_kind = git_hunk_list_at(list, 2).kind;
    TEST_ASSERT(last_kind == GIT_HUNK_ADDED || last_kind == GIT_HUNK_MODIFIED);

    fx_render(&fixture);
    u16 column = sign_col(&fixture);
    TEST_ASSERT(fx_cell_is(&fixture, text_row(&fixture, 1), column, "~"));

    keys(&fixture, "ix<Esc>:w<CR>");
    TEST_ASSERT(fx_slot(&fixture)->signs.stale);
    settle(&fixture);

    test_fmt(command, sizeof(command), ":e %s/loose.txt<CR>", temp.dir);
    keys(&fixture, command);
    settle(&fixture);
    TEST_ASSERT(fx_slot(&fixture)->signs.count == 0);
    fx_destroy(&fixture);
    tmp_remove(&temp);
}

/**
 * create a temporary repository with a committed five-line file.
 *
 * @param temp output struct receiving the created directory path
 * @param command scratch command buffer formatted and executed
 * @param capacity capacity of command in bytes
 */
static void git_repo_make(TmpDir* temp, char* command, usize capacity) {
    tmp_make(temp);
    test_fmt(
        command, capacity,
        "cd '%s' && git init -q . && printf 'one\\ntwo\\nthree\\nfour\\nfive\\n' > f.txt && "
        "git add f.txt && git -c user.name=t -c user.email=t@t -c commit.gpgsign=false "
        "commit -q -m init",
        temp->dir
    );
    TEST_ASSERT(system(command) == 0);
}

/**
 * execute a shell operation inside the temporary repository and assert zero exit status.
 *
 * @param temp temporary repository handle
 * @param command scratch command buffer
 * @param capacity capacity of command in bytes
 * @param operation shell command fragment to run inside temp
 */
static void git_repo_run(TmpDir* temp, char* command, usize capacity, const char* operation) {
    test_fmt(command, capacity, "cd '%s' && %s", temp->dir, operation);
    TEST_ASSERT(system(command) == 0);
}

/**
 * open f.txt from temp in a fresh editor fixture and wait for its first sign refresh.
 *
 * @param editor fixture initialized by this call
 * @param temp temporary repository handle
 * @param command scratch command buffer
 * @param capacity capacity of command in bytes
 */
static void git_file_open(Fx* editor, const TmpDir* temp, char* command, usize capacity) {
    fx_init(editor, "");
    sign_look(editor);
    test_fmt(command, capacity, ":e %s/f.txt<CR>", temp->dir);
    keys(editor, command);
    settle(editor);
}

/**
 * verify that invalid git_sign_baseline option values report an error and preserve the default.
 */
static void test_baseline_invalid(void) {
    Fx editor = { 0 };
    fx_init(&editor, "");
    sign_look(&editor);
    TEST_ASSERT(editor.ws->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_INDEX);
    keys(&editor, ":set git_sign_baseline unsupported<CR>");
    TEST_ASSERT(editor.ws->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_INDEX);
    TEST_ASSERT(editor.ws->msg_log->message_is_error);
    keys(&editor, ":set git_sign_baseline<CR>");
    TEST_ASSERT(editor.ws->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_INDEX);
    TEST_ASSERT(editor.ws->msg_log->message_is_error);
    fx_destroy(&editor);
}

/**
 * verify default, staged, unstaged, and mixed comparisons against index and head baselines.
 */
static void test_baseline_compare(void) {
    if (!git_available()) {
        return;
    }
    TmpDir temp = { 0 };
    char command[1024];
    git_repo_make(&temp, command, sizeof(command));
    Fx editor = { 0 };
    git_file_open(&editor, &temp, command, sizeof(command));
    TEST_ASSERT(editor.ws->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_INDEX);
    TEST_ASSERT(fx_slot(&editor)->signs.count == 0);

    git_repo_run(
        &temp, command, sizeof(command), "printf 'one\\nTWO\\nthree\\nfour\\nfive\\n' > f.txt"
    );
    keys(&editor, ":set git_sign_baseline head<CR>");
    TEST_ASSERT(editor.ws->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_HEAD);
    settle(&editor);
    const GitHunkList* hunks = gsign_slot_list(&fx_slot(&editor)->signs);
    TEST_ASSERT(git_hunk_list_count(hunks) == 1);
    expect_hunk(hunks, 0, 2, 1, GIT_HUNK_MODIFIED);

    git_repo_run(&temp, command, sizeof(command), "git add f.txt");
    keys(&editor, ":set git_sign_baseline index<CR>");
    settle(&editor);
    TEST_ASSERT(fx_slot(&editor)->signs.count == 0);
    keys(&editor, ":set git_sign_baseline head<CR>");
    settle(&editor);
    hunks = gsign_slot_list(&fx_slot(&editor)->signs);
    TEST_ASSERT(git_hunk_list_count(hunks) == 1);
    expect_hunk(hunks, 0, 2, 1, GIT_HUNK_MODIFIED);

    git_repo_run(
        &temp, command, sizeof(command), "printf 'one\\nTWO\\nTHREE\\nfour\\nfive\\n' > f.txt"
    );
    keys(&editor, ":set git_sign_baseline index<CR>");
    settle(&editor);
    hunks = gsign_slot_list(&fx_slot(&editor)->signs);
    TEST_ASSERT(git_hunk_list_count(hunks) == 1);
    expect_hunk(hunks, 0, 3, 1, GIT_HUNK_MODIFIED);
    keys(&editor, ":set git_sign_baseline head<CR>");
    settle(&editor);
    hunks = gsign_slot_list(&fx_slot(&editor)->signs);
    TEST_ASSERT(git_hunk_list_count(hunks) == 1);
    expect_hunk(hunks, 0, 2, 2, GIT_HUNK_MODIFIED);

    fx_destroy(&editor);
    tmp_remove(&temp);
}

/**
 * verify that changing baseline cancels an in-flight refresh and subsequent refreshes settle.
 */
static void test_baseline_refresh(void) {
    if (!git_available()) {
        return;
    }
    TmpDir temp = { 0 };
    char command[1024];
    git_repo_make(&temp, command, sizeof(command));
    Fx editor = { 0 };
    git_file_open(&editor, &temp, command, sizeof(command));
    git_repo_run(
        &temp, command, sizeof(command), "printf 'one\\nTWO\\nTHREE\\nfour\\nfive\\n' > f.txt"
    );
    gsign_slot_mark_stale(&fx_slot(&editor)->signs);
    u64 service_ns = fs_monotonic_ns();
    bool changed = false;
    TEST_ASSERT(gsigns_service(editor.ws, editor.frame, service_ns, &changed) == STATUS_OK);
    struct timespec debounce = { .tv_sec = 0, .tv_nsec = 200L * 1000000L };
    nanosleep(&debounce, nullptr);
    service_ns = fs_monotonic_ns();
    TEST_ASSERT(gsigns_service(editor.ws, editor.frame, service_ns, &changed) == STATUS_OK);
    TEST_ASSERT(gsigns_has_active(editor.ws));
    keys(&editor, ":set git_sign_baseline head<CR>");
    service_ns = fs_monotonic_ns();
    TEST_ASSERT(gsigns_service(editor.ws, editor.frame, service_ns, &changed) == STATUS_OK);
    TEST_ASSERT(!gsigns_has_active(editor.ws));
    TEST_ASSERT(fx_slot(&editor)->signs.count == 0);
    settle(&editor);
    const GitHunkList* hunks = gsign_slot_list(&fx_slot(&editor)->signs);
    TEST_ASSERT(git_hunk_list_count(hunks) == 1);
    expect_hunk(hunks, 0, 2, 2, GIT_HUNK_MODIFIED);

    gsign_slot_mark_stale(&fx_slot(&editor)->signs);
    settle(&editor);
    hunks = gsign_slot_list(&fx_slot(&editor)->signs);
    TEST_ASSERT(git_hunk_list_count(hunks) == 1);
    expect_hunk(hunks, 0, 2, 2, GIT_HUNK_MODIFIED);
    fx_destroy(&editor);
    tmp_remove(&temp);
}

/**
 * verify that head baseline shows no signs or errors for a repository without any commit.
 */
static void test_baseline_no_head(void) {
    if (!git_available()) {
        return;
    }
    TmpDir temp = { 0 };
    tmp_make(&temp);
    char command[1024];
    test_fmt(
        command, sizeof(command), "cd '%s' && git init -q . && printf 'uncommitted\\n' > f.txt",
        temp.dir
    );
    TEST_ASSERT(system(command) == 0);
    Fx editor = { 0 };
    fx_init(&editor, "");
    sign_look(&editor);
    test_fmt(command, sizeof(command), ":e %s/f.txt<CR>", temp.dir);
    keys(&editor, command);
    keys(&editor, ":set git_sign_baseline head<CR>");
    settle(&editor);
    TEST_ASSERT(fx_slot(&editor)->signs.count == 0);
    TEST_ASSERT(!editor.ws->msg_log->message_is_error);
    fx_destroy(&editor);
    tmp_remove(&temp);
}

/**
 * verify that a file outside any repository yields no signs and no error message.
 */
static void test_service_outside_repo(void) {
    TmpDir temp = { 0 };
    tmp_make(&temp);
    char command[512];
    test_fmt(command, sizeof(command), "printf 'a\\nb\\n' > '%s/plain.txt'", temp.dir);
    TEST_ASSERT(system(command) == 0);
    Fx fixture = { 0 };
    fx_init(&fixture, "");
    sign_look(&fixture);
    test_fmt(command, sizeof(command), ":e %s/plain.txt<CR>", temp.dir);
    keys(&fixture, command);
    settle(&fixture);
    TEST_ASSERT(fx_slot(&fixture)->signs.count == 0);
    TEST_ASSERT(!fixture.ws->msg_log->message_is_error);
    fx_render(&fixture);
    fx_destroy(&fixture);
    tmp_remove(&temp);
}

/**
 * verify that disabling git_signs requests no wakeups and starts no background refresh.
 */
static void test_service_idle_off(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "a\n");
    fixture.ws->options.ui.git_signs = false;
    bool changed = false;
    TEST_ASSERT(gsigns_poll_timeout_ms(fixture.ws, FX_SECOND_NS) == -1);
    TEST_ASSERT(gsigns_service(fixture.ws, fixture.frame, FX_SECOND_NS, &changed) == STATUS_OK);
    TEST_ASSERT(!changed && !gsigns_has_active(fixture.ws));
    fixture.ws->options.ui.git_signs = true;
    TEST_ASSERT(gsigns_poll_timeout_ms(fixture.ws, FX_SECOND_NS) == 0);
    fx_destroy(&fixture);
}

/**
 * run all git diff and git sign unit and integration tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "parse_added", test_parse_added },
        { "parse_removed", test_parse_removed },
        { "parse_modified", test_parse_modified },
        { "parse_multiple_hunks_full_output", test_parse_full_output },
        { "parse_no_newline_markers", test_parse_no_newline },
        { "parse_garbage", test_parse_garbage },
        { "parse_keeps_order_and_bounds", test_parse_order_bounds },
        { "hunk_neighbors", test_hunk_neighbors },
        { "render_signs_and_colors", test_render_signs_colors },
        { "render_option_off_hides_signs", test_render_signs_hidden },
        { "render_diagnostics_win", test_render_diagnostics_win },
        { "hunk_navigation", test_hunk_navigation },
        { "service_reads_real_repository", test_service_real_repo },
        { "service_baseline_invalid_options", test_baseline_invalid },
        { "service_baseline_comparisons", test_baseline_compare },
        { "service_baseline_refresh", test_baseline_refresh },
        { "service_baseline_without_head", test_baseline_no_head },
        { "service_quiet_outside_repository", test_service_outside_repo },
        { "service_idle_when_option_off", test_service_idle_off },
    };
    test_run_parallel(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])), 4U);
    return 0;
}
