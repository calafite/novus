/*
 * author: Walter Linhares
 * created: 2026-11-11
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
#include "registers.h"
#include "render.h"
#include "workspace_internal.h"
#include "regex/regex.h"
#include "selection/selection.h"
#include "term/layout.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <string.h>

constexpr u16 WIDE_COLS = 80;
constexpr u64 HAYSTACK_NEEDLE_POS = 300;
constexpr u64 SLICE_LIMIT = 100000;
constexpr u64 SEARCH_OOM_POINTS = 1000;

static const char* const WORDS = "foo bar foo baz foo";

/**
 * initialize an editor fixture with immediate job execution enabled and custom width.
 *
 * @param fx output fixture instance
 * @param text initial buffer contents
 * @param cols terminal column count
 */
static void sfx_init_sized(Fx* fx, const char* text, u16 cols) {
    fx_init_sized(fx, text, FX_ROWS, cols);
    fx->ws->timing.job_immediate_ns = UINT64_MAX;
}

/**
 * initialize an editor fixture with default dimensions and immediate jobs enabled.
 *
 * @param fx output fixture instance
 * @param text initial buffer contents
 */
static void sfx_init(Fx* fx, const char* text) {
    sfx_init_sized(fx, text, FX_COLS);
}

/**
 * populate out with prefix 'x' bytes, a needle marker, and suffix 'y' bytes.
 *
 * @param out destination NUL-terminated buffer
 * @param prefix number of leading filler bytes
 * @param suffix number of trailing filler bytes
 */
static void make_haystack(char* out, u64 prefix, u64 suffix) {
    memset(out, 'x', prefix);
    memcpy(out + prefix, "needle", 6);
    memset(out + prefix + 6U, 'y', suffix);
    out[prefix + 6U + suffix] = '\0';
}

/**
 * report whether the latest status message starts with prefix.
 *
 * @param fx initialized editor fixture
 * @param prefix expected leading message substring
 * @return true when the message begins with prefix
 */
static bool message_starts_with(const Fx* fx, const char* prefix) {
    ByteSlice msg = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(prefix);
    return msg.len >= want.len && slice_eq(slice_take(msg, want.len), want);
}

/**
 * report whether the workspace last search pattern equals expect.
 *
 * @param fx initialized editor fixture
 * @param expect expected null-terminated pattern string
 * @return true when a pattern is recorded and matches expect
 */
static bool last_pattern_is(const Fx* fx, const char* expect) {
    return fx->ws->last_search.has_pattern
           && slice_eq(byte_buffer_slice(fx->ws->last_search.pattern), slice_from_cstr(expect));
}

/**
 * drive all active background jobs until none remain and return executed slice count.
 *
 * @param fx initialized editor fixture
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
 * verify confirming a forward search selects the match and stores the pattern.
 */
static void test_forward_confirm(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/foo");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_SEARCH_FWD);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx.ws->view_dims.reserved_rows == 0);
    FX_SELS(&fx, fwd(8, 11));
    TEST_ASSERT(last_pattern_is(&fx, "foo"));
    TEST_ASSERT(fx.ws->last_search.dir == REGEX_DIR_FORWARD);
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('/'), 0, "foo"));
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    fx_destroy(&fx);
}

/**
 * verify confirming a backward search yields a backward selection and direction.
 */
static void test_backward_confirm(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 0, fwd(16, 17));
    keys(&fx, "?foo<CR>");
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_COMMAND);
    FX_SELS(&fx, bwd(8, 11));
    TEST_ASSERT(fx.ws->last_search.dir == REGEX_DIR_BACKWARD);
    fx_destroy(&fx);
}

/**
 * verify a numeric count before search selects the nth matching occurrence.
 */
static void test_count_nth_match(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "2/foo<CR>");
    FX_SELS(&fx, fwd(16, 19));
    fx_destroy(&fx);
}

/**
 * verify incremental search preview updates with typing, backspace, and escape.
 */
static void test_preview_keystrokes(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/b");
    FX_SELS(&fx, fwd(4, 5));
    keys(&fx, "a");
    FX_SELS(&fx, fwd(4, 6));
    keys(&fx, "z");
    FX_SELS(&fx, fwd(12, 15));
    keys(&fx, "<BS>");
    FX_SELS(&fx, fwd(4, 6));
    keys(&fx, "<BS><BS>");
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    keys(&fx, "qq");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/**
 * verify cancelling search restores selections, primary index, mode, and pattern state.
 */
static void test_cancel_restores(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 1, fwd(0, 3), fwd(8, 9));
    fx_view(&fx)->anchor = (ScrollAnchor){ .top_line_byte = 0, .top_visual_row = 0 };
    keys(&fx, "/baz");
    FX_SELS(&fx, fwd(12, 15));
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx.ws->view_dims.reserved_rows == 0);
    FX_SELS(&fx, fwd(0, 3), fwd(8, 9));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    TEST_ASSERT(!fx.ws->last_search.has_pattern);

    keys(&fx, "?baz<C-c>");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 9));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);

    keys(&fx, "v/baz");
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 2);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    FX_SELS(&fx, fwd(0, 3), fwd(8, 9));
    fx_destroy(&fx);
}

/**
 * verify preview scrolls to reveal matches and cancellation restores scroll anchor.
 */
static void test_preview_scroll_anchor(void) {
    char text[1024];
    u64 pos = 0;
    for (u32 line = 0; line < 60; line += 1U) {
        memcpy(text + pos, "row\n", 4);
        pos += 4U;
    }
    memcpy(text + pos, "needle\n", 8);
    Fx fx = { 0 };
    sfx_init(&fx, text);
    fx_render(&fx);
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte == 0);
    keys(&fx, "/[n]eedle");
    fx_render(&fx);
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte > 0);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx_view(&fx)->anchor.top_line_byte == 0);
    TEST_ASSERT(fx_view(&fx)->anchor.top_visual_row == 0);
    fx_render(&fx);
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/**
 * verify search and command prompt glyphs and cursor placement on the prompt row.
 */
static void test_prompt_glyph_cursor(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/ab");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, "/ab"));
    TEST_ASSERT(fx.cursor.visible && fx.cursor.row == FX_ROWS - 1U && fx.cursor.col == 3);
    keys(&fx, "<Esc>?q");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, "?q"));
    keys(&fx, "<Esc>:");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, FX_ROWS - 1U, ":"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_COMMAND);
    fx_destroy(&fx);
}

/**
 * verify tab completion is ignored inside search prompts.
 */
static void test_prompt_ignores_tab(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/q<Tab>");
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) == 1);
    TEST_ASSERT(!fx.ws->prompt.completing);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * verify invalid regex patterns stay silent during preview and report on enter.
 */
static void test_invalid_pattern(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/(");
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);
    keys(&fx, "foo");
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(message_starts_with(&fx, "invalid pattern: unclosed group (at byte "));
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(!fx.ws->last_search.has_pattern);
    keys(&fx, "/foo<CR>/*<CR>");
    TEST_ASSERT(message_starts_with(&fx, "invalid pattern: nothing to repeat"));
    TEST_ASSERT(last_pattern_is(&fx, "foo"));
    FX_SELS(&fx, fwd(8, 11));
    fx_destroy(&fx);
}

/**
 * verify submitting an empty search pattern reuses the last search pattern.
 */
static void test_empty_reuses_last(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/<CR>");
    TEST_ASSERT(fx_message_is(&fx, "no previous search pattern"));
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);

    keys(&fx, "/foo<CR>");
    FX_SELS(&fx, fwd(8, 11));
    keys(&fx, "/<CR>");
    FX_SELS(&fx, fwd(16, 19));
    TEST_ASSERT(last_pattern_is(&fx, "foo"));
    keys(&fx, "?<CR>");
    FX_SELS(&fx, bwd(8, 11));
    TEST_ASSERT(fx.ws->last_search.dir == REGEX_DIR_BACKWARD);
    fx_destroy(&fx);
}

/**
 * verify n and N follow or invert the recorded search direction.
 */
static void test_repeat_direction(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/foo<CR>");
    FX_SELS(&fx, fwd(8, 11));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(16, 19));
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);
    keys(&fx, "N");
    FX_SELS(&fx, bwd(8, 11));
    keys(&fx, "N");
    FX_SELS(&fx, bwd(0, 3));
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);
    keys(&fx, "n");
    FX_SELS(&fx, fwd(8, 11));
    TEST_ASSERT(fx.ws->last_search.dir == REGEX_DIR_FORWARD);

    keys(&fx, "?bar<CR>");
    FX_SELS(&fx, bwd(4, 7));
    keys(&fx, "n");
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    FX_SELS(&fx, bwd(4, 7));
    keys(&fx, "N");
    FX_SELS(&fx, fwd(4, 7));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    fx_destroy(&fx);
}

/**
 * verify wraparound and no-match status messages are emitted as expected.
 */
static void test_wrap_no_match(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    FX_SET(&fx, 0, fwd(16, 19));
    keys(&fx, "/foo<CR>");
    FX_SELS(&fx, fwd(0, 3));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    keys(&fx, "/zzz<CR>");
    TEST_ASSERT(fx_message_is(&fx, "no match"));
    FX_SELS(&fx, fwd(0, 3));
    TEST_ASSERT(last_pattern_is(&fx, "zzz"));
    keys(&fx, "n");
    TEST_ASSERT(fx_message_is(&fx, "no match"));
    keys(&fx, "N");
    TEST_ASSERT(fx_message_is(&fx, "no match"));
    FX_SELS(&fx, fwd(0, 3));
    fx_destroy(&fx);
}

/**
 * verify repeating search without a prior pattern reports an error message.
 */
static void test_repeat_no_pattern(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "n");
    TEST_ASSERT(fx_message_is(&fx, "no previous search pattern"));
    keys(&fx, "N");
    TEST_ASSERT(fx_message_is(&fx, "no previous search pattern"));
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/**
 * verify numeric counts apply to repeated forward and backward search with wrapping.
 */
static void test_counts_repeat_wrap(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/foo<CR>");
    FX_SELS(&fx, fwd(8, 11));
    keys(&fx, "2n");
    FX_SELS(&fx, fwd(0, 3));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    keys(&fx, "2N");
    FX_SELS(&fx, bwd(8, 11));
    fx_destroy(&fx);
}

/**
 * verify repeating search in normal mode collapses multiple selections to the match.
 */
static void test_normal_repeat_collapse(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/foo<CR>");
    FX_SET(&fx, 1, fwd(0, 1), fwd(4, 5));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(8, 11));
    fx_destroy(&fx);
}

/**
 * verify searching and repeating in select mode accumulates distinct match selections.
 */
static void test_select_adds_sels(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "v/foo<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    FX_SELS(&fx, fwd(0, 1), fwd(8, 11));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    keys(&fx, "n");
    FX_SELS(&fx, fwd(0, 1), fwd(8, 11), fwd(16, 19));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 2);
    keys(&fx, "N");
    FX_SELS(&fx, fwd(0, 1), bwd(8, 11), fwd(16, 19));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    keys(&fx, "n");
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 2);
    keys(&fx, "2n");
    FX_SELS(&fx, fwd(0, 3), fwd(8, 11), fwd(16, 19));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    fx_destroy(&fx);
}

/**
 * verify select-mode preview preserves existing selections and cancels cleanly.
 */
static void test_select_preview_keeps(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "v/ba");
    FX_SELS(&fx, fwd(0, 1), fwd(4, 6));
    keys(&fx, "z");
    FX_SELS(&fx, fwd(0, 1), fwd(12, 15));
    keys(&fx, "<C-c>");
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    fx_destroy(&fx);
}

/**
 * verify zero-width matches always advance across buffer boundaries and wraparound.
 */
static void test_empty_always_advances(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "abc");
    keys(&fx, "/x*<CR>");
    FX_SELS(&fx, fwd(1, 2));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "n");
    FX_SELS(&fx, pt(3));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    keys(&fx, "N");
    FX_SELS(&fx, pt(3));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    keys(&fx, "N");
    FX_SELS(&fx, bwd(2, 3));
    keys(&fx, "N");
    FX_SELS(&fx, bwd(1, 2));
    keys(&fx, "N");
    FX_SELS(&fx, bwd(0, 1));
    fx_destroy(&fx);
}

/**
 * verify counted repeats advance across mixed empty and non-empty matches.
 */
static void test_empty_count_forward(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "abcdef");
    keys(&fx, "/^|c<CR>");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "2n");
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/**
 * verify star search escapes all regex metacharacters from the active selection.
 */
static void test_star_escapes_meta(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "(x)[y]{z}|^$\\+?*. (x)[y]{z}|^$\\+?*.");
    FX_SET(&fx, 0, fwd(0, 17));
    keys(&fx, "*");
    TEST_ASSERT(last_pattern_is(&fx, "\\(x\\)\\[y\\]\\{z\\}\\|\\^\\$\\\\\\+\\?\\*\\."));
    TEST_ASSERT(fx.ws->last_search.dir == REGEX_DIR_FORWARD);
    FX_SELS(&fx, fwd(0, 17));
    TEST_ASSERT(message_starts_with(&fx, "/\\(x\\)"));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(18, 35));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(0, 17));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    fx_destroy(&fx);
}

/**
 * verify star forces forward plain-text matching and rejects empty point selections.
 */
static void test_star_forces_forward(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "a.b a.b axb");
    keys(&fx, "?zzz<CR>");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "*");
    TEST_ASSERT(last_pattern_is(&fx, "a\\.b"));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(4, 7));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(0, 3));
    FX_SET(&fx, 0, pt(2));
    keys(&fx, "*");
    TEST_ASSERT(fx_message_is(&fx, "no selection to search for"));
    fx_destroy(&fx);
}

/**
 * verify star escapes invalid UTF-8 bytes while preserving valid multibyte text.
 */
static void test_star_invalid_bytes(void) {
    Fx fx = { 0 };
    sfx_init(
        &fx, "a\xFF"
             "b\xFF"
             "c\xC3\xA9"
    );
    FX_SET(&fx, 0, fwd(1, 2));
    keys(&fx, "*");
    TEST_ASSERT(last_pattern_is(&fx, "\\xFF"));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(3, 4));
    FX_SET(&fx, 0, fwd(0, 2));
    keys(&fx, "*");
    TEST_ASSERT(last_pattern_is(&fx, "a\\xFF"));
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "*");
    TEST_ASSERT(last_pattern_is(&fx, "c\xC3\xA9"));
    keys(&fx, "n");
    FX_SELS(&fx, fwd(4, 7));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    fx_destroy(&fx);
}

/**
 * verify the slash register mirrors the last recorded search pattern.
 */
static void test_register_mirrors(void) {
    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, "/bar<CR>");
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('/'), 0, "bar"));
    TEST_ASSERT(reg_count(&fx.ws->regs, fx_reg('/')) == 1);
    keys(&fx, "y");
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('+'), 0, "bar"));
    FX_SET(&fx, 0, fwd(8, 9));
    keys(&fx, "*");
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('/'), 0, "f"));
    fx_destroy(&fx);
}

/**
 * verify forward and backward search match across fragmented piece tree edits.
 */
static void test_spans_fragmented(void) {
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
            buf, (BufferApplySpec){ .offset = 1, .text = slice_from_cstr("-") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .offset = 1, .delete_length = 1 }, nullptr)
        == STATUS_OK
    );
    FX_TEXT(&fx, "foobar foo");
    keys(&fx, "/o.ar f<CR>");
    FX_SELS(&fx, fwd(2, 8));
    keys(&fx, "?o+b<CR>");
    FX_SELS(&fx, bwd(1, 4));
    fx_destroy(&fx);
}

/**
 * verify tiny job step budgets suspend, advance progress percentage, and match fast search.
 */
static void test_tiny_budget_job(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx slow = { 0 };
    sfx_init_sized(&slow, text, WIDE_COLS);
    slow.ws->timing.job_step_bytes = 16;
    keys(&slow, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(slow.ws));
    FX_SELS(&slow, fwd(0, 1));
    TEST_ASSERT(slow.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(last_pattern_is(&slow, "[n]eedle"));

    TEST_ASSERT(editor_run_jobs(slow.ws, slow.now, UINT64_MAX) == STATUS_OK);
    u32 early = job_progress_percent(slow.ws);
    TEST_ASSERT(editor_has_jobs(slow.ws));
    for (u32 index = 0; index < 6U; index += 1U) {
        TEST_ASSERT(editor_run_jobs(slow.ws, slow.now, UINT64_MAX) == STATUS_OK);
    }
    u32 later = job_progress_percent(slow.ws);
    TEST_ASSERT(editor_has_jobs(slow.ws));
    TEST_ASSERT(later > early);
    fx_render(&slow);
    TEST_ASSERT(fx_status_contains(&slow, "searching"));
    TEST_ASSERT(fx_status_contains(&slow, "%"));

    u32 slices = run_to_completion(&slow);
    TEST_ASSERT(slices > 3);
    FX_SELS(&slow, fwd(HAYSTACK_NEEDLE_POS, HAYSTACK_NEEDLE_POS + 6U));
    fx_render(&slow);
    TEST_ASSERT(!fx_status_contains(&slow, "searching"));

    Fx fast = { 0 };
    sfx_init_sized(&fast, text, WIDE_COLS);
    keys(&fast, "/[n]eedle<CR>");
    TEST_ASSERT(!editor_has_jobs(fast.ws));
    TEST_ASSERT(sel_set_equal(fx_view(&fast)->sel, fx_view(&slow)->sel));
    fx_destroy(&fast);
    fx_destroy(&slow);
}

/**
 * verify a suspended backward search job completes with wraparound notification.
 */
static void test_suspended_backward(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    FX_SET(&fx, 0, fwd(10, 11));
    keys(&fx, "?[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    run_to_completion(&fx);
    FX_SELS(&fx, bwd(HAYSTACK_NEEDLE_POS, HAYSTACK_NEEDLE_POS + 6U));
    TEST_ASSERT(fx_message_is(&fx, "search wrapped"));
    fx_destroy(&fx);
}

/**
 * verify Ctrl-C cancels running search jobs in normal and select modes.
 */
static void test_ctrl_c_cancels(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    keys(&fx, "<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "cancelled"));
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    FX_SELS(&fx, fwd(0, 1));

    keys(&fx, "n");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    keys(&fx, "v<C-c>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    keys(&fx, "<C-c>");
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);
    fx_destroy(&fx);
}

/**
 * verify starting a new search supersedes an in-flight search job.
 */
static void test_new_replaces_job(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    fx.ws->timing.job_step_bytes = JOB_BYTES_UNLIMITED;
    keys(&fx, "/yy<CR>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    FX_SELS(&fx, fwd(HAYSTACK_NEEDLE_POS + 6U, HAYSTACK_NEEDLE_POS + 8U));
    fx_destroy(&fx);
}

/**
 * verify preview search jobs suspend, apply on completion, and cancel on escape.
 */
static void test_preview_job_applies(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "/[n]eedle");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    FX_SELS(&fx, fwd(0, 1));
    run_to_completion(&fx);
    FX_SELS(&fx, fwd(HAYSTACK_NEEDLE_POS, HAYSTACK_NEEDLE_POS + 6U));
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    keys(&fx, "x");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    keys(&fx, "<Esc>");
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/**
 * split the focused view vertically and move focus to the new sibling view.
 *
 * @param fx initialized editor fixture
 * @param first output receiving the original focused view identifier
 * @param second output receiving the newly created view identifier
 */
static void split_second_view(Fx* fx, ViewId* first, ViewId* second) {
    *first = session_focus(fx->ws->session);
    TEST_ASSERT(ws_split(fx->ws, *first, SPLIT_VERTICAL, BUFFER_NULL, second) == STATUS_OK);
    ws_focus_view(fx->ws, *second);
}

/**
 * verify in-flight search job match offsets track edits and undos from another view.
 */
static void test_job_other_view(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    for (u32 index = 0; index < 3U; index += 1U) {
        TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    }
    ViewId first = VIEW_NULL;
    ViewId second = VIEW_NULL;
    split_second_view(&fx, &first, &second);
    keys(&fx, "iQQ<Esc>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(view_id_eq(fx.ws->job.view, first));
    while (editor_has_jobs(fx.ws)) {
        TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    }
    const View* view = ws_view_const(fx.ws, first);
    TEST_ASSERT(sel_set_count(view->sel) == 1);
    Selection got = sel_set_items(view->sel)[0];
    TEST_ASSERT(got.anchor == HAYSTACK_NEEDLE_POS + 2U && got.head == HAYSTACK_NEEDLE_POS + 8U);

    ws_focus_view(fx.ws, first);
    FX_SET(&fx, 0, fwd(0, 1));
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(editor_run_jobs(fx.ws, fx.now, UINT64_MAX) == STATUS_OK);
    ws_focus_view(fx.ws, second);
    keys(&fx, "u");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    run_to_completion(&fx);
    got = sel_set_items(ws_view_const(fx.ws, first)->sel)[0];
    TEST_ASSERT(got.anchor == HAYSTACK_NEEDLE_POS && got.head == HAYSTACK_NEEDLE_POS + 6U);
    fx_destroy(&fx);
}

/**
 * verify in-flight search job match offsets track edits made in the same view.
 */
static void test_job_same_view(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    keys(&fx, "iZZZ<Esc>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    run_to_completion(&fx);
    FX_SELS(&fx, fwd(HAYSTACK_NEEDLE_POS + 3U, HAYSTACK_NEEDLE_POS + 9U));
    fx_destroy(&fx);
}

/**
 * verify closing the owning view or rebinding its buffer cancels the active search job.
 */
static void test_close_cancels_job(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    ViewId first = VIEW_NULL;
    ViewId second = VIEW_NULL;
    split_second_view(&fx, &first, &second);
    TEST_ASSERT(editor_has_jobs(fx.ws));
    TEST_ASSERT(ws_close_view(fx.ws, first) == STATUS_OK);
    TEST_ASSERT(!editor_has_jobs(fx.ws));

    keys(&fx, "n");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx.ws, &other) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), other) == STATUS_OK);
    TEST_ASSERT(!editor_has_jobs(fx.ws));
    fx_destroy(&fx);
}

/**
 * verify an in-flight search job survives edits that delete its original starting range.
 */
static void test_job_deleted_origin(void) {
    char text[512];
    make_haystack(text, HAYSTACK_NEEDLE_POS, 100);
    Fx fx = { 0 };
    sfx_init_sized(&fx, text, WIDE_COLS);
    fx.ws->timing.job_step_bytes = 16;
    FX_SET(&fx, 0, fwd(50, 60));
    keys(&fx, "/[n]eedle<CR>");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    keys(&fx, "d");
    TEST_ASSERT(editor_has_jobs(fx.ws));
    run_to_completion(&fx);
    FX_SELS(&fx, fwd(HAYSTACK_NEEDLE_POS - 10U, HAYSTACK_NEEDLE_POS - 4U));
    fx_destroy(&fx);
}

/**
 * verify all search actions resolve by name and can be bound via :map.
 */
static void test_actions_bindable(void) {
    Action action = ACT_NONE;
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("search_forward"), &action));
    TEST_ASSERT(action == ACT_SEARCH_FORWARD);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("search_backward"), &action));
    TEST_ASSERT(action == ACT_SEARCH_BACKWARD);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("search_next"), &action));
    TEST_ASSERT(action == ACT_SEARCH_NEXT);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("search_prev"), &action));
    TEST_ASSERT(action == ACT_SEARCH_PREV);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("search_selection"), &action));
    TEST_ASSERT(action == ACT_SEARCH_SELECTION);
    TEST_ASSERT(keymap_action_from_name(slice_from_cstr("cancel"), &action));
    TEST_ASSERT(action == ACT_CANCEL);

    Fx fx = { 0 };
    sfx_init(&fx, WORDS);
    keys(&fx, ":map normal g search_forward<CR>");
    keys(&fx, "g");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_SEARCH_FWD);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * verify search trigger characters insert literally while in insert mode.
 */
static void test_insert_slash_text(void) {
    Fx fx = { 0 };
    sfx_init(&fx, "ab");
    keys(&fx, "i/n*?<Esc>");
    FX_TEXT(&fx, "/n*?ab");
    TEST_ASSERT(!fx.ws->last_search.has_pattern);
    fx_destroy(&fx);
}

/**
 * verify cancelling a prompt keeps the view inside text that got shorter since it opened.
 */
static void test_cancel_shrunk(void) {
    Fx fx;
    sfx_init(&fx, "one\ntwo\nthree\nfour");
    View* view = ws_focused_view(fx.ws);
    view->anchor.top_line_byte = 14U;
    TEST_ASSERT(sel_set_assign_single(view->sel, sel_point(4U)) == STATUS_OK);
    keys(&fx, "/");
    Buffer* buffer = ws_slot_mut(fx.ws, view->buffer)->buf;
    BufferApplySpec spec = { .delete_length = 18U, .text = slice_from_cstr("x\na\xC3\xA9") };
    TEST_ASSERT(buffer_apply_edit(buffer, spec, nullptr) == STATUS_OK);
    keys(&fx, "<Esc>");
    TEST_ASSERT(view->anchor.top_line_byte == 2U);
    TEST_ASSERT(sel_set_primary(view->sel).head == 3U);
    fx_destroy(&fx);
}

/**
 * repeat a search in select mode while the workspace runs out of memory.
 *
 * @param point number of allocations to allow before failing
 * @return execution status of the repeated search
 */
static ExecStatus extend_oom(u64 point) {
    FaultAllocator fault = { 0 };
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec open = { .rows = FX_ROWS, .cols = FX_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, open, &fx.ws) == STATUS_OK);
    const BufferApplySpec fill = { .text = slice_from_cstr("o o o o o o o o o o o o o o o o o o") };
    TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    fx.ws->timing.job_immediate_ns = UINT64_MAX;
    keys(&fx, "/o<CR>v12");
    const SelectionSet* before = fx_view(&fx)->sel;
    TEST_ASSERT(sel_set_count(before) == 1U);
    const InputEvent event = {
        .kind = INPUT_EVENT_KEY,
        .as.key = { .code = KEY_CODEPOINT, .codepoint = 'n' },
    };
    fault_allocator_arm(&fault, point);
    const ExecStatus status = editor_handle_event(fx.ws, &event, fx.now, fx.frame);
    fault_allocator_disarm(&fault);
    const SelectionSet* after = fx_view(&fx)->sel;
    TEST_ASSERT(sel_set_is_normalized(after));
    TEST_ASSERT(sel_set_count(after) == 1U || sel_set_count(after) == 13U);
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    return status;
}

/**
 * verify adding search matches to the selections is all or nothing when memory runs out.
 */
static void test_extend_oom(void) {
    u64 point = 0U;
    while (extend_oom(point) != STATUS_OK) {
        point += 1U;
        TEST_ASSERT(point < SEARCH_OOM_POINTS);
    }
    TEST_ASSERT(point > 0U);
}

/**
 * run all interactive search and job integration tests.
 *
 * @return zero on success
 */
int main(void) {
    static const TestCase cases[] = {
        { "forward_confirm_replaces_selection", test_forward_confirm },
        { "backward_confirm_yields_backward_selection", test_backward_confirm },
        { "count_before_search_picks_nth_match", test_count_nth_match },
        { "preview_follows_each_keystroke", test_preview_keystrokes },
        { "cancel_restores_selections_mode_and_scroll", test_cancel_restores },
        { "preview_scrolls_and_cancel_restores_anchor", test_preview_scroll_anchor },
        { "prompt_glyph_and_cursor", test_prompt_glyph_cursor },
        { "search_prompt_ignores_tab_completion", test_prompt_ignores_tab },
        { "invalid_pattern_previews_nothing_and_reports_on_enter", test_invalid_pattern },
        { "empty_pattern_reuses_last_search", test_empty_reuses_last },
        { "repeat_direction_semantics", test_repeat_direction },
        { "wrap_and_no_match_messages", test_wrap_no_match },
        { "repeat_without_pattern_reports", test_repeat_no_pattern },
        { "counts_repeat_and_wrap", test_counts_repeat_wrap },
        { "normal_mode_repeat_collapses_to_match", test_normal_repeat_collapse },
        { "select_mode_adds_selections", test_select_adds_sels },
        { "select_mode_preview_keeps_other_selections", test_select_preview_keeps },
        { "empty_matches_always_advance", test_empty_always_advances },
        { "empty_match_count_walks_forward", test_empty_count_forward },
        { "star_escapes_metacharacters", test_star_escapes_meta },
        { "star_forces_forward_and_plain_text", test_star_forces_forward },
        { "star_escapes_invalid_bytes", test_star_invalid_bytes },
        { "search_register_mirrors_last_pattern", test_register_mirrors },
        { "search_spans_fragmented_pieces", test_spans_fragmented },
        { "tiny_budget_suspends_reports_progress_and_completes", test_tiny_budget_job },
        { "suspended_backward_search_completes_with_wrap", test_suspended_backward },
        { "ctrl_c_cancels_running_job", test_ctrl_c_cancels },
        { "new_search_replaces_running_job", test_new_replaces_job },
        { "preview_job_suspends_then_applies", test_preview_job_applies },
        { "job_positions_follow_edits_from_another_view", test_job_other_view },
        { "job_positions_follow_edits_in_same_view", test_job_same_view },
        { "closing_view_or_buffer_cancels_job", test_close_cancels_job },
        { "job_survives_edits_that_delete_its_origin", test_job_deleted_origin },
        { "search_actions_are_bindable_by_name", test_actions_bindable },
        { "insert_mode_slash_is_text", test_insert_slash_text },
        { "extend_oom", test_extend_oom },
        { "cancel_after_text_shrinks", test_cancel_shrunk },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
