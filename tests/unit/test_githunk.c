/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "ex.h"
#include "fault_allocator.h"
#include "git/gitdiff.h"
#include "githunk.h"
#include "overlay.h"
#include "term/grid.h"
#include "test_harness.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    char dir[128];
} TmpRepo;

/**
 * create a fresh temporary directory for a git repository test.
 *
 * @param repo output receiving the created directory path.
 */
static void repo_make(TmpRepo* repo) {
    test_fmt(repo->dir, sizeof(repo->dir), "/tmp/novus-githunk-XXXXXX");
    TEST_ASSERT(mkdtemp(repo->dir) != nullptr);
}

/**
 * run an executable directly via argv without a shell, optionally capturing stdout.
 *
 * @param argv null-terminated argument vector starting with the program name.
 * @param out optional destination buffer overwritten with stdout bytes.
 * @return exit code on normal exit, or -1 if spawn failed.
 */
static i32 run_argv(const char* const* argv, ByteBuffer* out) {
    ChildProcess* proc = nullptr;
    if (process_spawn_argv(test_allocator(), argv[0], argv, &proc) != STATUS_OK) {
        return -1;
    }
    process_close_stream(proc, PROC_STDIN);
    process_close_stream(proc, PROC_STDERR);
    if (out != nullptr) {
        byte_buffer_clear(out);
    }
    u8 chunk[512];
    for (;;) {
        if (process_stream_fd(proc, PROC_STDOUT) >= 0) {
            ProcIo io = process_read(proc, PROC_STDOUT, chunk, sizeof(chunk));
            if (io.status == PROC_IO_OK && out != nullptr) {
                TEST_ASSERT(
                    byte_buffer_append(out, slice_from_parts(chunk, io.count)) == STATUS_OK
                );
            } else if (io.status == PROC_IO_CLOSED || io.status == PROC_IO_ERROR) {
                process_close_stream(proc, PROC_STDOUT);
            }
        }
        i32 out_fd = process_stream_fd(proc, PROC_STDOUT);
        if (out_fd < 0 && process_poll_exit(proc)) {
            break;
        }
        if (out_fd >= 0) {
            PollEntry entry = { .fd = out_fd, .events = PROC_POLL_IN };
            bool expired = false;
            static_cast(void, poll_wait(&entry, 1U, 20, &expired));
        } else {
            struct timespec nap = { .tv_sec = 0, .tv_nsec = 2L * 1000000L };
            static_cast(void, nanosleep(&nap, nullptr));
        }
    }
    ProcExit exit_info = process_exit_status(proc);
    process_destroy(proc);
    if (exit_info.kind != PROC_EXIT_NORMAL) {
        return -1;
    }
    return static_cast(i32, exit_info.value);
}

/**
 * write bytes directly to a file path, overwriting any previous content.
 *
 * @param repo_dir directory containing the file.
 * @param name file name inside repo_dir.
 * @param text null-terminated text to write.
 */
static void write_file(const char* repo_dir, const char* name, const char* text) {
    char path[256];
    test_fmt(path, sizeof(path), "%s/%s", repo_dir, name);
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    usize len = strlen(text);
    TEST_ASSERT(fwrite(text, 1U, len, file) == len);
    TEST_ASSERT(fclose(file) == 0);
}

/**
 * remove a temporary repository directory and all files inside it.
 *
 * @param repo repository directory to delete.
 */
static void repo_remove(const TmpRepo* repo) {
    const char* argv[] = { "rm", "-rf", repo->dir, nullptr };
    TEST_ASSERT(run_argv(argv, nullptr) == 0);
}

/**
 * report whether the git executable is available in PATH.
 *
 * @return true when git --version exits zero.
 */
static bool git_available(void) {
    const char* argv[] = { "git", "--version", nullptr };
    return run_argv(argv, nullptr) == 0;
}

/**
 * report whether haystack contains needle as a contiguous byte subsequence.
 *
 * @param haystack byte slice to search.
 * @param needle byte slice pattern to find.
 * @return true when needle occurs inside haystack.
 */
static bool has_substr(ByteSlice haystack, ByteSlice needle) {
    if (needle.len == 0U) {
        return true;
    }
    if (haystack.len < needle.len) {
        return false;
    }
    u64 limit = haystack.len - needle.len;
    for (u64 idx = 0U; idx <= limit; idx += 1U) {
        if (memcmp(haystack.ptr + idx, needle.ptr, needle.len) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * read the entire focused buffer into a heap ByteBuffer.
 *
 * @param fx active editor test fixture.
 * @param out destination byte buffer overwritten with buffer contents.
 */
static void read_focused_buf(const Fx* fx, ByteBuffer* out) {
    const Buffer* buf = fx_buf_c(fx);
    u64 len = buffer_total_bytes(buf);
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_resize(out, len) == STATUS_OK);
    if (len > 0U) {
        TEST_ASSERT(buffer_read(buf, 0U, len, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * search a rendered cell grid for an ASCII substring on any row.
 *
 * @param grid rendered cell grid to scan.
 * @param needle null-terminated ASCII text to locate.
 * @return true when needle appears contiguously inside some row.
 */
static bool grid_contains(const CellGrid* grid, const char* needle) {
    u64 nlen = strlen(needle);
    u16 rows = cell_grid_rows(grid);
    u16 cols = cell_grid_cols(grid);
    for (u16 row = 0U; row < rows; row += 1U) {
        if (cols < nlen) {
            continue;
        }
        for (u16 col = 0U; col + nlen <= cols; col += 1U) {
            bool match = true;
            for (u64 idx = 0U; idx < nlen; idx += 1U) {
                const Cell* cell = cell_grid_at(grid, row, narrow_u16(col + idx));
                if (cell->len_tag != 1U) {
                    match = false;
                    break;
                }
                if (cell->cluster.inline_bytes[0] != static_cast(u8, needle[idx])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return true;
            }
        }
    }
    return false;
}

/**
 * capture stdout of git diff --cached run inside repo_dir into a heap ByteBuffer.
 *
 * @param repo_dir repository directory path.
 * @param out destination byte buffer overwritten with stdout bytes.
 */
static void capture_staged(const char* repo_dir, ByteBuffer* out) {
    const char* argv[] = { "git", "-C", repo_dir, "diff", "--cached", nullptr };
    TEST_ASSERT(run_argv(argv, out) == 0);
}

/**
 * verify old_text extraction, apply-patch generation, and path validation for parsed hunks.
 *
 * @param list parsed hunk list produced by test_parse_hunk_details.
 */
static void check_hunk_apply_patch(const GitHunkList* list) {
    ByteBuffer* old_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &old_buf) == STATUS_OK);
    TEST_ASSERT(git_hunk_old_text(list, 0U, (GitTextForm){ 0 }, old_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_length(old_buf) == 0U);
    TEST_ASSERT(git_hunk_old_text(list, 1U, (GitTextForm){ 0 }, old_buf) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(old_buf), SLICE_LIT("old_one\nold_two")));
    TEST_ASSERT(git_hunk_old_text(list, 2U, (GitTextForm){ 0 }, old_buf) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(old_buf), SLICE_LIT("gone_one\ngone_two")));
    TEST_ASSERT(git_hunk_old_text(list, 99U, (GitTextForm){ 0 }, old_buf) == STATUS_ERR_INVALID);
    byte_buffer_destroy(old_buf);

    ByteBuffer* patch_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &patch_buf) == STATUS_OK);
    ExecStatus st =
        git_hunk_apply_patch(test_allocator(), SLICE_LIT("src/a.c"), list, 1U, patch_buf);
    TEST_ASSERT(st == STATUS_OK);
    ByteSlice expected = SLICE_LIT(
        "diff --git a/src/a.c b/src/a.c\n"
        "--- a/src/a.c\n"
        "+++ b/src/a.c\n"
        "@@ -10,2 +12,2 @@\n"
        "-old_one\n"
        "-old_two\n"
        "+new_one\n"
        "+new_two\n"
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(patch_buf), expected));

    const ByteSlice bad_paths[] = {
        slice_empty(),
        SLICE_LIT("a\nb.c"),
        SLICE_LIT("a\rb.c"),
        slice_from_parts(reinterpret_cast(const u8*, "a\0b.c"), 5U),
    };
    for (u32 idx = 0U; idx < 4U; idx += 1U) {
        st = git_hunk_apply_patch(test_allocator(), bad_paths[idx], list, 0U, patch_buf);
        TEST_ASSERT(st == STATUS_ERR_INVALID);
    }
    byte_buffer_destroy(patch_buf);
}

/**
 * test hunk span metadata, patch extraction, line lookup, old_text, and apply patch building.
 */
static void test_parse_hunk_details(void) {
    const char* raw = "diff --git a/src/a.c b/src/a.c\n"
                      "index 1111111..2222222 100644\n"
                      "--- a/src/a.c\n"
                      "+++ b/src/a.c\n"
                      "@@ -2,0 +3,2 @@ fn\n"
                      "+alpha\n"
                      "+beta\n"
                      "@@ -10,2 +12,2 @@\n"
                      "-old_one\n"
                      "-old_two\n"
                      "+new_one\n"
                      "+new_two\n"
                      "@@ -20,2 +21,0 @@ tail\n"
                      "-gone_one\n"
                      "-gone_two\n";
    GitHunkList* list = nullptr;
    TEST_ASSERT(git_diff_parse(test_allocator(), slice_from_cstr(raw), &list) == STATUS_OK);
    TEST_ASSERT(git_hunk_list_count(list) == 3U);

    GitHunk h0 = git_hunk_list_at(list, 0U);
    TEST_ASSERT(h0.kind == GIT_HUNK_ADDED);
    TEST_ASSERT(h0.old_start == 2U && h0.old_count == 0U);
    TEST_ASSERT(h0.new_start == 3U && h0.new_count == 2U);
    TEST_ASSERT(h0.start_line == 3U && h0.line_count == 2U);

    GitHunk h1 = git_hunk_list_at(list, 1U);
    TEST_ASSERT(h1.kind == GIT_HUNK_MODIFIED);
    TEST_ASSERT(h1.old_start == 10U && h1.old_count == 2U);
    TEST_ASSERT(h1.new_start == 12U && h1.new_count == 2U);

    GitHunk h2 = git_hunk_list_at(list, 2U);
    TEST_ASSERT(h2.kind == GIT_HUNK_REMOVED);
    TEST_ASSERT(h2.old_start == 20U && h2.old_count == 2U);
    TEST_ASSERT(h2.new_start == 21U && h2.new_count == 0U);

    TEST_ASSERT(git_hunk_at_line(list, 2U) == 3U);
    TEST_ASSERT(git_hunk_at_line(list, 3U) == 0U);
    TEST_ASSERT(git_hunk_at_line(list, 4U) == 0U);
    TEST_ASSERT(git_hunk_at_line(list, 5U) == 3U);
    TEST_ASSERT(git_hunk_at_line(list, 12U) == 1U);
    TEST_ASSERT(git_hunk_at_line(list, 13U) == 1U);
    TEST_ASSERT(git_hunk_at_line(list, 21U) == 2U);
    TEST_ASSERT(git_hunk_at_line(list, 99U) == 3U);
    TEST_ASSERT(git_hunk_at_line(nullptr, 1U) == 0U);

    TEST_ASSERT(
        slice_eq(git_hunk_patch(list, 0U), SLICE_LIT("@@ -2,0 +3,2 @@ fn\n+alpha\n+beta\n"))
    );
    TEST_ASSERT(git_hunk_patch(list, 99U).len == 0U);
    TEST_ASSERT(git_hunk_patch(nullptr, 0U).len == 0U);
    check_hunk_apply_patch(list);
    git_hunk_list_destroy(list);
}

/**
 * initialize a temporary git repo with two modified hunks in sample.txt.
 *
 * @param repo temporary repository handle populated with the created directory.
 */
static void setup_sample_repo(TmpRepo* repo) {
    repo_make(repo);
    const char* init_argv[] = { "git", "-C", repo->dir, "init", "-q", ".", nullptr };
    const char* name_argv[] = {
        "git", "-C", repo->dir, "config", "user.name", "test", nullptr,
    };
    const char* email_argv[] = {
        "git", "-C", repo->dir, "config", "user.email", "test@example.com", nullptr,
    };
    const char* gpg_argv[] = {
        "git", "-C", repo->dir, "config", "commit.gpgsign", "false", nullptr,
    };
    const char* add_argv[] = { "git", "-C", repo->dir, "add", "sample.txt", nullptr };
    const char* commit_argv[] = { "git", "-C", repo->dir, "commit", "-q", "-m", "init", nullptr };
    TEST_ASSERT(run_argv(init_argv, nullptr) == 0);
    TEST_ASSERT(run_argv(name_argv, nullptr) == 0);
    TEST_ASSERT(run_argv(email_argv, nullptr) == 0);
    TEST_ASSERT(run_argv(gpg_argv, nullptr) == 0);
    write_file(repo->dir, "sample.txt", "s1\nalpha_old\ns2\ns3\ns4\ns5\ns6\nbeta_old\ns7\n");
    TEST_ASSERT(run_argv(add_argv, nullptr) == 0);
    TEST_ASSERT(run_argv(commit_argv, nullptr) == 0);
    write_file(repo->dir, "sample.txt", "s1\nalpha_new\ns2\ns3\ns4\ns5\ns6\nbeta_new\ns7\n");
}

/**
 * test preview overlay activation, rendering, auto-dismiss, single-hunk stage, and undoable revert.
 */
static void test_interactive_repo_flow(void) {
    if (!git_available()) {
        return;
    }
    TmpRepo repo = { 0 };
    setup_sample_repo(&repo);
    char cmd[256];

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 24U, 80U);
    test_fmt(cmd, sizeof(cmd), ":e %s/sample.txt<CR>", repo.dir);
    keys(&fx, cmd);

    keys(&fx, "2gg");
    keys(&fx, ":git-preview<CR>");
    TEST_ASSERT(githunk_is_open(fx.ws->githunk));
    fx_render(&fx);
    TEST_ASSERT(grid_contains(fx.grid, "git hunk"));
    TEST_ASSERT(grid_contains(fx.grid, "-alpha_old"));
    TEST_ASSERT(grid_contains(fx.grid, "+alpha_new"));

    WsEvent move_evt = { .kind = WS_EVT_CURSOR_MOVED };
    ws_bus_emit(ws_bus(fx.ws), &move_evt);
    TEST_ASSERT(!githunk_is_open(fx.ws->githunk));

    keys(&fx, "2gg");
    keys(&fx, " gp");
    TEST_ASSERT(githunk_is_open(fx.ws->githunk));
    keys(&fx, "j");
    TEST_ASSERT(!githunk_is_open(fx.ws->githunk));

    keys(&fx, "2gg");
    keys(&fx, " gp");
    TEST_ASSERT(githunk_is_open(fx.ws->githunk));
    keys(&fx, "<Esc>");
    TEST_ASSERT(!githunk_is_open(fx.ws->githunk));

    keys(&fx, "2gg");
    keys(&fx, ":git-stage<CR>");
    ByteBuffer* staged = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &staged) == STATUS_OK);
    capture_staged(repo.dir, staged);
    ByteSlice cached = byte_buffer_slice(staged);
    TEST_ASSERT(has_substr(cached, SLICE_LIT("alpha_new")));
    TEST_ASSERT(!has_substr(cached, SLICE_LIT("beta_new")));
    byte_buffer_destroy(staged);

    keys(&fx, "8gg");
    keys(&fx, ":git-revert<CR>");
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
    read_focused_buf(&fx, text);
    TEST_ASSERT(has_substr(byte_buffer_slice(text), SLICE_LIT("beta_old")));
    TEST_ASSERT(!has_substr(byte_buffer_slice(text), SLICE_LIT("beta_new")));

    keys(&fx, "u");
    read_focused_buf(&fx, text);
    TEST_ASSERT(has_substr(byte_buffer_slice(text), SLICE_LIT("beta_new")));
    TEST_ASSERT(!has_substr(byte_buffer_slice(text), SLICE_LIT("beta_old")));

    byte_buffer_destroy(text);
    fx_destroy(&fx);
    repo_remove(&repo);
}

/**
 * borrow the message shown in the status line.
 *
 * @param fx editor fixture, must not be null.
 * @return message bytes, valid until the next message.
 */
static ByteSlice message_text(const Fx* fx) {
    return slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
}

/**
 * verify reverting a hunk with unsaved lines above it never changes other lines.
 */
static void test_revert_unsaved(void) {
    if (!git_available()) {
        return;
    }
    TmpRepo repo = { 0 };
    setup_sample_repo(&repo);
    char cmd[256];
    Fx fx = { 0 };
    fx_init_sized(&fx, "", 24U, 80U);
    test_fmt(cmd, sizeof(cmd), ":e %s/sample.txt<CR>", repo.dir);
    keys(&fx, cmd);
    keys(&fx, "ggOtop<Esc>8gg:git-revert<CR>");
    TEST_ASSERT(has_substr(message_text(&fx), SLICE_LIT("unsaved changes")));
    keys(&fx, ":git-stage<CR>");
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
    read_focused_buf(&fx, text);
    const ByteSlice got = byte_buffer_slice(text);
    TEST_ASSERT(slice_eq(got, SLICE_LIT("top\ns1\nalpha_new\ns2\ns3\ns4\ns5\ns6\nbeta_new\ns7\n")));
    byte_buffer_clear(text);
    capture_staged(repo.dir, text);
    TEST_ASSERT(byte_buffer_length(text) == 0U);

    keys(&fx, ":w<CR>");
    write_file(repo.dir, "sample.txt", "other\n");
    keys(&fx, ":git-revert<CR>");
    TEST_ASSERT(has_substr(message_text(&fx), SLICE_LIT("changed on disk")));
    TEST_ASSERT(!ws_focused_dirty(fx.ws));
    byte_buffer_destroy(text);
    fx_destroy(&fx);
    repo_remove(&repo);
}

/**
 * verify reverting a hunk adds no carriage returns or byte order mark to the text.
 */
static void test_revert_form(void) {
    if (!git_available()) {
        return;
    }
    TmpRepo repo = { 0 };
    setup_sample_repo(&repo);
    const char* crlf_argv[] = {
        "git", "-C", repo.dir, "config", "core.autocrlf", "false", nullptr,
    };
    const char* commit_argv[] = { "git", "-C", repo.dir, "commit", "-qam", "crlf", nullptr };
    TEST_ASSERT(run_argv(crlf_argv, nullptr) == 0);
    write_file(repo.dir, "sample.txt", "\xEF\xBB\xBFone\r\ntwo\r\nthree\r\nfour\r\n");
    TEST_ASSERT(run_argv(commit_argv, nullptr) == 0);
    write_file(repo.dir, "sample.txt", "\xEF\xBB\xBFONE\r\nTWO\r\nfour\r\n");
    char cmd[256];
    Fx fx = { 0 };
    fx_init_sized(&fx, "", 24U, 80U);
    test_fmt(cmd, sizeof(cmd), ":e %s/sample.txt<CR>", repo.dir);
    keys(&fx, cmd);
    keys(&fx, "1gg:git-revert<CR>");
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
    read_focused_buf(&fx, text);
    TEST_ASSERT(slice_eq(byte_buffer_slice(text), SLICE_LIT("one\ntwo\nthree\nfour\n")));
    byte_buffer_destroy(text);
    fx_destroy(&fx);
    repo_remove(&repo);
}

/**
 * test workspace create and destroy with githunk attached under a tracking FaultAllocator.
 */
static void test_fault_allocator_clean(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(
            fault_allocator_iface(&fault), scratch, (WsOpenSpec){ .rows = 24U, .cols = 80U }, &ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT("git-preview")) == STATUS_OK);
    TEST_ASSERT(!githunk_is_open(ws->githunk));
    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify :git-revert preserves exact EOF newline presence across all four edge cases.
 */
static void test_revert_eof_newlines(void) {
    if (!git_available()) {
        return;
    }
    typedef struct {
        const char* head_text;
        const char* wt_text;
        const char* cursor_keys;
    } EofCase;
    const EofCase cases[] = {
        { .head_text = "a", .wt_text = "", .cursor_keys = "1gg" },
        { .head_text = "a", .wt_text = "a\n", .cursor_keys = "1gg" },
        { .head_text = "a\nb\n", .wt_text = "a", .cursor_keys = "1gg" },
        { .head_text = "a\n", .wt_text = "a\nb", .cursor_keys = "2gg" },
    };
    for (u32 idx = 0U; idx < static_cast(u32, sizeof(cases) / sizeof(cases[0])); idx += 1U) {
        TmpRepo repo = { 0 };
        repo_make(&repo);
        const char* init_argv[] = { "git", "-C", repo.dir, "init", "-q", ".", nullptr };
        const char* name_argv[] = {
            "git", "-C", repo.dir, "config", "user.name", "test", nullptr,
        };
        const char* email_argv[] = {
            "git", "-C", repo.dir, "config", "user.email", "test@example.com", nullptr,
        };
        const char* gpg_argv[] = {
            "git", "-C", repo.dir, "config", "commit.gpgsign", "false", nullptr,
        };
        const char* add_argv[] = { "git", "-C", repo.dir, "add", "eof.txt", nullptr };
        const char* commit_argv[] = {
            "git", "-C", repo.dir, "commit", "-q", "-m", "init", nullptr,
        };
        TEST_ASSERT(run_argv(init_argv, nullptr) == 0);
        TEST_ASSERT(run_argv(name_argv, nullptr) == 0);
        TEST_ASSERT(run_argv(email_argv, nullptr) == 0);
        TEST_ASSERT(run_argv(gpg_argv, nullptr) == 0);
        write_file(repo.dir, "eof.txt", cases[idx].head_text);
        TEST_ASSERT(run_argv(add_argv, nullptr) == 0);
        TEST_ASSERT(run_argv(commit_argv, nullptr) == 0);
        write_file(repo.dir, "eof.txt", cases[idx].wt_text);

        char cmd[256];
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 24U, 80U);
        fx.ws->options.ui.git_sign_baseline = GIT_SIGN_BASELINE_HEAD;
        test_fmt(cmd, sizeof(cmd), ":e %s/eof.txt<CR>", repo.dir);
        keys(&fx, cmd);
        keys(&fx, cases[idx].cursor_keys);
        keys(&fx, ":git-revert<CR>");

        ByteBuffer* got = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &got) == STATUS_OK);
        read_focused_buf(&fx, got);
        TEST_ASSERT(slice_eq(byte_buffer_slice(got), slice_from_cstr(cases[idx].head_text)));
        byte_buffer_destroy(got);
        fx_destroy(&fx);
        repo_remove(&repo);
    }
}

/**
 * run all githunk unit and integration tests.
 *
 * @return zero on success.
 */
int main(void) {
    const TestCase cases[] = {
        { "parse_hunk_details", test_parse_hunk_details },
        { "interactive_repo_flow", test_interactive_repo_flow },
        { "revert_unsaved", test_revert_unsaved },
        { "revert_form", test_revert_form },
        { "revert_eof_newlines", test_revert_eof_newlines },
        { "fault_allocator_clean", test_fault_allocator_clean },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
