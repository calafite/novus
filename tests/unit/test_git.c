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
#include "gitsigns.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "git/gitdiff.h"
#include "lsp/diag.h"
#include "lsp_test_internal.h"
#include "term/layout.h"
#include "ui/ui_options.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

constexpr uint64_t PARSE_ARENA = 1U << 20;
constexpr uint64_t SERVICE_GUARD_NS = 10ULL * 1000000000ULL;

/* parses diff text and fails the test on any error. */
static GitHunkList* parse(Arena* arena, const char* text) {
    GitHunkList* list = nullptr;
    TEST_ASSERT(
        git_diff_parse(allocator_from_arena(arena), slice_from_cstr(text), &list) == STATUS_OK
    );
    return list;
}

/* checks one parsed region against its expected start, line count and kind. */
static void expect_hunk(
    const GitHunkList* list,
    uint32_t idx,
    uint32_t start,
    uint32_t count,
    GitHunkKind kind
) {
    TEST_ASSERT(idx < git_hunk_list_count(list));
    GitHunk hunk = git_hunk_list_at(list, idx);
    TEST_ASSERT(hunk.start_line == start);
    TEST_ASSERT(hunk.line_count == count);
    TEST_ASSERT(hunk.kind == kind);
}

/* pure insertions are reported as added regions at the new line numbers. */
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

/* pure deletions are reported with a zero count and the line they sit on. */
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

/* replaced lines are reported as modified regions, with or without explicit counts. */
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

/* a realistic diff with file headers and several regions yields them all in order. */
static void test_parse_multiple_hunks_full_output(void) {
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

/* the no-newline marker lines record per-side flags and do not disturb parsing. */
static void test_parse_no_newline_markers(void) {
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

/* malformed, empty, overflowing and binary input all give an empty list without failing. */
static void test_parse_garbage(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    const char* const BAD[] = {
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
    for (uint32_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i += 1U) {
        GitHunkList* list = parse(arena, BAD[i]);
        TEST_ASSERT(git_hunk_list_count(list) == 0);
    }
    uint8_t noise[512];
    for (uint32_t i = 0; i < sizeof(noise); i += 1U) {
        noise[i] = (uint8_t)((i * 131U + 17U) % 251U);
    }
    GitHunkList* list = nullptr;
    TEST_ASSERT(
        git_diff_parse(allocator_from_arena(arena), slice_from_parts(noise, sizeof(noise)), &list)
        == STATUS_OK
    );
    TEST_ASSERT(git_hunk_list_count(list) == 0);
    arena_destroy(arena);
}

/* out-of-order headers are dropped and the list never grows past the fixed maximum. */
static void test_parse_keeps_order_and_bounds(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -9 +9 @@\n@@ -2 +2 @@\n@@ -20 +20 @@\n");
    TEST_ASSERT(git_hunk_list_count(list) == 2);
    expect_hunk(list, 0, 9, 1, GIT_HUNK_MODIFIED);
    expect_hunk(list, 1, 20, 1, GIT_HUNK_MODIFIED);

    uint64_t headers = (uint64_t)GIT_HUNK_MAX + 100U;
    ByteBuffer* big = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &big) == STATUS_OK);
    for (uint64_t i = 0; i < headers; i += 1U) {
        char line[64];
        test_fmt(line, sizeof(line), "@@ -%" PRIu64 " +%" PRIu64 " @@\n", i + 1U, i + 1U);
        TEST_ASSERT(byte_buffer_append(big, slice_from_cstr(line)) == STATUS_OK);
    }
    TEST_ASSERT(git_diff_parse(allocator_heap(), byte_buffer_slice(big), &list) == STATUS_OK);
    TEST_ASSERT(git_hunk_list_count(list) == GIT_HUNK_MAX);
    expect_hunk(list, GIT_HUNK_MAX - 1U, GIT_HUNK_MAX, 1, GIT_HUNK_MODIFIED);
    git_hunk_list_destroy(list);
    byte_buffer_destroy(big);
    arena_destroy(arena);
}

/* the neighbor lookups find the right region on either side of a line, and none at the ends. */
static void test_hunk_neighbors(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(PARSE_ARENA, &arena) == STATUS_OK);
    GitHunkList* list = parse(arena, "@@ -2 +2 @@\n@@ -5 +5,0 @@\n@@ -9,0 +10 @@\n");
    uint32_t count = git_hunk_list_count(list);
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

/* installs regions straight into the focused buffer, as a finished refresh would. */
static void set_hunks(Fx* fx, const char* diff) {
    GitSignSlot* signs = &fx_slot(fx)->signs;
    git_hunk_list_destroy(signs->hunks);
    signs->hunks = nullptr;
    TEST_ASSERT(
        git_diff_parse(allocator_heap(), slice_from_cstr(diff), &signs->hunks) == STATUS_OK
    );
    signs->count = git_hunk_list_count(signs->hunks);
}

/* switches the fixture to the modern look with line numbers and no status furniture. */
static void sign_look(Fx* fx) {
    fx->ws->options.ui = ui_options_default();
    fx->ws->options.ui.powerline = false;
    fx->ws->options.ui.tabline = TABLINE_NEVER;
    theme_reset_default(fx->ws->theme);
    ws_relayout(fx->ws);
    fx_view(fx)->cfg.show_line_numbers = true;
}

/* returns the screen column where gutter marks are drawn. */
static uint16_t sign_col(const Fx* fx) {
    uint16_t gutter = layout_gutter_width(fx_buf_c(fx), &fx_view_c(fx)->cfg, fx_view_c(fx)->rect.w);
    TEST_ASSERT(gutter > 0);
    return (uint16_t)(fx_view_c(fx)->rect.x + gutter - 1U);
}

/* returns the screen row of a zero-based buffer line when nothing is scrolled. */
static uint16_t text_row(const Fx* fx, uint16_t line) {
    return (uint16_t)(fx_view_c(fx)->rect.y + line);
}

/* tells whether a cell is drawn in the given foreground color. */
static bool sign_fg_is(const Fx* fx, uint16_t row, uint16_t col, CellColor fg) {
    return color_eq(cell_grid_at(fx->grid, row, col)->fg, fg);
}

static const char* const SIX_LINES = "a\nb\nc\nd\ne\nf";
static const char* const SAMPLE_HUNKS = "@@ -0,0 +1,1 @@\n@@ -3,2 +3,2 @@\n@@ -6,1 +6,0 @@\n";

/* each kind of region draws its own glyph in its own theme color on the right lines. */
static void test_render_signs_and_colors(void) {
    Fx fx = { 0 };
    fx_init(&fx, SIX_LINES);
    sign_look(&fx);
    set_hunks(&fx, SAMPLE_HUNKS);
    fx_render(&fx);
    uint16_t col = sign_col(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 0), col, "+"));
    TEST_ASSERT(
        sign_fg_is(&fx, text_row(&fx, 0), col, theme_role_color(theme, THEME_ROLE_GIT_ADD))
    );
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 1), col, " "));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 2), col, "~"));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 3), col, "~"));
    TEST_ASSERT(
        sign_fg_is(&fx, text_row(&fx, 3), col, theme_role_color(theme, THEME_ROLE_GIT_CHANGE))
    );
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 4), col, " "));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 5), col, "_"));
    TEST_ASSERT(
        sign_fg_is(&fx, text_row(&fx, 5), col, theme_role_color(theme, THEME_ROLE_GIT_DELETE))
    );
    fx_destroy(&fx);
}

/* turning the option off hides the signs and turning it on brings them back. */
static void test_render_option_off_hides_signs(void) {
    Fx fx = { 0 };
    fx_init(&fx, SIX_LINES);
    sign_look(&fx);
    set_hunks(&fx, SAMPLE_HUNKS);
    keys(&fx, ":set nogit_signs<CR>");
    TEST_ASSERT(!fx.ws->options.ui.git_signs);
    fx_render(&fx);
    uint16_t col = sign_col(&fx);
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 0), col, " "));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 2), col, " "));
    keys(&fx, ":set git_signs<CR>");
    TEST_ASSERT(fx.ws->options.ui.git_signs);
    fx_render(&fx);
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 0), col, "+"));
    fx_destroy(&fx);
}

/* a diagnostic on a line wins the gutter over a git sign, and git signs fill the other lines. */
static void test_render_diagnostics_win(void) {
    Fx fx = { 0 };
    fx_init(&fx, SIX_LINES);
    sign_look(&fx);
    set_hunks(&fx, SAMPLE_HUNKS);
    LspDiagSet* diags = lsp_doc_diags_mut(fx_slot(&fx)->lsp);
    ByteSlice msg = slice_from_cstr("careful");
    TEST_ASSERT(lsp_diags_push(diags, 4, 5, LSP_SEV_WARNING, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_push(diags, 10, 11, LSP_SEV_ERROR, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(&fx);
    uint16_t col = sign_col(&fx);
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 0), col, "+"));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 2), col, "W"));
    TEST_ASSERT(sign_fg_is(
        &fx, text_row(&fx, 2), col, theme_role_color(fx.ws->theme, THEME_ROLE_DIAG_WARNING)
    ));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 3), col, "~"));
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 5), col, "E"));
    fx_destroy(&fx);
}

/* returns the 1-based line of the primary cursor. */
static uint64_t cursor_line(const Fx* fx) {
    uint64_t line = 0;
    uint64_t start = 0;
    uint64_t head = sel_set_primary(fx_view_c(fx)->sel).head;
    TEST_ASSERT(buffer_line_at(fx_buf_c(fx), head, &line, &start) == STATUS_OK);
    return line + 1U;
}

/* the next and previous region keys move between region starts, stop at the ends and use the jump
 * list. */
static void test_hunk_navigation(void) {
    Fx fx = { 0 };
    fx_init(&fx, SIX_LINES);
    sign_look(&fx);
    keys(&fx, "]g");
    TEST_ASSERT(cursor_line(&fx) == 1);
    set_hunks(&fx, SAMPLE_HUNKS);
    keys(&fx, "]g");
    TEST_ASSERT(cursor_line(&fx) == 3);
    keys(&fx, "]g");
    TEST_ASSERT(cursor_line(&fx) == 6);
    keys(&fx, "]g");
    TEST_ASSERT(cursor_line(&fx) == 6);
    keys(&fx, "[g");
    TEST_ASSERT(cursor_line(&fx) == 3);
    keys(&fx, "j[g");
    TEST_ASSERT(cursor_line(&fx) == 3);
    keys(&fx, "[g");
    TEST_ASSERT(cursor_line(&fx) == 1);
    keys(&fx, "[g");
    TEST_ASSERT(cursor_line(&fx) == 1);
    keys(&fx, "<C-o>");
    TEST_ASSERT(cursor_line(&fx) == 3);
    fx_destroy(&fx);
}

typedef struct {
    char dir[128];
} TmpDir;

/* creates a fresh temporary directory. */
static void tmp_make(TmpDir* t) {
    test_fmt(t->dir, sizeof(t->dir), "/tmp/novus-git-XXXXXX");
    TEST_ASSERT(mkdtemp(t->dir) != nullptr);
}

/* removes a temporary directory and everything in it. */
static void tmp_remove(const TmpDir* t) {
    char cmd[300];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/* tells whether a git program is installed, so repository tests can skip cleanly. */
static bool git_available(void) {
    return system("git --version >/dev/null 2>&1") == 0;
}

/* runs the service until the refresh of the focused buffer has settled, with a time guard. */
static void settle(Fx* fx) {
    uint64_t begin = fs_monotonic_ns();
    for (;;) {
        uint64_t now = fs_monotonic_ns();
        TEST_ASSERT(now - begin < SERVICE_GUARD_NS);
        bool changed = false;
        arena_reset(fx->frame);
        TEST_ASSERT(gsigns_service(fx->ws, fx->frame, now, &changed) == STATUS_OK);
        if (!gsigns_has_active(fx->ws) && !fx_slot(fx)->signs.stale) {
            return;
        }
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 5L * 1000000L };
        nanosleep(&nap, nullptr);
    }
}

/* a real repository gives the expected regions, a save asks for a refresh and an untracked file has
 * none. */
static void test_service_reads_real_repository(void) {
    if (!git_available()) {
        return;
    }
    TmpDir t = { 0 };
    tmp_make(&t);
    char cmd[1024];
    test_fmt(
        cmd, sizeof(cmd),
        "cd '%s' && git init -q . && printf 'one\\ntwo\\nthree\\nfour\\nfive\\n' > f.txt && "
        "git add f.txt && git -c user.name=t -c user.email=t@t -c commit.gpgsign=false "
        "commit -q -m init && printf 'one\\nTWO\\nthree\\nfive\\nsix\\n' > f.txt && "
        "printf 'x\\n' > loose.txt",
        t.dir
    );
    TEST_ASSERT(system(cmd) == 0);

    Fx fx = { 0 };
    fx_init(&fx, "");
    sign_look(&fx);
    test_fmt(cmd, sizeof(cmd), ":e %s/f.txt<CR>", t.dir);
    keys(&fx, cmd);
    TEST_ASSERT(fx_slot(&fx)->signs.stale);
    settle(&fx);
    const GitHunkList* list = gsign_slot_list(&fx_slot(&fx)->signs);
    TEST_ASSERT(git_hunk_list_count(list) == 3);
    expect_hunk(list, 0, 2, 1, GIT_HUNK_MODIFIED);
    expect_hunk(list, 1, 3, 0, GIT_HUNK_REMOVED);
    GitHunkKind last_kind = git_hunk_list_at(list, 2).kind;
    TEST_ASSERT(last_kind == GIT_HUNK_ADDED || last_kind == GIT_HUNK_MODIFIED);

    fx_render(&fx);
    uint16_t col = sign_col(&fx);
    TEST_ASSERT(fx_cell_is(&fx, text_row(&fx, 1), col, "~"));

    keys(&fx, "ix<Esc>:w<CR>");
    TEST_ASSERT(fx_slot(&fx)->signs.stale);
    settle(&fx);

    test_fmt(cmd, sizeof(cmd), ":e %s/loose.txt<CR>", t.dir);
    keys(&fx, cmd);
    settle(&fx);
    TEST_ASSERT(fx_slot(&fx)->signs.count == 0);
    fx_destroy(&fx);
    tmp_remove(&t);
}

/*
 * creates a temporary repository with a committed five-line file. callers remove the directory
 * after destroying any editor fixture that uses it.
 */
static void git_repo_make(TmpDir* temp, char* command, size_t capacity) {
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

/* runs a fixed git command in the temporary repository and fails on process errors. */
static void git_repo_run(TmpDir* temp, char* command, size_t capacity, const char* operation) {
    test_fmt(command, capacity, "cd '%s' && %s", temp->dir, operation);
    TEST_ASSERT(system(command) == 0);
}

/* opens the fixture file in a fresh editor workspace and waits for its first sign refresh. */
static void git_file_open(Fx* editor, const TmpDir* temp, char* command, size_t capacity) {
    fx_init(editor, "");
    sign_look(editor);
    test_fmt(command, capacity, ":e %s/f.txt<CR>", temp->dir);
    keys(editor, command);
    settle(editor);
}

/* rejects invalid baseline settings without changing the default index baseline. */
static void test_service_baseline_invalid_options(void) {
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

/* verifies default, staged, unstaged and mixed comparisons against index and head. */
static void test_service_baseline_comparisons(void) {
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

/* cancels an in-flight refresh after a baseline change and confirms repeated refreshes. */
static void test_service_baseline_refresh(void) {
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
    uint64_t service_ns = fs_monotonic_ns();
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

/* shows no head-baseline signs or errors for a repository without a commit. */
static void test_service_baseline_without_head(void) {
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

/* a file outside any repository ends up with no signs and no error message. */
static void test_service_quiet_outside_repository(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    char cmd[512];
    test_fmt(cmd, sizeof(cmd), "printf 'a\\nb\\n' > '%s/plain.txt'", t.dir);
    TEST_ASSERT(system(cmd) == 0);
    Fx fx = { 0 };
    fx_init(&fx, "");
    sign_look(&fx);
    test_fmt(cmd, sizeof(cmd), ":e %s/plain.txt<CR>", t.dir);
    keys(&fx, cmd);
    settle(&fx);
    TEST_ASSERT(fx_slot(&fx)->signs.count == 0);
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    fx_render(&fx);
    fx_destroy(&fx);
    tmp_remove(&t);
}

/* with the option off the service wants no wakeups and starts nothing. */
static void test_service_idle_when_option_off(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a\n");
    fx.ws->options.ui.git_signs = false;
    bool changed = false;
    TEST_ASSERT(gsigns_poll_timeout_ms(fx.ws, FX_SECOND_NS) == -1);
    TEST_ASSERT(gsigns_service(fx.ws, fx.frame, FX_SECOND_NS, &changed) == STATUS_OK);
    TEST_ASSERT(!changed && !gsigns_has_active(fx.ws));
    fx.ws->options.ui.git_signs = true;
    TEST_ASSERT(gsigns_poll_timeout_ms(fx.ws, FX_SECOND_NS) == 0);
    fx_destroy(&fx);
}

/* runs every git sign test. */
int main(void) {
    const TestCase cases[] = {
        { "parse_added", test_parse_added },
        { "parse_removed", test_parse_removed },
        { "parse_modified", test_parse_modified },
        { "parse_multiple_hunks_full_output", test_parse_multiple_hunks_full_output },
        { "parse_no_newline_markers", test_parse_no_newline_markers },
        { "parse_garbage", test_parse_garbage },
        { "parse_keeps_order_and_bounds", test_parse_keeps_order_and_bounds },
        { "hunk_neighbors", test_hunk_neighbors },
        { "render_signs_and_colors", test_render_signs_and_colors },
        { "render_option_off_hides_signs", test_render_option_off_hides_signs },
        { "render_diagnostics_win", test_render_diagnostics_win },
        { "hunk_navigation", test_hunk_navigation },
        { "service_reads_real_repository", test_service_reads_real_repository },
        { "service_baseline_invalid_options", test_service_baseline_invalid_options },
        { "service_baseline_comparisons", test_service_baseline_comparisons },
        { "service_baseline_refresh", test_service_baseline_refresh },
        { "service_baseline_without_head", test_service_baseline_without_head },
        { "service_quiet_outside_repository", test_service_quiet_outside_repository },
        { "service_idle_when_option_off", test_service_idle_when_option_off },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
