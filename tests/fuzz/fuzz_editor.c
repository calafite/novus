/*
 * author: Walter Linhares
 * created: 2026-10-20
 * modified: 2026-12-28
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
#include "core/slice.h"
#include "core/types.h"
#include "core/proc.h"
#include "editor/editor.h"
#include "editor/filter.h"
#include "editor/job.h"
#include "editor/render.h"
#include "selection/selection.h"
#include "term/grid.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint32_t FUZZ_SEEDS = 16;
constexpr uint32_t FUZZ_KEYS_PER_SEED = 1500;
constexpr uint32_t UNDO_ALL_LIMIT = 100000;
constexpr uint64_t FILTER_GUARD_NS = 10ULL * 1000000000ULL;
constexpr uint32_t FILTER_POLL_CAP = 3U * FILTER_JOBS_MAX;
constexpr uint32_t FILTER_FUZZ_JOBS = 4;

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
constexpr uint64_t TEXT_TOKEN_COUNT = sizeof(TEXT_TOKENS) / sizeof(TEXT_TOKENS[0]);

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
constexpr uint64_t KEY_TOKEN_COUNT = sizeof(KEY_TOKENS) / sizeof(KEY_TOKENS[0]);

static uint64_t splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t rng_range(uint64_t* rng, uint64_t bound) {
    return bound == 0 ? 0 : splitmix64(rng) % bound;
}

static void random_text(uint64_t* rng, ByteBuffer* out) {
    uint64_t tokens = 1 + rng_range(rng, 50);
    for (uint64_t i = 0; i < tokens; i += 1) {
        ByteSlice s = slice_from_cstr(TEXT_TOKENS[rng_range(rng, TEXT_TOKEN_COUNT)]);
        TEST_ASSERT(byte_buffer_append(out, s) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(out, slice_from_parts((const u8*)"", 1)) == STATUS_OK);
}

static void read_all(const Buffer* buf, ByteBuffer* out) {
    u64 total = buffer_total_bytes(buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

static bool text_equals(const Buffer* buf, const ByteBuffer* want) {
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &got) == STATUS_OK);
    read_all(buf, got);
    u64 got_len = byte_buffer_length(got);
    u64 want_len = byte_buffer_length(want);
    bool same =
        got_len == want_len
        && (got_len == 0 || memcmp(byte_buffer_data(got), byte_buffer_data(want), got_len) == 0);
    byte_buffer_destroy(got);
    return same;
}

static void check_editor(const Fx* fx) {
    const Workspace* ws = fx->ws;
    const View* view = fx_view_c(fx);
    uint64_t total = buffer_total_bytes(fx_buf_c(fx));
    TEST_ASSERT(sel_set_count(view->sel) >= 1);
    TEST_ASSERT(sel_set_is_normalized(view->sel));
    TEST_ASSERT(sel_set_primary_index(view->sel) < sel_set_count(view->sel));
    for (uint64_t i = 0; i < sel_set_count(view->sel); i += 1) {
        Selection s = sel_set_items(view->sel)[i];
        TEST_ASSERT(s.anchor <= total && s.head <= total);
    }
    TEST_ASSERT(byte_buffer_length(view->goals.cols) % (uint64_t)sizeof(uint32_t) == 0);
    TEST_ASSERT((ws->modal.mode == MODE_INSERT) || !ws_focused_buffer_const(ws)->group_open);
    TEST_ASSERT(ws->modal.count <= EDITOR_COUNT_MAX);
    TEST_ASSERT(ws->modal.pending_len <= EDITOR_PENDING_CAP);
    TEST_ASSERT(ws->modal.mode != MODE_COMMAND || ws->view_dims.reserved_rows == 1);
    if (editor_has_jobs(ws)) {
        const View* job_view = ws_view_const(ws, ws->job.view);
        TEST_ASSERT(buffer_id_eq(job_view->buffer, ws->job.buffer));
        if (ws->job.kind == JOB_SEARCH) {
            TEST_ASSERT(ws->job.search.remaining > 0);
            TEST_ASSERT(ws->job.search.origin <= buffer_total_bytes(fx_buf_c(fx)));
        } else {
            const StructJob* sj = &ws->job.structural;
            TEST_ASSERT(sj->cur <= sel_set_count(sj->src));
            TEST_ASSERT(sel_set_is_normalized(sj->src));
        }
        TEST_ASSERT(job_progress_percent(ws) <= 99U);
    }
}

typedef struct {
    ByteBuffer* text;
    SelectionSet* sel;
    uint32_t groups;
    bool armed;
} Snapshot;

static void snapshot_take(Snapshot* snap, const Fx* fx) {
    snap->text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &snap->text) == STATUS_OK);
    snap->sel = nullptr;
    snap->armed = false;
    const Workspace* ws = fx->ws;
    if (ws->modal.mode == MODE_INSERT || ws->modal.mode == MODE_COMMAND
        || ws->modal.pending != PENDING_NONE || editor_has_jobs(ws) || ws->modal.count != 0
        || ws->modal.reg_char != 0 || ws_focused_buffer_const(ws)->group_open) {
        return;
    }
    read_all(fx_buf_c(fx), snap->text);
    TEST_ASSERT(sel_set_clone(allocator_heap(), fx_view_c(fx)->sel, &snap->sel) == STATUS_OK);
    snap->groups = undo_tree_group_count(buffer_undo_tree(fx_buf_c(fx)));
    snap->armed = true;
}

static void snapshot_release(Snapshot* snap) {
    byte_buffer_destroy(snap->text);
    snap->text = nullptr;
    sel_set_destroy(snap->sel);
    snap->sel = nullptr;
}

static void roundtrip_check(Fx* fx, const Snapshot* before) {
    ByteBuffer* after_text = nullptr;
    SelectionSet* after_sel = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), fx_view(fx)->sel, &after_sel) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &after_text) == STATUS_OK);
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

static void drain_filter(Fx* fx) {
    uint64_t start = fs_monotonic_ns();
    while (editor_has_filter(fx->ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_GUARD_NS);
        PollEntry fds[FILTER_POLL_CAP];
        uint32_t count = editor_poll_fds(fx->ws, fds, FILTER_POLL_CAP);
        int32_t timeout = editor_poll_timeout_ms(fx->ws);
        bool expired = false;
        TEST_ASSERT(poll_wait(fds, count, timeout < 0 ? 20 : timeout, &expired) == STATUS_OK);
        bool changed = false;
        TEST_ASSERT(editor_handle_poll(fx->ws, fds, count, &changed) == STATUS_OK);
    }
}

static void send_random_key(Fx* fx, uint64_t* rng) {
    if (rng_range(rng, 40) == 0) {
        ByteBuffer* pasted = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &pasted) == STATUS_OK);
        random_text(rng, pasted);
        fx_paste(fx, (const char*)byte_buffer_data(pasted));
        byte_buffer_destroy(pasted);
        return;
    }
    if (fx->ws->modal.mode == MODE_INSERT && rng_range(rng, 4) == 0) {
        keys(fx, "<Esc>");
        return;
    }
    keys(fx, KEY_TOKENS[rng_range(rng, KEY_TOKEN_COUNT)]);
    drain_filter(fx);
}

static void open_fixture(Fx* fx, const ByteBuffer* text, const ByteBuffer* path, uint16_t cols) {
    const u8* path_data = byte_buffer_data(path);
    u64 path_len = byte_buffer_length(path);
    u64 text_len = byte_buffer_length(text);
    FILE* f = fopen((const char*)path_data, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(
        fwrite(byte_buffer_data(text), 1, (size_t)text_len - 1U, f) == (size_t)text_len - 1U
    );
    TEST_ASSERT(fclose(f) == 0);
    *fx = (Fx){ .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx->frame) == STATUS_OK);
    ByteSlice path_s = slice_from_parts(path_data, path_len - 1U);
    TEST_ASSERT(
        ws_create(
            allocator_heap(), fx->frame,
            (WsOpenSpec){ .paths = &path_s, .count = 1, .rows = 6, .cols = cols }, &fx->ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(cell_grid_create(allocator_heap(), 6, cols, &fx->grid) == STATUS_OK);
}

static void run_seed(uint64_t seed, const ByteBuffer* path) {
    uint64_t rng = seed * 0x2545F4914F6CDD1DULL + 1U;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    random_text(&rng, text);
    Fx fx = { 0 };
    open_fixture(&fx, text, path, u16_from_u64(8ULL + rng_range(&rng, 30)));
    fx_view(&fx)->cfg.show_line_numbers = rng_range(&rng, 2) == 0;
    fx_view(&fx)->cfg.wordwrap = rng_range(&rng, 2) == 0;
    fx.ws->options.expandtab = rng_range(&rng, 3) != 0;
    fx.ws->options.filter_jobs = FILTER_FUZZ_JOBS;
    fx.ws->timing.job_immediate_ns = UINT64_MAX;
    fx.ws->timing.job_step_bytes =
        rng_range(&rng, 3) == 0 ? JOB_BYTES_UNLIMITED : 1U + rng_range(&rng, 24);
    UndoId base = undo_tree_current(buffer_undo_tree(fx_buf(&fx)));
    TEST_ASSERT(undo_id_eq(base, undo_tree_root(buffer_undo_tree(fx_buf(&fx)))));
    ByteBuffer* base_text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &base_text) == STATUS_OK);
    read_all(fx_buf(&fx), base_text);

    for (uint32_t step = 0; step < FUZZ_KEYS_PER_SEED; step += 1) {
        Snapshot snap = { 0 };
        snapshot_take(&snap, &fx);
        fx.now += 1U + rng_range(&rng, 300U * 1000000ULL);
        send_random_key(&fx, &rng);
        check_editor(&fx);
        if (snap.armed && undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == snap.groups + 1U
            && fx.ws->modal.mode != MODE_INSERT && fx.ws->modal.mode != MODE_COMMAND
            && !fx_slot(&fx)->group_open) {
            roundtrip_check(&fx, &snap);
        }
        snapshot_release(&snap);
        if (step % 5 == 0) {
            fx_render(&fx);
            if (fx.cursor.visible) {
                TEST_ASSERT(
                    fx.cursor.row < fx.ws->view_dims.rows && fx.cursor.col < fx.ws->view_dims.cols
                );
            }
        }
        if (rng_range(&rng, 3) == 0) {
            uint64_t slices = 1U + rng_range(&rng, 4);
            for (uint64_t i = 0; i < slices; i += 1U) {
                TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
            }
            check_editor(&fx);
        }
        if (step % 61 == 0) {
            TEST_ASSERT(editor_tick(fx.ws, fx.now + 2U * FX_SECOND_NS) == STATUS_OK);
            check_editor(&fx);
        }
        ws_clear_output(fx.ws);
    }

    keys(&fx, "<Esc><Esc><Esc>");
    if (fx.ws->modal.mode == MODE_INSERT || fx.ws->modal.mode == MODE_COMMAND) {
        keys(&fx, "<Esc>");
    }
    keys(&fx, "<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    TEST_ASSERT(
        fx.ws->modal.mode != MODE_INSERT && fx.ws->modal.mode != MODE_COMMAND
        && !fx_slot(&fx)->group_open
    );
    for (uint32_t i = 0; i < UNDO_ALL_LIMIT && undo_tree_can_undo(buffer_undo_tree(fx_buf(&fx)));
         i += 1U) {
        keys(&fx, "u");
        check_editor(&fx);
    }
    TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(fx_buf(&fx))), base));
    TEST_ASSERT(text_equals(fx_buf(&fx), base_text));
    byte_buffer_destroy(base_text);
    byte_buffer_destroy(text);
    fx_destroy(&fx);
}

static ExecStatus make_path(ByteBuffer* path, const ByteBuffer* dir) {
    ExecStatus st = byte_buffer_append(path, byte_buffer_slice(dir));
    if (st == STATUS_OK) {
        st = byte_buffer_append(path, slice_from_parts((const u8*)"/fuzz.txt", 10));
    }
    return st;
}

int main(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ByteBuffer* dir = nullptr;
    ByteBuffer* path = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);
    TEST_ASSERT(make_path(path, dir) == STATUS_OK);
    for (uint32_t seed = 1; seed <= FUZZ_SEEDS; seed += 1) {
        run_seed(seed, path);
    }
    (void)fs_unlink(
        scratch, slice_from_parts(byte_buffer_data(path), byte_buffer_length(path) - 1U)
    );
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
    fprintf(stdout, "Ran %u seeds x %u keys successfully.\n", FUZZ_SEEDS, FUZZ_KEYS_PER_SEED);
    return 0;
}
