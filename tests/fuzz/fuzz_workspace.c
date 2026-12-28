/*
 * author: Walter Linhares
 * created: 2026-10-26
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
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/job.h"
#include "editor/render.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "term/grid.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint32_t FUZZ_SEEDS = 12;
constexpr uint32_t FUZZ_STEPS_PER_SEED = 1200;
constexpr uint32_t UNDO_ALL_LIMIT = 100000;
constexpr uint32_t MAX_VIEWS = 8;
constexpr uint32_t MAX_BUFFERS = 3;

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
    "(",
    ")",
    "[",
    "]",
    "\"",
    ".",
    ",",
    "e\xCC\x81",
};
constexpr uint64_t TEXT_TOKEN_COUNT = sizeof(TEXT_TOKENS) / sizeof(TEXT_TOKENS[0]);

static const char* const KEY_TOKENS[] = {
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
    "x",
    "x",
    "%",
    ";",
    ",",
    "C",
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
    "<PgDn>",
    "1",
    "2",
    "3",
    "a",
    "b",
    "e",
    "s",
    "(",
    ")",
    "\xC3\xA9",
    "foo",
    "bar",
    "i",
    "i",
    "iab<Esc>",
    "ofoo<Esc>",
    "dd",
    "xd",
    "u",
    "u",
    "U",
    "/",
    "?",
    "n",
    "N",
    "*",
    "<C-c>",
    "/o<CR>",
    "/a+<CR>",
    "?b<CR>",
    "/x*<CR>",
    "/(<CR>",
    "s",
    "S",
    "K",
    "<A-K>",
    "s\\w+<CR>",
    "S,<CR>",
    "Ka<CR>",
    "<A-K>b<CR>",
    "%s.<CR>",
    ":s/a/[$0]/g<CR>",
    ":s/(b)(.)?/$2$1<CR>",
};
constexpr uint64_t KEY_TOKEN_COUNT = sizeof(KEY_TOKENS) / sizeof(KEY_TOKENS[0]);

static const char* const SPLIT_TOKENS[] = {
    "<C-w>v", "<C-w>s", " wv", " ws", "<C-w>v", "<C-w>s",
};
constexpr uint64_t SPLIT_TOKEN_COUNT = sizeof(SPLIT_TOKENS) / sizeof(SPLIT_TOKENS[0]);

static const char* const WINDOW_TOKENS[] = {
    "<C-w>h", "<C-w>j", "<C-w>k", "<C-w>l", "<C-w>w", "<C-w>q", "<C-w>o",
    " wh",    " wj",    " wk",    " wl",    " ww",    " wq",    " b",
    "<C-w>h", "<C-w>l", "<C-w>w", "<C-w>w", "<C-w>q", "<C-w>q", "<C-w>q",
};
constexpr uint64_t WINDOW_TOKEN_COUNT = sizeof(WINDOW_TOKENS) / sizeof(WINDOW_TOKENS[0]);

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
    uint64_t tokens = 4 + rng_range(rng, 70);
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

static void check_workspace(const Workspace* ws) {
    uint32_t views = ws_view_count(ws);
    TEST_ASSERT(views >= 1 && views <= MAX_VIEWS);
    TEST_ASSERT(session_split_count(ws->session) == 2U * views - 1U);
    TEST_ASSERT(session_view_live(ws->session, session_focus(ws->session).raw));
    TEST_ASSERT(ws_buffer_count(ws) >= 1);
    uint16_t area_h = ws->view_dims.rows > ws->view_dims.reserved_rows
                          ? u16_from_u32((uint32_t)ws->view_dims.rows - ws->view_dims.reserved_rows)
                          : 0;
    uint32_t group_buffers = 0;
    for (BufferId b = ws_next_buffer(ws, BUFFER_NULL); !buffer_id_is_null(b);
         b = ws_next_buffer(ws, b)) {
        if (ws_buffer_const(ws, b)->group_open) {
            group_buffers += 1U;
            TEST_ASSERT(buffer_id_eq(b, ws_focused_view_const(ws)->buffer));
            TEST_ASSERT(ws->modal.mode == MODE_INSERT);
        }
    }
    TEST_ASSERT(group_buffers <= 1);
    TEST_ASSERT(ws->modal.mode != MODE_INSERT || group_buffers <= 1);
    for (ViewId id = ws_next_view(ws, VIEW_NULL); !view_id_is_null(id); id = ws_next_view(ws, id)) {
        const View* v = ws_view_const(ws, id);
        uint64_t total = buffer_total_bytes(ws_buffer_const(ws, v->buffer)->buf);
        const SelectionSet* set = v->sel;
        TEST_ASSERT(sel_set_count(set) >= 1);
        TEST_ASSERT(sel_set_is_normalized(set));
        TEST_ASSERT(sel_set_primary_index(set) < sel_set_count(set));
        for (uint64_t i = 0; i < sel_set_count(set); i += 1) {
            Selection s = sel_set_items(set)[i];
            TEST_ASSERT(s.anchor <= total && s.head <= total);
        }
        TEST_ASSERT(
            byte_buffer_length(v->goals.cols) == sel_set_count(set) * (uint64_t)sizeof(uint32_t)
        );
        TEST_ASSERT(v->anchor.top_line_byte <= total);
        TEST_ASSERT((uint32_t)v->rect.x + v->rect.w <= ws->view_dims.cols);
        TEST_ASSERT((uint32_t)v->rect.y + v->rect.h <= area_h);
        TEST_ASSERT(session_split_live(ws->session, v->leaf.raw));
        TEST_ASSERT(view_id_eq(ws_split_node_const(ws, v->leaf)->view, id));
    }
    TEST_ASSERT(ws->modal.count <= EDITOR_COUNT_MAX);
    TEST_ASSERT(ws->modal.pending_len <= EDITOR_PENDING_CAP);
    TEST_ASSERT(ws->modal.mode != MODE_COMMAND || ws->view_dims.reserved_rows == 1);
    if (editor_has_jobs(ws)) {
        TEST_ASSERT(session_view_live(ws->session, ws->job.view.raw));
        TEST_ASSERT(buffer_id_eq(ws_view_const(ws, ws->job.view)->buffer, ws->job.buffer));
        TEST_ASSERT(session_buffer_live(ws->session, ws->job.buffer.raw));
    }
    if (ws->view_dims.cols > 0 && area_h > 0) {
        TEST_ASSERT(ws_view_visible(ws_focused_view_const(ws)));
    }
}

static void resize_grid(Fx* fx, uint16_t rows, uint16_t cols) {
    cell_grid_destroy(fx->grid);
    ws_resize(fx->ws, rows, cols);
    TEST_ASSERT(cell_grid_create(allocator_heap(), rows, cols, &fx->grid) == STATUS_OK);
}

static void leave_insert(Fx* fx) {
    keys(fx, "<Esc>");
    if (fx->ws->modal.mode == MODE_INSERT || fx->ws->modal.mode == MODE_COMMAND
        || fx->ws->modal.mode == MODE_PICKER) {
        keys(fx, "<Esc>");
    }
    TEST_ASSERT(
        fx->ws->modal.mode != MODE_INSERT && fx->ws->modal.mode != MODE_COMMAND
        && fx->ws->modal.mode != MODE_PICKER
    );
    keys(fx, "<Esc>");
}

static void add_buffer_view(Fx* fx, uint64_t* rng) {
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx->ws, &other) == STATUS_OK);
    ViewId v = VIEW_NULL;
    SplitKind kind = rng_range(rng, 2) == 0 ? SPLIT_VERTICAL : SPLIT_HORIZONTAL;
    TEST_ASSERT(ws_split(fx->ws, session_focus(fx->ws->session), kind, other, &v) == STATUS_OK);
}

static void pick_focus(Fx* fx, uint64_t* rng) {
    uint32_t views = ws_view_count(fx->ws);
    uint64_t target = rng_range(rng, views);
    ViewId id = ws_next_view(fx->ws, VIEW_NULL);
    for (uint64_t i = 0; i < target; i += 1U) {
        id = ws_next_view(fx->ws, id);
    }
    ws_focus_view(fx->ws, id);
}

static void random_step(Fx* fx, uint64_t* rng, uint32_t step) {
    Workspace* ws = fx->ws;
    uint64_t roll = rng_range(rng, 100);
    bool modal = ws->modal.mode == MODE_INSERT || ws->modal.mode == MODE_COMMAND
                 || ws->modal.mode == MODE_PICKER;
    if (roll < 7 && !modal) {
        if (ws_view_count(ws) < MAX_VIEWS) {
            keys(fx, SPLIT_TOKENS[rng_range(rng, SPLIT_TOKEN_COUNT)]);
        }
    } else if (roll < 30 && !modal) {
        keys(fx, WINDOW_TOKENS[rng_range(rng, WINDOW_TOKEN_COUNT)]);
        ws->modal.quit_requested = false;
    } else if (roll < 33 && !modal) {
        pick_focus(fx, rng);
    } else if (roll < 35 && !modal && ws_buffer_count(ws) < MAX_BUFFERS
               && ws_view_count(ws) < MAX_VIEWS) {
        add_buffer_view(fx, rng);
    } else if (roll < 38) {
        uint16_t rows = u16_from_u64(rng_range(rng, 26));
        uint16_t cols = u16_from_u64(rng_range(rng, 70));
        resize_grid(fx, rows, cols);
    } else if (roll < 42 && modal) {
        keys(fx, "<Esc>");
    } else {
        keys(fx, KEY_TOKENS[rng_range(rng, KEY_TOKEN_COUNT)]);
    }
    if (step % 3 == 0 && ws->view_dims.rows > 0 && ws->view_dims.cols > 0) {
        fx_render(fx);
        if (fx->cursor.visible) {
            TEST_ASSERT(fx->cursor.row < ws->view_dims.rows && fx->cursor.col < ws->view_dims.cols);
        }
    }
}

static void undo_everything(Fx* fx, const ByteBuffer* base_text, UndoId base, BufferId id) {
    Workspace* ws = fx->ws;
    ViewId target = VIEW_NULL;
    for (ViewId v = ws_next_view(ws, VIEW_NULL); !view_id_is_null(v); v = ws_next_view(ws, v)) {
        if (buffer_id_eq(ws_view_const(ws, v)->buffer, id)) {
            target = v;
        }
    }
    if (view_id_is_null(target)) {
        TEST_ASSERT(ws_bind_buffer(ws, session_focus(ws->session), id) == STATUS_OK);
        target = session_focus(ws->session);
    }
    ws_focus_view(ws, target);
    Buffer* buf = ws_buffer(ws, id)->buf;
    for (uint32_t i = 0; i < UNDO_ALL_LIMIT && undo_tree_can_undo(buffer_undo_tree(buf)); i += 1U) {
        keys(fx, "u");
        check_workspace(ws);
    }
    TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(buf)), base));
    TEST_ASSERT(text_equals(buf, base_text));
}

typedef struct {
    BufferId id;
    UndoId base;
    ByteBuffer* text;
} BaseState;

static void run_seed(uint64_t seed) {
    uint64_t rng = seed * 0x2545F4914F6CDD1DULL + 7U;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    random_text(&rng, text);
    Fx fx = { 0 };
    uint16_t rows = u16_from_u64(6ULL + rng_range(&rng, 14));
    uint16_t cols = u16_from_u64(20ULL + rng_range(&rng, 50));
    fx_init_sized(&fx, (const char*)byte_buffer_data(text), rows, cols);
    fx_view(&fx)->cfg.show_line_numbers = rng_range(&rng, 2) == 0;
    fx.ws->options.layout.show_line_numbers = fx_view(&fx)->cfg.show_line_numbers;
    fx.ws->options.expandtab = rng_range(&rng, 3) != 0;
    fx.ws->timing.job_immediate_ns = UINT64_MAX;
    fx.ws->timing.job_step_bytes =
        rng_range(&rng, 3) == 0 ? JOB_BYTES_UNLIMITED : 1U + rng_range(&rng, 24);

    BaseState bases[MAX_BUFFERS] = { 0 };
    uint32_t base_count = 0;
    bases[0].id = fx_view(&fx)->buffer;
    bases[0].base = undo_tree_root(buffer_undo_tree(fx_buf(&fx)));
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &bases[0].text) == STATUS_OK);
    base_count = 1;

    for (uint32_t step = 0; step < FUZZ_STEPS_PER_SEED; step += 1) {
        fx.now += 1U + rng_range(&rng, 300U * 1000000ULL);
        uint32_t before = ws_buffer_count(fx.ws);
        random_step(&fx, &rng, step);
        if (ws_buffer_count(fx.ws) > before) {
            BufferId added = ws_view_const(fx.ws, session_focus(fx.ws->session))->buffer;
            bases[base_count].id = added;
            bases[base_count].base = undo_tree_root(buffer_undo_tree(ws_buffer(fx.ws, added)->buf));
            TEST_ASSERT(
                byte_buffer_create(allocator_heap(), 0, &bases[base_count].text) == STATUS_OK
            );
            base_count += 1U;
        }
        check_workspace(fx.ws);
        if (rng_range(&rng, 3) == 0) {
            uint64_t slices = 1U + rng_range(&rng, 4);
            for (uint64_t i = 0; i < slices; i += 1U) {
                TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
            }
            check_workspace(fx.ws);
        }
        if (step % 61 == 0) {
            TEST_ASSERT(editor_tick(fx.ws, fx.now + 2U * FX_SECOND_NS) == STATUS_OK);
            check_workspace(fx.ws);
        }
        fx.ws->modal.quit_requested = false;
        ws_clear_output(fx.ws);
    }

    leave_insert(&fx);
    keys(&fx, "<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    resize_grid(&fx, 14, 60);
    for (uint32_t i = 0; i < base_count; i += 1U) {
        undo_everything(&fx, bases[i].text, bases[i].base, bases[i].id);
        byte_buffer_destroy(bases[i].text);
        bases[i].text = nullptr;
    }
    check_workspace(fx.ws);
    fx_render(&fx);
    byte_buffer_destroy(text);
    fx_destroy(&fx);
}

int main(void) {
    for (uint32_t seed = 1; seed <= FUZZ_SEEDS; seed += 1) {
        run_seed(seed);
    }
    fprintf(stdout, "Ran %u seeds x %u steps successfully.\n", FUZZ_SEEDS, FUZZ_STEPS_PER_SEED);
    return 0;
}
