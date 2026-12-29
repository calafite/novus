/*
 * author: Walter Linhares
 * created: 2026-10-20
 * modified: 2026-12-29
 */
#include "../unit/editor_test_util.h"
#include "../unit/selection_test_util.h"
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "filter.h"
#include "job.h"
#include "render.h"
#include "selection/selection.h"
#include "term/grid.h"

#include <stdio.h>
#include <string.h>

constexpr u32 FUZZ_SEEDS = 16;
constexpr u32 FUZZ_KEYS_PER_SEED = 1500;
constexpr u32 UNDO_ALL_LIMIT = 100000;
constexpr u64 FILTER_GUARD_NS = 10ULL * 1000000000ULL;
constexpr u32 FILTER_POLL_CAP = 3U * FILTER_JOBS_MAX;
constexpr u32 FILTER_FUZZ_JOBS = 4;

static const char* const TEXT_TOKENS[] = {
    "a",
    "b",
    "foo",
    "bar_baz",
    " ",
    "  ",
    "\t",
    "\n",
    "\n",
    "\r\n",
    "\xC3\xA9",
    "\xE6\x97\xA5",
    "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9",
    "\xFF",
    "\xC3\x28",
    "(",
    ")",
    "[",
    "]",
    "{",
    "}",
    "<",
    ">",
    "\"",
    "'",
    "`",
    ".",
    ",",
    "e\xCC\x81",
    "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8",
};
constexpr u64 TEXT_TOKEN_COUNT = sizeof(TEXT_TOKENS) / sizeof(TEXT_TOKENS[0]);

static const char* const KEY_TOKENS[] = {
    "h",
    "j",
    "k",
    "l",
    "h",
    "j",
    "k",
    "l",
    "w",
    "b",
    "e",
    "W",
    "B",
    "E",
    "f",
    "t",
    "F",
    "T",
    "x",
    "x",
    "%",
    ";",
    ",",
    "C",
    "<A-C>",
    "<A-;>",
    "d",
    "d",
    "c",
    "y",
    "p",
    "P",
    "u",
    "U",
    "r",
    ">",
    "<lt>",
    "v",
    "g",
    "m",
    "i",
    "a",
    "I",
    "A",
    "o",
    "O",
    "\"",
    "+",
    "<Esc>",
    "<Esc>",
    "<CR>",
    "<Tab>",
    "<BS>",
    "<Del>",
    "<Left>",
    "<Right>",
    "<Up>",
    "<Down>",
    "<Home>",
    "<End>",
    "<PgUp>",
    "<PgDn>",
    "<F2>",
    "/",
    "?",
    "/",
    "n",
    "N",
    "n",
    "*",
    "<C-c>",
    "/a<CR>",
    "/b+<CR>",
    "?e<CR>",
    "s",
    "S",
    "K",
    "<A-K>",
    "s\\w+<CR>",
    "S,<CR>",
    "Ka<CR>",
    "<A-K>b<CR>",
    "s<CR>",
    ":s/a/[$0]/g<CR>",
    ":s/(b)(.)?/$2$1<CR>",
    "/.<CR>",
    "/x*<CR>",
    "/(<CR>",
    "/\\xFF<CR>",
    "/^<CR>",
    "/$<CR>",
    "|cat<CR>",
    "+",
    "1",
    "2",
    "3",
    "0",
    "9",
    "a",
    "b",
    "c",
    "e",
    "g",
    "s",
    "w",
    "z",
    "(",
    ")",
    "[",
    "]",
    "{",
    "}",
    "\"",
    "'",
    "`",
    " ",
    ".",
    "\xC3\xA9",
    "\xE6\x97\xA5",
    "\xCC\x81",
    "<C-s>",
};
constexpr u64 KEY_TOKEN_COUNT = sizeof(KEY_TOKENS) / sizeof(KEY_TOKENS[0]);

/**
 * advance a splitmix64 PRNG state and return the next pseudo-random word.
 *
 * @param state non-null generator state
 * @return next 64-bit pseudo-random value
 */
static u64 splitmix64(u64* state) {
    u64 value = (*state += 0x9E3779B97F4A7C15ULL);
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

/**
 * sample a uniform pseudo-random integer strictly below bound.
 *
 * @param rng non-null generator state
 * @param bound exclusive upper bound, or zero to return zero
 * @return sampled integer in [0, bound)
 */
static u64 rng_range(u64* rng, u64 bound) {
    if (bound == 0U) {
        return 0U;
    }
    return splitmix64(rng) % bound;
}

/**
 * append a random sequence of text tokens followed by a terminating null byte.
 *
 * @param rng non-null generator state
 * @param out destination byte buffer
 */
static void random_text(u64* rng, ByteBuffer* out) {
    u64 tokens = 1U + rng_range(rng, 50U);
    for (u64 index = 0U; index < tokens; index += 1U) {
        ByteSlice slice = slice_from_cstr(TEXT_TOKENS[rng_range(rng, TEXT_TOKEN_COUNT)]);
        TEST_ASSERT(byte_buffer_append(out, slice) == STATUS_OK);
    }
    TEST_ASSERT(
        byte_buffer_append(out, slice_from_parts(reinterpret_cast(const u8*, ""), 1U)) == STATUS_OK
    );
}

/**
 * copy all bytes from buffer into out, resizing out to match.
 *
 * @param buffer source text buffer
 * @param out destination byte buffer
 */
static void read_all(const Buffer* buffer, ByteBuffer* out) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0U) {
        TEST_ASSERT(buffer_read(buffer, 0U, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * compare the full byte contents of buffer against want.
 *
 * @param buffer source text buffer
 * @param want expected byte contents
 * @return true when both byte sequences match
 */
static bool text_equals(const Buffer* buffer, const ByteBuffer* want) {
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &got) == STATUS_OK);
    read_all(buffer, got);
    u64 got_len = byte_buffer_length(got);
    u64 want_len = byte_buffer_length(want);
    bool same = false;
    if (got_len == want_len) {
        if (got_len == 0U) {
            same = true;
        } else {
            same = memcmp(byte_buffer_data(got), byte_buffer_data(want), got_len) == 0;
        }
    }
    byte_buffer_destroy(got);
    return same;
}

/**
 * assert editor, selection, modal, and active background job invariants.
 *
 * @param fx editor fixture under test
 */
static void check_editor(const Fx* fx) {
    const Workspace* workspace = fx->ws;
    const View* view = fx_view_c(fx);
    u64 total = buffer_total_bytes(fx_buf_c(fx));
    TEST_ASSERT(sel_set_count(view->sel) >= 1U);
    TEST_ASSERT(sel_set_is_normalized(view->sel));
    TEST_ASSERT(sel_set_primary_index(view->sel) < sel_set_count(view->sel));
    for (u64 index = 0U; index < sel_set_count(view->sel); index += 1U) {
        Selection selection = sel_set_items(view->sel)[index];
        TEST_ASSERT(selection.anchor <= total && selection.head <= total);
    }
    TEST_ASSERT(byte_buffer_length(view->goals.cols) % static_cast(u64, sizeof(u32)) == 0U);
    TEST_ASSERT(
        (workspace->modal.mode == MODE_INSERT) || !ws_focused_buffer_const(workspace)->group_open
    );
    TEST_ASSERT(workspace->modal.count <= EDITOR_COUNT_MAX);
    TEST_ASSERT(workspace->modal.pending_len <= EDITOR_PENDING_CAP);
    TEST_ASSERT(workspace->modal.mode != MODE_COMMAND || workspace->view_dims.reserved_rows == 1U);
    if (editor_has_jobs(workspace)) {
        const View* job_view = ws_view_const(workspace, workspace->job.view);
        TEST_ASSERT(buffer_id_eq(job_view->buffer, workspace->job.buffer));
        if (workspace->job.kind == JOB_SEARCH) {
            TEST_ASSERT(workspace->job.search.remaining > 0U);
            TEST_ASSERT(workspace->job.search.origin <= buffer_total_bytes(fx_buf_c(fx)));
        } else {
            const StructJob* job = &workspace->job.structural;
            TEST_ASSERT(job->cur <= sel_set_count(job->src));
            TEST_ASSERT(sel_set_is_normalized(job->src));
        }
        TEST_ASSERT(job_progress_percent(workspace) <= 99U);
    }
}

typedef struct {
    ByteBuffer* text;
    SelectionSet* sel;
    u32 groups;
    bool armed;
} Snapshot;

/**
 * return true when the editor is in an idle state eligible for undo roundtrip checks.
 *
 * @param workspace workspace state to inspect
 * @return true when no modal, pending, job, count, register, or open group is active
 */
static bool can_arm_snapshot(const Workspace* workspace) {
    if (workspace->modal.mode == MODE_INSERT || workspace->modal.mode == MODE_COMMAND) {
        return false;
    }
    if (workspace->modal.pending != PENDING_NONE || editor_has_jobs(workspace)) {
        return false;
    }
    if (workspace->modal.count != 0U || workspace->modal.reg_char != 0U) {
        return false;
    }
    return !ws_focused_buffer_const(workspace)->group_open;
}

/**
 * capture text, selection, and undo group count when eligible for roundtrip verification.
 *
 * @param snap output snapshot record
 * @param fx editor fixture under test
 */
static void snapshot_take(Snapshot* snap, const Fx* fx) {
    snap->text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &snap->text) == STATUS_OK);
    snap->sel = nullptr;
    snap->armed = false;
    if (!can_arm_snapshot(fx->ws)) {
        return;
    }
    read_all(fx_buf_c(fx), snap->text);
    TEST_ASSERT(sel_set_clone(test_allocator(), fx_view_c(fx)->sel, &snap->sel) == STATUS_OK);
    snap->groups = undo_tree_group_count(buffer_undo_tree(fx_buf_c(fx)));
    snap->armed = true;
}

/**
 * release resources held by a snapshot record.
 *
 * @param snap snapshot record to clear
 */
static void snapshot_release(Snapshot* snap) {
    byte_buffer_destroy(snap->text);
    snap->text = nullptr;
    sel_set_destroy(snap->sel);
    snap->sel = nullptr;
}

/**
 * verify that undoing and redoing one newly committed edit restores text and selections.
 *
 * @param fx editor fixture under test
 * @param before snapshot captured prior to the edit
 */
static void roundtrip_check(Fx* fx, const Snapshot* before) {
    ByteBuffer* after_text = nullptr;
    SelectionSet* after_sel = nullptr;
    TEST_ASSERT(sel_set_clone(test_allocator(), fx_view(fx)->sel, &after_sel) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &after_text) == STATUS_OK);
    read_all(fx_buf(fx), after_text);

    keys(fx, "u");
    TEST_ASSERT(text_equals(fx_buf(fx), before->text));
    TEST_ASSERT(sel_set_equal(fx_view(fx)->sel, before->sel));
    check_editor(fx);
    keys(fx, "U");
    TEST_ASSERT(text_equals(fx_buf(fx), after_text));
    TEST_ASSERT(sel_set_equal(fx_view(fx)->sel, after_sel));
    check_editor(fx);

    byte_buffer_destroy(after_text);
    sel_set_destroy(after_sel);
}

/**
 * poll active filter subprocesses until all complete within the guard timeout.
 *
 * @param fx editor fixture under test
 */
static void drain_filter(Fx* fx) {
    u64 start = fs_monotonic_ns();
    while (editor_has_filter(fx->ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_GUARD_NS);
        PollEntry fds[FILTER_POLL_CAP];
        u32 count = editor_poll_fds(fx->ws, fds, FILTER_POLL_CAP);
        i32 timeout = editor_poll_timeout_ms(fx->ws);
        if (timeout < 0) {
            timeout = 20;
        }
        bool expired = false;
        TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
        bool changed = false;
        TEST_ASSERT(editor_handle_poll(fx->ws, fds, count, &changed) == STATUS_OK);
    }
}

/**
 * dispatch a random paste, escape, or key sequence token into the editor fixture.
 *
 * @param fx editor fixture under test
 * @param rng non-null generator state
 */
static void send_random_key(Fx* fx, u64* rng) {
    if (rng_range(rng, 40U) == 0U) {
        ByteBuffer* pasted = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pasted) == STATUS_OK);
        random_text(rng, pasted);
        fx_paste(fx, reinterpret_cast(const char*, byte_buffer_data(pasted)));
        byte_buffer_destroy(pasted);
        return;
    }
    if (fx->ws->modal.mode == MODE_INSERT && rng_range(rng, 4U) == 0U) {
        keys(fx, "<Esc>");
        return;
    }
    keys(fx, KEY_TOKENS[rng_range(rng, KEY_TOKEN_COUNT)]);
    drain_filter(fx);
}

/**
 * write initial text to path and open it in a freshly initialized editor fixture.
 *
 * @param fx fixture output to initialize
 * @param text null-terminated initial document contents
 * @param path null-terminated temporary fixture path
 * @param cols initial viewport column width
 */
static void open_fixture(Fx* fx, const ByteBuffer* text, const ByteBuffer* path, u16 cols) {
    const u8* path_data = byte_buffer_data(path);
    u64 path_len = byte_buffer_length(path);
    u64 text_len = byte_buffer_length(text);
    FILE* file = fopen(reinterpret_cast(const char*, path_data), "wb");
    TEST_ASSERT(file != nullptr);
    usize body_len = static_cast(usize, text_len) - 1U;
    TEST_ASSERT(fwrite(byte_buffer_data(text), 1U, body_len, file) == body_len);
    TEST_ASSERT(fclose(file) == 0);
    *fx = (Fx){ .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx->frame) == STATUS_OK);
    ByteSlice path_slice = slice_from_parts(path_data, path_len - 1U);
    TEST_ASSERT(
        ws_create(
            test_allocator(), fx->frame,
            (WsOpenSpec){ .paths = &path_slice, .count = 1U, .rows = 6U, .cols = cols }, &fx->ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_grid_create(test_allocator(), 6U, cols, &fx->grid) == STATUS_OK);
}

/**
 * execute one randomized editing step including roundtrip, render, jobs, and tick checks.
 *
 * @param fx editor fixture under test
 * @param rng non-null generator state
 * @param step zero-based step counter
 */
static void run_step(Fx* fx, u64* rng, u32 step) {
    Snapshot snap = { 0 };
    snapshot_take(&snap, fx);
    fx->now += 1U + rng_range(rng, 300U * 1000000ULL);
    send_random_key(fx, rng);
    check_editor(fx);
    u32 group_count = undo_tree_group_count(buffer_undo_tree(fx_buf(fx)));
    bool new_group = snap.armed && group_count == snap.groups + 1U;
    bool idle_mode = fx->ws->modal.mode != MODE_INSERT && fx->ws->modal.mode != MODE_COMMAND;
    bool settled = idle_mode && !fx_slot(fx)->group_open;
    if (new_group && settled) {
        roundtrip_check(fx, &snap);
    }
    snapshot_release(&snap);
    if (step % 5U == 0U) {
        fx_render(fx);
        if (fx->cursor.visible) {
            TEST_ASSERT(
                fx->cursor.row < fx->ws->view_dims.rows && fx->cursor.col < fx->ws->view_dims.cols
            );
        }
    }
    if (rng_range(rng, 3U) == 0U) {
        u64 slices = 1U + rng_range(rng, 4U);
        for (u64 index = 0U; index < slices; index += 1U) {
            TEST_ASSERT(editor_run_jobs(fx->ws, fx->now, UINT64_MAX) == STATUS_OK);
        }
        check_editor(fx);
    }
    if (step % 61U == 0U) {
        TEST_ASSERT(editor_tick(fx->ws, fx->now + 2U * FX_SECOND_NS) == STATUS_OK);
        check_editor(fx);
    }
    ws_clear_output(fx->ws);
}

/**
 * run a full randomized editor fuzzing sequence for one seed and undo back to base.
 *
 * @param seed seed identifier
 * @param path null-terminated temporary file path reused across seeds
 */
static void run_seed(u64 seed, const ByteBuffer* path) {
    u64 rng = seed * 0x2545F4914F6CDD1DULL + 1U;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
    random_text(&rng, text);
    Fx fx = { 0 };
    open_fixture(&fx, text, path, u16_from_u64(8ULL + rng_range(&rng, 30U)));
    fx_view(&fx)->cfg.show_line_numbers = rng_range(&rng, 2U) == 0U;
    fx_view(&fx)->cfg.wordwrap = rng_range(&rng, 2U) == 0U;
    fx.ws->options.expandtab = rng_range(&rng, 3U) != 0U;
    fx.ws->options.filter_jobs = FILTER_FUZZ_JOBS;
    fx.ws->timing.job_immediate_ns = UINT64_MAX;
    u64 step_bytes = 1U + rng_range(&rng, 24U);
    if (rng_range(&rng, 3U) == 0U) {
        step_bytes = JOB_BYTES_UNLIMITED;
    }
    fx.ws->timing.job_step_bytes = step_bytes;
    UndoId base = undo_tree_current(buffer_undo_tree(fx_buf(&fx)));
    TEST_ASSERT(undo_id_eq(base, undo_tree_root(buffer_undo_tree(fx_buf(&fx)))));
    ByteBuffer* base_text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &base_text) == STATUS_OK);
    read_all(fx_buf(&fx), base_text);

    for (u32 step = 0U; step < FUZZ_KEYS_PER_SEED; step += 1U) {
        run_step(&fx, &rng, step);
    }

    keys(&fx, "<Esc><Esc><Esc>");
    if (fx.ws->modal.mode == MODE_INSERT || fx.ws->modal.mode == MODE_COMMAND) {
        keys(&fx, "<Esc>");
    }
    keys(&fx, "<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    bool settled = fx.ws->modal.mode != MODE_INSERT && fx.ws->modal.mode != MODE_COMMAND;
    TEST_ASSERT(settled && !fx_slot(&fx)->group_open);
    for (u32 index = 0U; index < UNDO_ALL_LIMIT; index += 1U) {
        if (!undo_tree_can_undo(buffer_undo_tree(fx_buf(&fx)))) {
            break;
        }
        keys(&fx, "u");
        check_editor(&fx);
    }
    TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(fx_buf(&fx))), base));
    TEST_ASSERT(text_equals(fx_buf(&fx), base_text));
    byte_buffer_destroy(base_text);
    byte_buffer_destroy(text);
    fx_destroy(&fx);
}

/**
 * append the fixture filename to a temporary directory path buffer.
 *
 * @param path destination byte buffer
 * @param temp_dir directory prefix byte buffer
 * @return execution status
 */
static ExecStatus make_path(ByteBuffer* path, const ByteBuffer* temp_dir) {
    ExecStatus status = byte_buffer_append(path, byte_buffer_slice(temp_dir));
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            path, slice_from_parts(reinterpret_cast(const u8*, "/fuzz.txt"), 10U)
        );
    }
    return status;
}

/**
 * run the editor fuzz suite across all configured seeds inside a temporary directory.
 *
 * @return exit status code
 */
int main(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* path = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &temp_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, temp_dir) == STATUS_OK);
    TEST_ASSERT(make_path(path, temp_dir) == STATUS_OK);
    for (u32 seed = 1U; seed <= FUZZ_SEEDS; seed += 1U) {
        run_seed(seed, path);
    }
    static_cast(
        void,
        fs_unlink(scratch, slice_from_parts(byte_buffer_data(path), byte_buffer_length(path) - 1U))
    );
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(temp_dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(temp_dir);
    arena_destroy(scratch);
    fprintf(stdout, "Ran %u seeds x %u keys successfully.\n", FUZZ_SEEDS, FUZZ_KEYS_PER_SEED);
    return 0;
}
