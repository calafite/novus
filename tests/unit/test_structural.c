/*
 * author: Walter Linhares
 * created: 2026-11-13
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/job.h"
#include "editor/keymap.h"
#include "editor/render.h"
#include "workspace_internal.h"
#include "regex/regex.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <string.h>

constexpr uint16_t WIDE_COLS = 80;
constexpr uint64_t HAYSTACK_NEEDLE_POS = 300;
constexpr uint64_t SLICE_LIMIT = 100000;

static const char* const WORDS = "foo bar foo baz foo";

static void sfx_init_sized(Fx* fx, const char* text, uint16_t cols) {
    fx_init_sized(fx, text, FX_ROWS, cols);
    fx->ws->timing.job_immediate_ns = UINT64_MAX;
}

static void sfx_init(Fx* fx, const char* text) {
    sfx_init_sized(fx, text, FX_COLS);
}

static void make_haystack(char* out, uint64_t prefix, uint64_t suffix) {
    memset(out, 'x', prefix);
    memcpy(out + prefix, "needle", 6);
    memset(out + prefix + 6U, 'y', suffix);
    out[prefix + 6U + suffix] = '\0';
}

static bool message_starts_with(const Fx* fx, const char* prefix) {
    ByteSlice msg = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(prefix);
    return msg.len >= want.len && slice_eq(slice_take(msg, want.len), want);
}

static uint32_t run_to_completion(Fx* fx) {
    uint32_t slices = 0;
    while (editor_has_jobs(fx->ws)) {
        TEST_ASSERT(slices < SLICE_LIMIT);
        TEST_ASSERT(editor_run_jobs(fx->ws, fx->now, UINT64_MAX) == STATUS_OK);
        slices += 1U;
    }
    return slices;
}

static void test_select_finds_all_matches_in_every_selection(void) {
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

static void test_select_primary_falls_to_next_then_last(void) {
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

static void test_select_ignores_captures_and_empty_matches(void) {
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

static void test_split_pieces_and_empty_pieces(void) {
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

static void test_keep_and_remove_filter_selections(void) {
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

static void test_keep_remove_never_leave_empty_set(void) {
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

static void test_preview_follows_keystrokes_and_cancel_restores(void) {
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

static void test_prompt_labels_and_cursor(void) {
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

static void test_empty_pattern_reuses_last_search(void) {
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

static void test_invalid_pattern_reports_on_enter(void) {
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

static void test_select_mode_keeps_mode(void) {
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

static void test_multibyte_and_invalid_utf8(void) {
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

static void test_tiny_budget_matches_immediate_result(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    const char* const scripts[] = {
        "%s[n]eedle<CR>",
        "%S[n]eedle<CR>",
        "%K[y]y<CR>",
        "%<A-K>[q]<CR>",
    };
    for (uint32_t i = 0; i < 4U; i += 1U) {
        Fx slow = { 0 };
        sfx_init_sized(&slow, text, WIDE_COLS);
        slow.ws->timing.job_step_bytes = 16;
        keys(&slow, scripts[i]);
        TEST_ASSERT(editor_has_jobs(slow.ws));
        uint32_t n_slices = run_to_completion(&slow);
        TEST_ASSERT(n_slices > 3U);

        Fx fast = { 0 };
        sfx_init_sized(&fast, text, WIDE_COLS);
        keys(&fast, scripts[i]);
        TEST_ASSERT(!editor_has_jobs(fast.ws));
        TEST_ASSERT(sel_set_equal(fx_view(&fast)->sel, fx_view(&slow)->sel));
        fx_destroy(&fast);
        fx_destroy(&slow);
    }
}

static void test_progress_status_and_ctrl_c(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "%s[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    uint32_t early = job_progress_percent(fx.ws);
    for (uint32_t i = 0; i < 6U; i += 1U) {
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

static void split_second_view(Fx* fx, ViewId* first, ViewId* second) {
    *first = session_focus(fx->ws->session);
    TEST_ASSERT(ws_split(fx->ws, *first, SPLIT_VERTICAL, BUFFER_NULL, second) == STATUS_OK);
    ws_focus_view(fx->ws, *second);
}

static void test_job_follows_edits_from_another_view(void) {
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

static void test_closing_view_cancels_job(void) {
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

static void test_actions_are_bindable_by_name(void) {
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

static void test_substitute_first_versus_global(void) {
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

static void test_substitute_delimiters_and_escapes(void) {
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

static void test_substitute_is_one_undo_group(void) {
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

static void test_substitute_empty_matches_and_no_match(void) {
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

static void test_substitute_empty_pattern_reuses_last_search(void) {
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

static void test_substitute_remaps_other_views(void) {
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

static void test_substitute_budgeted_and_remapped(void) {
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

static void test_substitute_ctrl_c_cancels(void) {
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

static void test_substitute_matches_flat_reference(void) {
    char text[400];
    uint64_t state = 12345;
    for (uint32_t i = 0; i < sizeof(text) - 1U; i += 1U) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        text[i] = "abc \n"[(state >> 33U) % 5U];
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
        regex_compile(allocator_heap(), slice_from_cstr("a+|(b)c"), &re, &err) == STATUS_OK
    );
    char want[1024];
    uint64_t out = 0;
    uint64_t pos = 0;
    uint64_t total = sizeof(text) - 1U;
    Buffer* ref = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &ref) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(ref, (BufferApplySpec){ .text = slice_from_cstr(text) }, nullptr)
        == STATUS_OK
    );
    TextSource rt = buffer_text_source(ref);
    for (;;) {
        RegexMatch m = { 0 };
        RegexRangeSpec range = { .from_offset = pos, .bound_offset = total };
        ExecStatus found = regex_find_next(allocator_heap(), re, rt, range, &m);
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

static void test_substitute_completes_in_name_table(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, ":subs<Tab>");
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) == 10);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

int main(void) {
    static const TestCase cases[] = {
        {
            "select_finds_all_matches_in_every_selection",
            test_select_finds_all_matches_in_every_selection,
        },
        { "select_primary_falls_to_next_then_last", test_select_primary_falls_to_next_then_last },
        {
            "select_ignores_captures_and_empty_matches",
            test_select_ignores_captures_and_empty_matches,
        },
        { "split_pieces_and_empty_pieces", test_split_pieces_and_empty_pieces },
        { "keep_and_remove_filter_selections", test_keep_and_remove_filter_selections },
        { "keep_remove_never_leave_empty_set", test_keep_remove_never_leave_empty_set },
        {
            "preview_follows_keystrokes_and_cancel_restores",
            test_preview_follows_keystrokes_and_cancel_restores,
        },
        { "prompt_labels_and_cursor", test_prompt_labels_and_cursor },
        { "empty_pattern_reuses_last_search", test_empty_pattern_reuses_last_search },
        { "invalid_pattern_reports_on_enter", test_invalid_pattern_reports_on_enter },
        { "select_mode_keeps_mode", test_select_mode_keeps_mode },
        { "fragmented_buffer", test_fragmented_buffer },
        { "multibyte_and_invalid_utf8", test_multibyte_and_invalid_utf8 },
        { "tiny_budget_matches_immediate_result", test_tiny_budget_matches_immediate_result },
        { "progress_status_and_ctrl_c", test_progress_status_and_ctrl_c },
        { "job_follows_edits_from_another_view", test_job_follows_edits_from_another_view },
        { "closing_view_cancels_job", test_closing_view_cancels_job },
        { "actions_are_bindable_by_name", test_actions_are_bindable_by_name },
        { "substitute_first_versus_global", test_substitute_first_versus_global },
        { "substitute_captures", test_substitute_captures },
        { "substitute_delimiters_and_escapes", test_substitute_delimiters_and_escapes },
        { "substitute_is_one_undo_group", test_substitute_is_one_undo_group },
        {
            "substitute_empty_matches_and_no_match",
            test_substitute_empty_matches_and_no_match,
        },
        {
            "substitute_empty_pattern_reuses_last_search",
            test_substitute_empty_pattern_reuses_last_search,
        },
        { "substitute_remaps_other_views", test_substitute_remaps_other_views },
        { "substitute_budgeted_and_remapped", test_substitute_budgeted_and_remapped },
        { "substitute_ctrl_c_cancels", test_substitute_ctrl_c_cancels },
        { "substitute_matches_flat_reference", test_substitute_matches_flat_reference },
        { "substitute_completes_in_name_table", test_substitute_completes_in_name_table },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
