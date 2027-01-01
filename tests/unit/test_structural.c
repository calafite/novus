/*
 * author: Walter Linhares
 * created: 2026-11-13
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "job.h"
#include "keymap.h"
#include "render.h"
#include "workspace_internal.h"
#include "regex/regex.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <string.h>

constexpr u16 WIDE_COLS = 80;
constexpr u64 HAYSTACK_NEEDLE_POS = 300;
constexpr u64 SLICE_LIMIT = 100000;

static const char* const WORDS = "foo bar foo baz foo";

/**
 * initialize an editor fixture with immediate job execution and custom column width.
 *
 * @param fx output fixture instance
 * @param text initial buffer text
 * @param cols viewport column width
 */
static void sfx_init_sized(Fx* fx, const char* text, u16 cols) {
    fx_init_sized(fx, text, FX_ROWS, cols);
    fx->ws->timing.job_immediate_ns = UINT64_MAX;
}

/**
 * initialize an editor fixture with default dimensions and immediate job execution.
 *
 * @param fx output fixture instance
 * @param text initial buffer text
 */
static void sfx_init(Fx* fx, const char* text) {
    sfx_init_sized(fx, text, FX_COLS);
}

/**
 * build a haystack string containing needle flanked by x and y filler bytes.
 *
 * @param out destination buffer with sufficient capacity
 * @param prefix number of leading x bytes
 * @param suffix number of trailing y bytes
 */
static void make_haystack(char* out, u64 prefix, u64 suffix) {
    memset(out, 'x', prefix);
    memcpy(out + prefix, "needle", 6);
    memset(out + prefix + 6U, 'y', suffix);
    out[prefix + 6U + suffix] = '\0';
}

/**
 * check whether the latest status message begins with the given prefix.
 *
 * @param fx active editor fixture
 * @param prefix expected message prefix
 * @return true when message length covers prefix and bytes match
 */
static bool message_starts_with(const Fx* fx, const char* prefix) {
    ByteSlice msg = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(prefix);
    return msg.len >= want.len && slice_eq(slice_take(msg, want.len), want);
}

/**
 * pump background editor jobs until none remain pending, asserting slice bound.
 *
 * @param fx active editor fixture
 * @return number of job slices executed
 */
static u32 run_to_completion(Fx* fx) {
    u32 slices = 0;
    while (editor_has_jobs(fx->ws)) {
        TEST_ASSERT(slices < SLICE_LIMIT);
        TEST_ASSERT(editor_run_jobs(fx->ws, fx->now, UINT64_MAX) == STATUS_OK);
        slices += 1U;
    }
    return slices;
}

/**
 * verify regex select locates all matches inside every active selection.
 */
static void test_select_matches(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%sfoo");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_SELECT);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx.ws->view_dims.reserved_rows == 0);
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 0);
    TEST_ASSERT(!editor_has_jobs(fx.ws));

    FX_SET(&fx, 1, fwd(0, 7), fwd(8, 19));
    keys(&fx, "so+<CR>");
    FX_SELS(&fx, fwd(1, 3), fwd(9, 11), fwd(17, 19));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    fx_destroy(&fx);
}

/**
 * verify primary index falls to the next surviving match or last match after filtering.
 */
static void test_select_primary(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 1, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "sfoo<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    FX_SET(&fx, 2, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "sbar<CR>");
    FX_SELS(&fx, fwd(4, 7));
    fx_destroy(&fx);
}

/**
 * verify regex select ignores capture groups and skips zero-length matches.
 */
static void test_select_captures(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%s(o)(o)<CR>");
    FX_SELS(&fx, fwd(1, 3), fwd(9, 11), fwd(17, 19));
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "so*<CR>");
    FX_SELS(&fx, fwd(1, 3));
    FX_SET(&fx, 0, fwd(0, 7));
    keys(&fx, "sx*<CR>");
    FX_SELS(&fx, fwd(0, 7));
    TEST_ASSERT(fx_message_is(&fx, "no matches"));
    fx_destroy(&fx);
}

/**
 * verify regex split produces expected pieces including empty boundary pieces.
 */
static void test_split_pieces(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "a,b,,c");
    keys(&fx, "%S,<CR>");
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(4, 4), fwd(5, 6));
    fx_destroy(&fx);

    sfx_init(&fx, ",a,");
    keys(&fx, "%S,<CR>");
    FX_SELS(&fx, fwd(0, 0), fwd(1, 2));
    fx_destroy(&fx);

    sfx_init(&fx, "a b");
    FX_SET(&fx, 1, fwd(0, 3), fwd(3, 3));
    keys(&fx, "S <CR>");
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(3, 3));
    keys(&fx, "S,<CR>");
    TEST_ASSERT(fx_message_is(&fx, "no matches"));
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(3, 3));
    keys(&fx, "S\\s*<CR>");
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(3, 3));
    fx_destroy(&fx);
}

/**
 * verify keep and remove commands retain or discard selections matching the pattern.
 */
static void test_keep_remove(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 0, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "Kbar<CR>");
    FX_SELS(&fx, fwd(4, 7));
    FX_SET(&fx, 0, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "<A-K>foo<CR>");
    FX_SELS(&fx, fwd(4, 7));
    FX_SET(&fx, 2, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "Kfoo<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    FX_SET(&fx, 0, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "Kb<CR>");
    FX_SELS(&fx, fwd(4, 7));
    FX_SET(&fx, 0, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "K^<CR>");
    FX_SELS(&fx, fwd(0, 3));
    FX_SET(&fx, 0, fwd(4, 4), fwd(8, 11));
    keys(&fx, "Kx*<CR>");
    FX_SELS(&fx, fwd(4, 4), fwd(8, 11));
    fx_destroy(&fx);
}

/**
 * verify keep and remove leave existing selections intact when no subset would remain.
 */
static void test_keep_nonempty(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 1, fwd(0, 3), fwd(8, 11));
    keys(&fx, "Kzzz<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    TEST_ASSERT(fx_message_is(&fx, "no matches"));
    keys(&fx, "<A-K>o<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11));
    TEST_ASSERT(fx_message_is(&fx, "all selections match"));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

/**
 * verify incremental prompt preview updates live and cancel restores prior selections.
 */
static void test_preview_cancel(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 0, fwd(0, 19));
    keys(&fx, "sb");
    FX_SELS(&fx, fwd(4, 5), fwd(12, 13));
    keys(&fx, "a");
    FX_SELS(&fx, fwd(4, 6), fwd(12, 14));
    keys(&fx, "(");
    FX_SELS(&fx, fwd(0, 19));
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);
    keys(&fx, "<BS><BS><BS>");
    FX_SELS(&fx, fwd(0, 19));
    keys(&fx, "foo");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fx, fwd(0, 19));
    TEST_ASSERT(!fx.ws->last_search.has_pattern);

    keys(&fx, "Sbar<C-c>");
    FX_SELS(&fx, fwd(0, 19));
    keys(&fx, "Sba");
    FX_SELS(&fx, fwd(0, 4), fwd(6, 12), fwd(14, 19));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(0, 19));

    FX_SET(&fx, 0, fwd(0, 3), fwd(4, 7));
    keys(&fx, "Kfoo");
    FX_SELS(&fx, fwd(0, 3));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(0, 3), fwd(4, 7));
    keys(&fx, "<A-K>foo");
    FX_SELS(&fx, fwd(4, 7));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(0, 3), fwd(4, 7));
    fx_destroy(&fx);
}

/**
 * verify each structural prompt displays its label and positions the cursor correctly.
 */
static void test_prompt_labels(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "sab");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, "select:ab"));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == FX_ROWS - 1U && fx.cursor.col == 9);
    keys(&fx, "<Esc>S");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, "split:"));
    keys(&fx, "<Esc>K");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, "keep:"));
    keys(&fx, "<Esc><A-K>");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, "remove:"));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * verify submitting an empty select pattern reuses the last search pattern.
 */
static void test_empty_pattern(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%s<CR>");
    TEST_ASSERT(fx_message_is(&fx, "no previous search pattern"));
    FX_SELS(&fx, fwd(0, 19));
    keys(&fx, "/foo<CR>%s<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    keys(&fx, "%sbar<CR>");
    FX_SELS(&fx, fwd(4, 7));
    TEST_ASSERT(fx.ws->last_search.has_pattern);
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('/'), 0, "bar"));
    fx_destroy(&fx);
}

/**
 * verify invalid regex patterns report an error on enter without changing selections.
 */
static void test_invalid_pattern(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%s(");
    FX_SELS(&fx, fwd(0, 19));
    keys(&fx, "<CR>");
    TEST_ASSERT(message_starts_with(&fx, "invalid pattern: "));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fx, fwd(0, 19));
    fx_destroy(&fx);
}

/**
 * verify running select inside select mode preserves select mode afterward.
 */
static void test_select_mode(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%vsfoo<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    keys(&fx, "3sbaz<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    TEST_ASSERT(fx_message_is(&fx, "no matches"));
    fx_destroy(&fx);
}

/**
 * verify structural select and split work across fragmented multi-piece buffers.
 */
static void test_fragmented_buffer(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "foo");
    Buffer* buf = fx_buf(&fx);
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .offset = 3, .text = slice_from_cstr("ba") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .offset = 5, .text = slice_from_cstr("r ") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .offset = 7, .text = slice_from_cstr("foo") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .offset = 4, .text = slice_from_cstr("-") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .offset = 4, .delete_length = 1 }, nullptr)
        == STATUS_OK
    );
    FX_TEXT(&fx, "foobar foo");
    keys(&fx, "%so.ba|r f<CR>");
    FX_SELS(&fx, fwd(1, 5), fwd(5, 8));
    keys(&fx, "%S f<CR>");
    FX_SELS(&fx, fwd(0, 6), fwd(8, 10));
    fx_destroy(&fx);
}

/**
 * verify structural select and split handle multibyte UTF-8 and raw invalid bytes.
 */
static void test_utf8_bytes(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "\xC3\xA9\xE6\x97\xA5\xFF\xC3( \xC3\xA9");
    keys(&fx, "%s.<CR>");
    FX_SELS(&fx, fwd(0, 2), fwd(2, 5), fwd(5, 6), fwd(6, 7), fwd(7, 8), fwd(8, 9), fwd(9, 11));
    FX_SET(&fx, 0, fwd(0, 11));
    keys(&fx, "S\\xFF<CR>");
    FX_SELS(&fx, fwd(0, 5), fwd(6, 11));
    keys(&fx, "%s\xE6\x97\xA5<CR>");
    FX_SELS(&fx, fwd(2, 5));
    fx_destroy(&fx);
}

/**
 * verify budgeted asynchronous structural jobs match immediate execution results.
 */
static void test_tiny_budget(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    const char* const scripts[] = {
        "%s[n]eedle<CR>",
        "%S[n]eedle<CR>",
        "%K[y]y<CR>",
        "%<A-K>[q]<CR>",
    };
    for (u32 index = 0; index < 4U; index += 1U) {
        Fx slow = { 0 };
        sfx_init_sized(&slow, text, WIDE_COLS);
        slow.ws->timing.job_step_bytes = 16;
        keys(&slow, scripts[index]);
        TEST_ASSERT(editor_has_jobs(slow.ws));
        u32 n_slices = run_to_completion(&slow);
        TEST_ASSERT(n_slices > 3U);

        Fx fast = { 0 };
        sfx_init_sized(&fast, text, WIDE_COLS);
        keys(&fast, scripts[index]);
        TEST_ASSERT(!editor_has_jobs(fast.ws));
        TEST_ASSERT(sel_set_equal(fx_view(&fast)->sel, fx_view(&slow)->sel));
        fx_destroy(&fast);
        fx_destroy(&slow);
    }
}

/**
 * verify a running select job that runs out of memory ends and keeps the selection.
 */
static void test_job_oom(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = WIDE_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, spec, &fx.ws) == STATUS_OK);
    const BufferApplySpec fill = { .text = slice_from_cstr(text) };
    TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    fx.ws->timing.job_immediate_ns = UINT64_MAX;
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%s[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));

    ExecStatus status = STATUS_OK;
    fault_allocator_arm(&fault, 0U);
    for (u32 slices = 0; status == STATUS_OK && editor_has_jobs(fx.ws); slices += 1U) {
        TEST_ASSERT(slices < SLICE_LIMIT);
        status = editor_run_jobs(fx.ws, fx.now, UINT64_MAX);
    }
    fault_allocator_disarm(&fault);
    TEST_ASSERT(status == STATUS_ERR_OOM);
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    FX_SELS(&fx, fwd(0, slice_from_cstr(text).len));
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify running select jobs display progress percentage and cancel on Ctrl-C.
 */
static void test_progress_cancel(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%s[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    u32 early = job_progress_percent(fx.ws);
    for (u32 index = 0; index < 6U; index += 1U) {
        TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    }
    TEST_ASSERT(job_progress_percent(fx.ws) > early);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "selecting"));
    TEST_ASSERT(fx_status_contains(&fx, "%"));
    keys(&fx, "<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "cancelled"));
    FX_SELS(&fx, fwd(0, 406));
    fx_destroy(&fx);
}

/**
 * split the focused view vertically and move focus to the newly created view.
 *
 * @param fx active editor fixture
 * @param first output receiving original view identifier
 * @param second output receiving newly opened view identifier
 */
static void split_second_view(Fx* fx, ViewId* first, ViewId* second) {
    *first = session_focus(fx->ws->session);
    TEST_ASSERT(ws_split(fx->ws, *first, SPLIT_VERTICAL, BUFFER_NULL, second) == STATUS_OK);
    ws_focus_view(fx->ws, *second);
}

/**
 * verify in-flight selection jobs remap coordinates across edits from another view.
 */
static void test_job_remaps(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%s[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    ViewId first = VIEW_NULL;
    ViewId second = VIEW_NULL;
    split_second_view(&fx, &first, &second);
    keys(&fx, "iQQ<Esc>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    run_to_completion(&fx);
    const View* v = ws_view_const(fx.ws, first);
    TEST_ASSERT(sel_set_count(v->sel) == 1);
    Selection got = sel_set_items(v->sel)[0];
    TEST_ASSERT(got.anchor == HAYSTACK_NEEDLE_POS + 2U && got.head == HAYSTACK_NEEDLE_POS + 8U);
    fx_destroy(&fx);
}

/**
 * verify closing the originating view cancels its pending structural job.
 */
static void test_close_cancels_job(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%s[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    ViewId first = VIEW_NULL;
    ViewId second = VIEW_NULL;
    split_second_view(&fx, &first, &second);
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(ws_close_view(fx.ws, first) == STATUS_OK);
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    fx_destroy(&fx);
}

/**
 * verify structural editing actions can be resolved and bound by action name.
 */
static void test_bindable_actions(void) {
    Action action = ACT_NONE;
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("select_regex"), &action));
    TEST_ASSERT(action == ACT_SELECT_REGEX);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("split_regex"), &action));
    TEST_ASSERT(action == ACT_SPLIT_REGEX);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("keep_matching"), &action));
    TEST_ASSERT(action == ACT_KEEP_MATCHING);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("remove_matching"), &action));
    TEST_ASSERT(action == ACT_REMOVE_MATCHING);
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, ":map normal q select_regex<CR>");
    keys(&fx, "%qfoo<CR>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    fx_destroy(&fx);
}

/**
 * verify substitute replaces first match by default and all matches with the g flag.
 */
static void test_sub_first_global(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%:s/foo/X/<CR>");
    FX_TEXT(&fx, "X bar foo baz foo");
    TEST_ASSERT(fx_message_is(&fx, "1 substitution"));
    fx_destroy(&fx);

    sfx_init(&fx, WORDS);
    keys(&fx, "%:s/foo/X/g<CR>");
    FX_TEXT(&fx, "X bar X baz X");
    TEST_ASSERT(fx_message_is(&fx, "3 substitutions"));
    FX_SELS(&fx, fwd(0, 13));
    fx_destroy(&fx);

    sfx_init(&fx, WORDS);
    FX_SET(&fx, 0, fwd(0, 7), fwd(8, 19));
    keys(&fx, ":s/o/0/<CR>");
    FX_TEXT(&fx, "f0o bar f0o baz foo");
    fx_destroy(&fx);

    sfx_init(&fx, WORDS);
    keys(&fx, "%:substitute/foo/X/g<CR>");
    FX_TEXT(&fx, "X bar X baz X");
    fx_destroy(&fx);
}

/**
 * verify substitute expands capture references and literal dollar escapes.
 */
static void test_substitute_captures(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%:s/(b)(a)/$2$1[$0]$$/g<CR>");
    FX_TEXT(&fx, "foo ab[ba]$r foo ab[ba]$z foo");
    fx_destroy(&fx);

    sfx_init(&fx, "ab");
    keys(&fx, "%:s/(x)?b/<$1>/<CR>");
    FX_TEXT(&fx, "a<>");
    fx_destroy(&fx);
}

/**
 * verify substitute handles custom delimiters, escapes, omitted trailer, and invalid flags.
 */
static void test_sub_delims(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "a/b a/b");
    keys(&fx, "%:s#a/b#Z#g<CR>");
    FX_TEXT(&fx, "Z Z");
    fx_destroy(&fx);

    sfx_init(&fx, "a/b a/b");
    keys(&fx, "%:s/a\\/b/Z\\/Y/g<CR>");
    FX_TEXT(&fx, "Z/Y Z/Y");
    fx_destroy(&fx);

    sfx_init(&fx, WORDS);
    keys(&fx, "%:s/foo/X<CR>");
    FX_TEXT(&fx, "X bar foo baz foo");
    fx_destroy(&fx);

    sfx_init(&fx, "a.b");
    keys(&fx, "%:s/\\./\\n/<CR>");
    FX_TEXT(&fx, "a\nb");
    fx_destroy(&fx);

    sfx_init(&fx, WORDS);
    keys(&fx, "%:s/foo/X/q<CR>");
    FX_TEXT(&fx, WORDS);
    TEST_ASSERT(fx_message_is(&fx, "unknown substitute flag"));
    fx_destroy(&fx);
}

/**
 * verify global substitute executes as a single atomic undo and redo group.
 */
static void test_sub_undo_group(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%:s/foo/XYZ/g<CR>");
    FX_TEXT(&fx, "XYZ bar XYZ baz XYZ");
    keys(&fx, "u");
    FX_TEXT(&fx, WORDS);
    FX_SELS(&fx, fwd(0, 19));
    keys(&fx, "U");
    FX_TEXT(&fx, "XYZ bar XYZ baz XYZ");
    keys(&fx, "u");
    FX_TEXT(&fx, WORDS);
    fx_destroy(&fx);
}

/**
 * verify substitute handles zero-width matches and reports when no match occurs.
 */
static void test_sub_empty_match(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "ab\ncd");
    keys(&fx, "%:s/^/> /g<CR>");
    FX_TEXT(&fx, "> ab\n> cd");
    keys(&fx, "%:s/zzz/Q/g<CR>");
    TEST_ASSERT(fx_message_is(&fx, "no matches"));
    FX_TEXT(&fx, "> ab\n> cd");
    keys(&fx, "u");
    FX_TEXT(&fx, "ab\ncd");
    fx_destroy(&fx);

    sfx_init(&fx, "ab");
    FX_SET(&fx, 0, fwd(0, 1), fwd(1, 2));
    keys(&fx, ":s/x*/-/g<CR>");
    FX_TEXT(&fx, "-a-b-");
    fx_destroy(&fx);
}

/**
 * verify substitute with an empty pattern reuses last search and rejects invalid regexes.
 */
static void test_sub_empty_pattern(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "%:s//Q/<CR>");
    TEST_ASSERT(fx_message_is(&fx, "no previous search pattern"));
    FX_TEXT(&fx, WORDS);
    keys(&fx, "/baz<CR>%:s//Q/<CR>");
    FX_TEXT(&fx, "foo bar foo Q foo");
    keys(&fx, "%:s/(/Q/<CR>");
    TEST_ASSERT(message_starts_with(&fx, "invalid pattern: "));
    fx_destroy(&fx);
}

/**
 * verify substitute remaps selections held in other views sharing the buffer.
 */
static void test_sub_remaps_views(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 0, fwd(4, 7), fwd(12, 15));
    ViewId first = VIEW_NULL;
    ViewId second = VIEW_NULL;
    split_second_view(&fx, &first, &second);
    keys(&fx, "%:s/foo/XYZW/g<CR>");
    const View* v = ws_view_const(fx.ws, first);
    TEST_ASSERT(sel_set_count(v->sel) == 2);
    TEST_ASSERT(sel_set_items(v->sel)[0].anchor == 5 && sel_set_items(v->sel)[0].head == 8);
    TEST_ASSERT(sel_set_items(v->sel)[1].anchor == 14 && sel_set_items(v->sel)[1].head == 17);
    fx_destroy(&fx);
}

/**
 * verify budgeted substitute tracks progress, remaps concurrent edits, and undoes cleanly.
 */
static void test_sub_budgeted(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%:s/[n]eedle/N/<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "substituting"));
    FX_TEXT(&fx, text);
    ViewId first = VIEW_NULL;
    ViewId second = VIEW_NULL;
    split_second_view(&fx, &first, &second);
    keys(&fx, "iQQ<Esc>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    run_to_completion(&fx);
    char want[512];
    memcpy(want, "QQ", 2);
    memcpy(want + 2, text, HAYSTACK_NEEDLE_POS);
    want[2U + HAYSTACK_NEEDLE_POS] = 'N';
    memset(want + 3U + HAYSTACK_NEEDLE_POS, 'y', 100);
    want[3U + HAYSTACK_NEEDLE_POS + 100U] = '\0';
    FX_TEXT(&fx, want);
    TEST_ASSERT(fx_message_is(&fx, "1 substitution"));

    keys(&fx, "u");
    keys(&fx, "u");
    FX_TEXT(&fx, text);
    fx_destroy(&fx);
}

/**
 * verify Ctrl-C cancels a pending budgeted substitute without modifying buffer text.
 */
static void test_sub_cancel(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%:s/[n]eedle/N/<CR><C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    FX_TEXT(&fx, text);
    fx_destroy(&fx);
}

/**
 * verify budgeted substitute output matches a flat reference regex replacement loop.
 */
static void test_sub_reference(void) {
    char text[400];
    u64 state = 12345;
    for (u32 index = 0; index < sizeof(text) - 1U; index += 1U) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        text[index] = "abc \n"[(state >> 33U) % 5U];
    }
    text[sizeof(text) - 1U] = '\0';
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 8;
    keys(&fx, "%:s/a+|(b)c/<$0|$1>/g<CR>");
    run_to_completion(&fx);

    Regex* re = nullptr;
    RegexError err = { 0 };
    TEST_ASSERT(
        regex_compile(test_allocator(), slice_from_cstr("a+|(b)c"), &re, &err) == STATUS_OK
    );
    char want[1024];
    u64 out = 0;
    u64 pos = 0;
    u64 total = sizeof(text) - 1U;
    Buffer* ref = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &ref) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(ref, (BufferApplySpec){ .text = slice_from_cstr(text) }, nullptr)
        == STATUS_OK
    );
    TextSource rt = buffer_text_source(ref);
    for (;;) {
        RegexMatch m = { 0 };
        RegexRangeSpec range = { .from_offset = pos, .bound_offset = total };
        ExecStatus found = regex_find_next(test_allocator(), re, rt, range, &m);
        if (found == STATUS_ERR_NOT_FOUND) {
            break;
        }
        TEST_ASSERT(found == STATUS_OK);
        memcpy(want + out, text + pos, m.group[0].start - pos);
        out += m.group[0].start - pos;
        want[out] = '<';
        out += 1U;
        memcpy(want + out, text + m.group[0].start, m.group[0].end - m.group[0].start);
        out += m.group[0].end - m.group[0].start;
        want[out] = '|';
        out += 1U;
        if (m.group[1].set) {
            memcpy(want + out, text + m.group[1].start, m.group[1].end - m.group[1].start);
            out += m.group[1].end - m.group[1].start;
        }
        want[out] = '>';
        out += 1U;
        pos = m.group[0].end;
    }
    memcpy(want + out, text + pos, total - pos);
    out += total - pos;
    want[out] = '\0';
    FX_TEXT(&fx, want);
    buffer_destroy(ref);
    regex_destroy(re);
    fx_destroy(&fx);
}

/**
 * verify the substitute command name completes via tab in the ex command prompt.
 */
static void test_sub_completion(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, ":subs<Tab>");
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) == 10);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * register and execute all structural editing and substitute unit tests.
 *
 * @return zero on success
 */
int main(void) {
    static const TestCase cases[] = {
        {
            "select_finds_all_matches_in_every_selection",
            test_select_matches,
        },
        { "select_primary_falls_to_next_then_last", test_select_primary },
        {
            "select_ignores_captures_and_empty_matches",
            test_select_captures,
        },
        { "split_pieces_and_empty_pieces", test_split_pieces },
        { "keep_and_remove_filter_selections", test_keep_remove },
        { "keep_remove_never_leave_empty_set", test_keep_nonempty },
        {
            "preview_follows_keystrokes_and_cancel_restores",
            test_preview_cancel,
        },
        { "prompt_labels_and_cursor", test_prompt_labels },
        { "empty_pattern_reuses_last_search", test_empty_pattern },
        { "invalid_pattern_reports_on_enter", test_invalid_pattern },
        { "select_mode_keeps_mode", test_select_mode },
        { "fragmented_buffer", test_fragmented_buffer },
        { "multibyte_and_invalid_utf8", test_utf8_bytes },
        { "tiny_budget_matches_immediate_result", test_tiny_budget },
        { "job_oom", test_job_oom },
        { "progress_status_and_ctrl_c", test_progress_cancel },
        { "job_follows_edits_from_another_view", test_job_remaps },
        { "closing_view_cancels_job", test_close_cancels_job },
        { "actions_are_bindable_by_name", test_bindable_actions },
        { "substitute_first_versus_global", test_sub_first_global },
        { "substitute_captures", test_substitute_captures },
        { "substitute_delimiters_and_escapes", test_sub_delims },
        { "substitute_is_one_undo_group", test_sub_undo_group },
        {
            "substitute_empty_matches_and_no_match",
            test_sub_empty_match,
        },
        {
            "substitute_empty_pattern_reuses_last_search",
            test_sub_empty_pattern,
        },
        { "substitute_remaps_other_views", test_sub_remaps_views },
        { "substitute_budgeted_and_remapped", test_sub_budgeted },
        { "substitute_ctrl_c_cancels", test_sub_cancel },
        { "substitute_matches_flat_reference", test_sub_reference },
        { "substitute_completes_in_name_table", test_sub_completion },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
