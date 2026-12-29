/*
 * author: Walter Linhares
 * created: 2026-10-26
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
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "job.h"
#include "render.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <string.h>

constexpr u32 FUZZ_SEEDS = 12;
constexpr u32 FUZZ_STEPS_PER_SEED = 1200;
constexpr u32 UNDO_ALL_LIMIT = 100000;
constexpr u32 MAX_VIEWS = 8;
constexpr u32 MAX_BUFFERS = 3;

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
constexpr u64 TEXT_TOKEN_COUNT = sizeof(TEXT_TOKENS) / sizeof(TEXT_TOKENS[0]);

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
constexpr u64 KEY_TOKEN_COUNT = sizeof(KEY_TOKENS) / sizeof(KEY_TOKENS[0]);

static const char* const SPLIT_TOKENS[] = {
    "<C-w>v", "<C-w>s", " wv", " ws", "<C-w>v", "<C-w>s",
};
constexpr u64 SPLIT_TOKEN_COUNT = sizeof(SPLIT_TOKENS) / sizeof(SPLIT_TOKENS[0]);

static const char* const WINDOW_TOKENS[] = {
    "<C-w>h", "<C-w>j", "<C-w>k", "<C-w>l", "<C-w>w", "<C-w>q", "<C-w>o",
    " wh",    " wj",    " wk",    " wl",    " ww",    " wq",    " b",
    "<C-w>h", "<C-w>l", "<C-w>w", "<C-w>w", "<C-w>q", "<C-w>q", "<C-w>q",
};
constexpr u64 WINDOW_TOKEN_COUNT = sizeof(WINDOW_TOKENS) / sizeof(WINDOW_TOKENS[0]);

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
    u64 tokens = 4U + rng_range(rng, 70U);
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
 * report whether the workspace is currently inside an active modal mode.
 *
 * @param workspace workspace state to inspect
 * @return true for insert, command, or picker mode
 */
static bool is_modal_mode(const Workspace* workspace) {
    if (workspace->modal.mode == MODE_INSERT) {
        return true;
    }
    if (workspace->modal.mode == MODE_COMMAND) {
        return true;
    }
    return workspace->modal.mode == MODE_PICKER;
}

/**
 * assert split tree, buffer, view, selection, modal, and background job invariants.
 *
 * @param workspace workspace state under check
 */
static void check_workspace(const Workspace* workspace) {
    u32 views = ws_view_count(workspace);
    TEST_ASSERT(views >= 1U && views <= MAX_VIEWS);
    TEST_ASSERT(session_split_count(workspace->session) == 2U * views - 1U);
    TEST_ASSERT(session_view_live(workspace->session, session_focus(workspace->session).raw));
    TEST_ASSERT(ws_buffer_count(workspace) >= 1U);
    u16 area_h = 0U;
    if (workspace->view_dims.rows > workspace->view_dims.reserved_rows) {
        area_h = u16_from_u32(
            static_cast(u32, workspace->view_dims.rows) - workspace->view_dims.reserved_rows
        );
    }
    u32 group_buffers = 0U;
    for (BufferId buffer_id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(buffer_id);
         buffer_id = ws_next_buffer(workspace, buffer_id)) {
        if (ws_buffer_const(workspace, buffer_id)->group_open) {
            group_buffers += 1U;
            TEST_ASSERT(buffer_id_eq(buffer_id, ws_focused_view_const(workspace)->buffer));
            TEST_ASSERT(workspace->modal.mode == MODE_INSERT);
        }
    }
    TEST_ASSERT(group_buffers <= 1U);
    TEST_ASSERT(workspace->modal.mode != MODE_INSERT || group_buffers <= 1U);
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        const View* view = ws_view_const(workspace, id);
        u64 total = buffer_total_bytes(ws_buffer_const(workspace, view->buffer)->buf);
        const SelectionSet* set = view->sel;
        TEST_ASSERT(sel_set_count(set) >= 1U);
        TEST_ASSERT(sel_set_is_normalized(set));
        TEST_ASSERT(sel_set_primary_index(set) < sel_set_count(set));
        for (u64 index = 0U; index < sel_set_count(set); index += 1U) {
            Selection selection = sel_set_items(set)[index];
            TEST_ASSERT(selection.anchor <= total && selection.head <= total);
        }
        TEST_ASSERT(
            byte_buffer_length(view->goals.cols)
            == sel_set_count(set) * static_cast(u64, sizeof(u32))
        );
        TEST_ASSERT(view->anchor.top_line_byte <= total);
        TEST_ASSERT(static_cast(u32, view->rect.x) + view->rect.w <= workspace->view_dims.cols);
        TEST_ASSERT(static_cast(u32, view->rect.y) + view->rect.h <= area_h);
        TEST_ASSERT(session_split_live(workspace->session, view->leaf.raw));
        TEST_ASSERT(view_id_eq(ws_split_node_const(workspace, view->leaf)->view, id));
    }
    TEST_ASSERT(workspace->modal.count <= EDITOR_COUNT_MAX);
    TEST_ASSERT(workspace->modal.pending_len <= EDITOR_PENDING_CAP);
    TEST_ASSERT(workspace->modal.mode != MODE_COMMAND || workspace->view_dims.reserved_rows == 1U);
    if (editor_has_jobs(workspace)) {
        TEST_ASSERT(session_view_live(workspace->session, workspace->job.view.raw));
        TEST_ASSERT(buffer_id_eq(
            ws_view_const(workspace, workspace->job.view)->buffer, workspace->job.buffer
        ));
        TEST_ASSERT(session_buffer_live(workspace->session, workspace->job.buffer.raw));
    }
    if (workspace->view_dims.cols > 0U && area_h > 0U) {
        TEST_ASSERT(ws_view_visible(ws_focused_view_const(workspace)));
    }
}

/**
 * resize both the workspace viewport and the backing cell grid.
 *
 * @param fx editor fixture
 * @param rows new terminal row count
 * @param cols new terminal column count
 */
static void resize_grid(Fx* fx, u16 rows, u16 cols) {
    cell_grid_destroy(fx->grid);
    ws_resize(fx->ws, rows, cols);
    TEST_ASSERT(cell_grid_create(test_allocator(), rows, cols, &fx->grid) == STATUS_OK);
}

/**
 * send Escape keys until the editor exits any active modal mode.
 *
 * @param fx editor fixture
 */
static void leave_insert(Fx* fx) {
    keys(fx, "<Esc>");
    if (is_modal_mode(fx->ws)) {
        keys(fx, "<Esc>");
    }
    TEST_ASSERT(!is_modal_mode(fx->ws));
    keys(fx, "<Esc>");
}

/**
 * create a scratch buffer and open it in a new horizontal or vertical split view.
 *
 * @param fx editor fixture
 * @param rng non-null generator state
 */
static void add_buffer_view(Fx* fx, u64* rng) {
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx->ws, &other) == STATUS_OK);
    ViewId view_id = VIEW_NULL;
    SplitKind kind = SPLIT_HORIZONTAL;
    if (rng_range(rng, 2U) == 0U) {
        kind = SPLIT_VERTICAL;
    }
    TEST_ASSERT(
        ws_split(fx->ws, session_focus(fx->ws->session), kind, other, &view_id) == STATUS_OK
    );
}

/**
 * move focus to a randomly chosen live view in the workspace.
 *
 * @param fx editor fixture
 * @param rng non-null generator state
 */
static void pick_focus(Fx* fx, u64* rng) {
    u32 views = ws_view_count(fx->ws);
    u64 target = rng_range(rng, views);
    ViewId id = ws_next_view(fx->ws, VIEW_NULL);
    for (u64 index = 0U; index < target; index += 1U) {
        id = ws_next_view(fx->ws, id);
    }
    ws_focus_view(fx->ws, id);
}

/**
 * execute one randomized split, window, focus, resize, or key action and optionally render.
 *
 * @param fx editor fixture
 * @param rng non-null generator state
 * @param step zero-based step counter
 */
static void random_step(Fx* fx, u64* rng, u32 step) {
    Workspace* workspace = fx->ws;
    u64 roll = rng_range(rng, 100U);
    bool modal = is_modal_mode(workspace);
    bool can_add_buf = !modal && ws_buffer_count(workspace) < MAX_BUFFERS;
    if (roll < 7U && !modal) {
        if (ws_view_count(workspace) < MAX_VIEWS) {
            keys(fx, SPLIT_TOKENS[rng_range(rng, SPLIT_TOKEN_COUNT)]);
        }
    } else if (roll < 30U && !modal) {
        keys(fx, WINDOW_TOKENS[rng_range(rng, WINDOW_TOKEN_COUNT)]);
        workspace->modal.quit_requested = false;
    } else if (roll < 33U && !modal) {
        pick_focus(fx, rng);
    } else if (roll < 35U && can_add_buf) {
        if (ws_view_count(workspace) < MAX_VIEWS) {
            add_buffer_view(fx, rng);
        }
    } else if (roll < 38U) {
        u16 rows = u16_from_u64(rng_range(rng, 26U));
        u16 cols = u16_from_u64(rng_range(rng, 70U));
        resize_grid(fx, rows, cols);
    } else if (roll < 42U && modal) {
        keys(fx, "<Esc>");
    } else {
        keys(fx, KEY_TOKENS[rng_range(rng, KEY_TOKEN_COUNT)]);
    }
    bool renderable = workspace->view_dims.rows > 0U && workspace->view_dims.cols > 0U;
    if (step % 3U == 0U && renderable) {
        fx_render(fx);
        if (fx->cursor.visible) {
            TEST_ASSERT(
                fx->cursor.row < workspace->view_dims.rows
                && fx->cursor.col < workspace->view_dims.cols
            );
        }
    }
}

/**
 * focus a view showing buffer id, undo all changes back to base, and verify original text.
 *
 * @param fx editor fixture
 * @param base_text expected baseline contents
 * @param base baseline undo node identifier
 * @param id target buffer identifier
 */
static void undo_everything(Fx* fx, const ByteBuffer* base_text, UndoId base, BufferId id) {
    Workspace* workspace = fx->ws;
    ViewId target = VIEW_NULL;
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            target = view_id;
        }
    }
    if (view_id_is_null(target)) {
        TEST_ASSERT(ws_bind_buffer(workspace, session_focus(workspace->session), id) == STATUS_OK);
        target = session_focus(workspace->session);
    }
    ws_focus_view(workspace, target);
    Buffer* buffer = ws_buffer(workspace, id)->buf;
    for (u32 index = 0U; index < UNDO_ALL_LIMIT; index += 1U) {
        if (!undo_tree_can_undo(buffer_undo_tree(buffer))) {
            break;
        }
        keys(fx, "u");
        check_workspace(workspace);
    }
    TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(buffer)), base));
    TEST_ASSERT(text_equals(buffer, base_text));
}

typedef struct {
    BufferId id;
    UndoId base;
    ByteBuffer* text;
} BaseState;

/**
 * initialize the workspace fixture and baseline tracking array for one seed.
 *
 * @param fx output editor fixture
 * @param rng non-null generator state
 * @param text generated initial document text
 * @param bases baseline state array populated with entry 0
 */
static void init_ws_seed(Fx* fx, u64* rng, ByteBuffer* text, BaseState* bases) {
    random_text(rng, text);
    u16 rows = u16_from_u64(6ULL + rng_range(rng, 14U));
    u16 cols = u16_from_u64(20ULL + rng_range(rng, 50U));
    fx_init_sized(fx, reinterpret_cast(const char*, byte_buffer_data(text)), rows, cols);
    fx_view(fx)->cfg.show_line_numbers = rng_range(rng, 2U) == 0U;
    fx->ws->options.layout.show_line_numbers = fx_view(fx)->cfg.show_line_numbers;
    fx->ws->options.expandtab = rng_range(rng, 3U) != 0U;
    fx->ws->timing.job_immediate_ns = UINT64_MAX;
    u64 step_bytes = 1U + rng_range(rng, 24U);
    if (rng_range(rng, 3U) == 0U) {
        step_bytes = JOB_BYTES_UNLIMITED;
    }
    fx->ws->timing.job_step_bytes = step_bytes;
    bases[0].id = fx_view(fx)->buffer;
    bases[0].base = undo_tree_root(buffer_undo_tree(fx_buf(fx)));
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &bases[0].text) == STATUS_OK);
}

/**
 * run a full randomized multi-view workspace fuzzing sequence for one seed.
 *
 * @param seed seed identifier
 */
static void run_seed(u64 seed) {
    u64 rng = seed * 0x2545F4914F6CDD1DULL + 7U;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
    Fx fx = { 0 };
    BaseState bases[MAX_BUFFERS] = { 0 };
    u32 base_count = 1U;
    init_ws_seed(&fx, &rng, text, bases);

    for (u32 step = 0U; step < FUZZ_STEPS_PER_SEED; step += 1U) {
        fx.now += 1U + rng_range(&rng, 300U * 1000000ULL);
        u32 before = ws_buffer_count(fx.ws);
        random_step(&fx, &rng, step);
        if (ws_buffer_count(fx.ws) > before) {
            BufferId added = ws_view_const(fx.ws, session_focus(fx.ws->session))->buffer;
            bases[base_count].id = added;
            bases[base_count].base = undo_tree_root(buffer_undo_tree(ws_buffer(fx.ws, added)->buf));
            TEST_ASSERT(
                byte_buffer_create(test_allocator(), 0U, &bases[base_count].text) == STATUS_OK
            );
            base_count += 1U;
        }
        check_workspace(fx.ws);
        if (rng_range(&rng, 3U) == 0U) {
            u64 slices = 1U + rng_range(&rng, 4U);
            for (u64 index = 0U; index < slices; index += 1U) {
                TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
            }
            check_workspace(fx.ws);
        }
        if (step % 61U == 0U) {
            TEST_ASSERT(editor_tick(fx.ws, fx.now + 2U * FX_SECOND_NS) == STATUS_OK);
            check_workspace(fx.ws);
        }
        fx.ws->modal.quit_requested = false;
        ws_clear_output(fx.ws);
    }

    leave_insert(&fx);
    keys(&fx, "<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    resize_grid(&fx, 14U, 60U);
    for (u32 index = 0U; index < base_count; index += 1U) {
        undo_everything(&fx, bases[index].text, bases[index].base, bases[index].id);
        byte_buffer_destroy(bases[index].text);
        bases[index].text = nullptr;
    }
    check_workspace(fx.ws);
    fx_render(&fx);
    byte_buffer_destroy(text);
    fx_destroy(&fx);
}

/**
 * run the workspace fuzz test suite across all configured seeds.
 *
 * @return exit status code
 */
int main(void) {
    for (u32 seed = 1U; seed <= FUZZ_SEEDS; seed += 1U) {
        run_seed(seed);
    }
    fprintf(stdout, "Ran %u seeds x %u steps successfully.\n", FUZZ_SEEDS, FUZZ_STEPS_PER_SEED);
    return 0;
}
