/*
 * author: Walter Linhares
 * created: 2026-11-19
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/filter.h"
#include "editor/keymap.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>

constexpr uint64_t FILTER_TEST_GUARD_NS = 10ULL * 1000000000ULL;
constexpr int32_t FILTER_TEST_POLL_MS = 20;
constexpr uint16_t FILTER_TEST_COLS = 120;
constexpr uint32_t FILTER_TEST_POLL_CAP = 3U * FILTER_JOBS_MAX;

static void ffx_init(Fx* fx, const char* text) {
    fx_init_sized(fx, text, FX_ROWS, FILTER_TEST_COLS);
    fx->ws->options.filter_jobs = 4;
}

static FilterTarget* ffx_target(Fx* fx, uint64_t index) {
    return &((FilterTarget*)byte_buffer_mutable_data(fx->ws->filter.targets))[index];
}

static void pump(Fx* fx) {
    PollEntry fds[FILTER_TEST_POLL_CAP];
    uint32_t count = editor_poll_fds(fx->ws, fds, FILTER_TEST_POLL_CAP);
    int32_t timeout = editor_poll_timeout_ms(fx->ws);
    bool expired = false;
    TEST_ASSERT(
        poll_wait(fds, count, timeout < 0 ? FILTER_TEST_POLL_MS : timeout, &expired) == STATUS_OK
    );
    bool changed = false;
    TEST_ASSERT(editor_handle_poll(fx->ws, fds, count, &changed) == STATUS_OK);
}

static void drain(Fx* fx) {
    uint64_t start = fs_monotonic_ns();
    while (editor_has_filter(fx->ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        pump(fx);
    }
}

static void pump_until_phase(Fx* fx, FilterPhase phase) {
    uint64_t start = fs_monotonic_ns();
    while (fx->ws->filter.phase != phase) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        pump(fx);
    }
}

static bool process_gone(int32_t pid) {
    return kill((pid_t)pid, 0) != 0 && errno == ESRCH;
}

static bool message_has(const Fx* fx, const char* prefix) {
    ByteSlice msg = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(prefix);
    return msg.len >= want.len && slice_eq(slice_take(msg, want.len), want);
}

static void test_pipe_uppercases_every_selection_in_one_undo(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\ndef\nghi\n");
    FX_SET(&fx, 1, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    keys(&fx, "|");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && fx.ws->prompt.kind == PROMPT_PIPE);
    keys(&fx, "tr a-z A-Z<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(editor_has_filter(fx.ws));
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "filtering 0/3"));
    drain(&fx);
    FX_TEXT(&fx, "ABC\nDEF\nGHI\n");
    FX_SELS(&fx, fwd(0, 3), fwd(4, 7), fwd(8, 11));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    TEST_ASSERT(message_has(&fx, "filtered 3 selections"));
    keys(&fx, "u");
    FX_TEXT(&fx, "abc\ndef\nghi\n");
    keys(&fx, "U");
    FX_TEXT(&fx, "ABC\nDEF\nGHI\n");
    fx_destroy(&fx);
}

static void test_pipe_sort_whole_buffer(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "pear\napple\nfig\n");
    keys(&fx, "%|sort<CR>");
    drain(&fx);
    FX_TEXT(&fx, "apple\nfig\npear\n");
    FX_SELS(&fx, fwd(0, 15));
    fx_destroy(&fx);
}

static void test_pipe_works_from_select_mode_and_returns_to_it(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc def\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "v|tr a-z A-Z<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    drain(&fx);
    FX_TEXT(&fx, "ABC def\n");
    fx_destroy(&fx);
}

static void test_insert_and_append_output(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "ab\ncd\n");
    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 5));
    keys(&fx, "!echo X<CR>");
    drain(&fx);
    FX_TEXT(&fx, "X\nab\nX\ncd\n");
    FX_SELS(&fx, fwd(0, 2), fwd(5, 7));
    keys(&fx, "u");
    FX_TEXT(&fx, "ab\ncd\n");

    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 5));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_ALT, '!');
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_APPEND_OUTPUT);
    keys(&fx, "printf '<'<CR>");
    drain(&fx);
    FX_TEXT(&fx, "ab<\ncd<\n");
    FX_SELS(&fx, fwd(2, 3), fwd(6, 7));
    fx_destroy(&fx);
}

static void test_insert_output_uses_empty_stdin(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "ab\n");
    FX_SET(&fx, 0, fwd(0, 2));
    keys(&fx, "!cat; echo end<CR>");
    drain(&fx);
    FX_TEXT(&fx, "end\nab\n");
    fx_destroy(&fx);
}

static void test_ex_commands(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "ab\n");
    FX_SET(&fx, 0, fwd(0, 2));
    keys(&fx, ":pipe tr a-z A-Z<CR>");
    drain(&fx);
    FX_TEXT(&fx, "AB\n");
    FX_SET(&fx, 0, fwd(0, 2));
    keys(&fx, ":insert-output echo 1<CR>");
    drain(&fx);
    FX_TEXT(&fx, "1\nAB\n");
    FX_SET(&fx, 0, fwd(2, 4));
    keys(&fx, ":append-output echo \"two words\" | tr -d '\"'<CR>");
    drain(&fx);
    FX_TEXT(&fx, "1\nABtwo words\n\n");
    fx_destroy(&fx);
}

static void test_set_filter_jobs(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "x\n");
    TEST_ASSERT(fx.ws->options.filter_jobs >= 1U);
    keys(&fx, ":set filter_jobs 7<CR>");
    TEST_ASSERT(fx.ws->options.filter_jobs == 7U);
    keys(&fx, ":set filter_jobs 0<CR>");
    TEST_ASSERT(fx.ws->options.filter_jobs == 7U);
    keys(&fx, ":set filter_jobs 129<CR>");
    TEST_ASSERT(fx.ws->options.filter_jobs == 7U);
    keys(&fx, ":set filter_jobs abc<CR>");
    TEST_ASSERT(fx.ws->options.filter_jobs == 7U);
    fx_destroy(&fx);
}

static void test_filter_jobs_one_serializes_children(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\nc\nd\ne\nf\n");
    fx.ws->options.filter_jobs = 1;
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3), fwd(4, 5), fwd(6, 7), fwd(8, 9), fwd(10, 11));
    keys(&fx, "|sleep 0.02; tr a-z A-Z<CR>");
    uint64_t start = fs_monotonic_ns();
    while (editor_has_filter(fx.ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        TEST_ASSERT(fx.ws->filter.live <= 1U);
        pump(&fx);
    }
    FX_TEXT(&fx, "A\nB\nC\nD\nE\nF\n");
    fx_destroy(&fx);
}

static void test_filter_jobs_cap_allows_parallelism(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\nc\nd\n");
    fx.ws->options.filter_jobs = 3;
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3), fwd(4, 5), fwd(6, 7));
    keys(&fx, "|sleep 0.1; cat<CR>");
    TEST_ASSERT(fx.ws->filter.live == 3U);
    drain(&fx);
    FX_TEXT(&fx, "a\nb\nc\nd\n");
    fx_destroy(&fx);
}

static void test_failure_discards_batch_and_shows_stderr(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\ndef\n");
    FX_SET(&fx, 0, fwd(0, 3), fwd(4, 7));
    UndoId before = undo_tree_current(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "|echo boom >&2; exit 3<CR>");
    drain(&fx);
    FX_TEXT(&fx, "abc\ndef\n");
    FX_SELS(&fx, fwd(0, 3), fwd(4, 7));
    TEST_ASSERT(undo_tree_current(buffer_undo_tree(fx_buf(&fx))).raw == before.raw);
    TEST_ASSERT(fx_message_is(&fx, "filter failed (exit 3): boom"));
    fx_destroy(&fx);
}

static void test_one_failing_child_discards_successful_outputs(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "ok\nbad\nok\n");
    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 6), fwd(7, 9));
    keys(&fx, "|read w; if [ $w = bad ]; then echo nope >&2; exit 1; fi; echo $w$w<CR>");
    drain(&fx);
    FX_TEXT(&fx, "ok\nbad\nok\n");
    TEST_ASSERT(fx_message_is(&fx, "filter failed (exit 1): nope"));
    fx_destroy(&fx);
}

static void test_signal_and_spawn_style_failures(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "|kill -9 $$<CR>");
    drain(&fx);
    FX_TEXT(&fx, "abc\n");
    TEST_ASSERT(fx_message_is(&fx, "filter killed by signal 9"));
    keys(&fx, "|nonexistent_command_xyz<CR>");
    drain(&fx);
    FX_TEXT(&fx, "abc\n");
    TEST_ASSERT(message_has(&fx, "filter failed (exit 127)"));
    fx_destroy(&fx);
}

static void test_ctrl_c_cancels_whole_batch(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\nc\n");
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3), fwd(4, 5));
    keys(&fx, "|sleep 10; cat<CR>");
    TEST_ASSERT(fx.ws->filter.live == 3U);
    int32_t pids[3];
    for (uint64_t i = 0; i < 3U; i += 1U) {
        pids[i] = process_pid(ffx_target(&fx, i)->proc);
    }
    uint64_t start = fs_monotonic_ns();
    keys(&fx, "<C-c>");
    TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "cancelled"));
    for (uint64_t i = 0; i < 3U; i += 1U) {
        TEST_ASSERT(process_gone(pids[i]));
    }
    FX_TEXT(&fx, "a\nb\nc\n");
    fx_destroy(&fx);
}

static void test_second_filter_is_rejected_while_running(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "|sleep 0.1; tr a-z A-Z<CR>");
    keys(&fx, "|");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(message_has(&fx, "filter already running"));
    keys(&fx, ":pipe cat<CR>");
    TEST_ASSERT(message_has(&fx, "filter already running"));
    drain(&fx);
    FX_TEXT(&fx, "ABC\n");
    fx_destroy(&fx);
}

static void test_prompt_cancel_and_empty_command(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "|sort<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    TEST_ASSERT(fx.ws->view_dims.reserved_rows == 0);
    keys(&fx, "|<CR>");
    TEST_ASSERT(!editor_has_filter(fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "no command"));
    keys(&fx, "!x<C-c>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    FX_TEXT(&fx, "abc\n");
    fx_destroy(&fx);
}

static void test_insert_before_target_in_same_view_remaps(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two three\n");
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "|sleep 0.2; tr a-z A-Z<CR>");
    keys(&fx, "iXX<Esc>");
    FX_TEXT(&fx, "one XXtwo three\n");
    drain(&fx);
    FX_TEXT(&fx, "one XXTWO three\n");
    FX_SELS(&fx, fwd(6, 9));
    fx_destroy(&fx);
}

static void test_edit_in_another_view_remaps(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two three\n");
    FX_SET(&fx, 0, fwd(4, 7));
    ViewId first = session_focus(fx.ws->session);
    keys(&fx, "|sleep 0.2; tr a-z A-Z<CR>");
    ViewId second = VIEW_NULL;
    TEST_ASSERT(
        ws_split(fx.ws, first, SPLIT_VERTICAL, fx_view_c(&fx)->buffer, &second) == STATUS_OK
    );
    FX_SET(&fx, 0, fwd(0, 0));
    keys(&fx, "iZZ<Esc>");
    FX_TEXT(&fx, "ZZone two three\n");
    drain(&fx);
    FX_TEXT(&fx, "ZZone TWO three\n");
    const View* issuing = ws_view_const(fx.ws, first);
    expect_set(issuing->sel, (Selection[]){ fwd(6, 9) }, 1);
    fx_destroy(&fx);
}

static void test_undo_before_target_remaps_through_steps(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two\n");
    FX_SET(&fx, 0, fwd(0, 0));
    keys(&fx, "iXX<Esc>");
    FX_TEXT(&fx, "XXone two\n");
    FX_SET(&fx, 0, fwd(6, 9));
    keys(&fx, "|sleep 0.2; tr a-z A-Z<CR>");
    keys(&fx, "u");
    FX_TEXT(&fx, "one two\n");
    drain(&fx);
    FX_TEXT(&fx, "one TWO\n");
    fx_destroy(&fx);
}

static void test_deleted_target_is_dropped_and_reported(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "aa\nbb\ncc\n");
    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 5), fwd(6, 8));
    keys(&fx, "|sleep 0.2; tr a-z A-Z<CR>");
    int32_t middle = process_pid(ffx_target(&fx, 1)->proc);
    FX_SET(&fx, 0, fwd(3, 5));
    keys(&fx, "d");
    FX_TEXT(&fx, "aa\n\ncc\n");
    drain(&fx);
    FX_TEXT(&fx, "AA\n\nCC\n");
    TEST_ASSERT(message_has(&fx, "filtered 2 selections, 1 target dropped"));
    TEST_ASSERT(process_gone(middle));
    fx_destroy(&fx);
}

static void test_all_targets_deleted(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "aa\n");
    FX_SET(&fx, 0, fwd(0, 2));
    keys(&fx, "|sleep 0.1; cat<CR>");
    keys(&fx, "d");
    FX_TEXT(&fx, "\n");
    drain(&fx);
    FX_TEXT(&fx, "\n");
    TEST_ASSERT(fx_message_is(&fx, "filter: all targets dropped"));
    fx_destroy(&fx);
}

static void test_insert_group_defers_application(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two\n");
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "|tr a-z A-Z<CR>");
    keys(&fx, "i");
    keys(&fx, "ab");
    TEST_ASSERT(fx_slot(&fx)->group_open);
    pump_until_phase(&fx, FILTER_READY);
    for (uint32_t i = 0; i < 3U; i += 1U) {
        pump(&fx);
    }
    TEST_ASSERT(editor_has_filter(fx.ws));
    FX_TEXT(&fx, "one abtwo\n");
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "filter pending"));
    TEST_ASSERT(editor_poll_timeout_ms(fx.ws) == -1);
    keys(&fx, "<Esc>");
    TEST_ASSERT(editor_poll_timeout_ms(fx.ws) == 0);
    pump(&fx);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    FX_TEXT(&fx, "one abTWO\n");
    keys(&fx, "u");
    FX_TEXT(&fx, "one abtwo\n");
    keys(&fx, "u");
    FX_TEXT(&fx, "one two\n");
    fx_destroy(&fx);
}

static void test_closing_buffer_cancels_batch(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    BufferId doomed = fx_view(&fx)->buffer;
    keys(&fx, "|sleep 10; cat<CR>");
    int32_t pid = process_pid(ffx_target(&fx, 0)->proc);
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx.ws, &other) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), other) == STATUS_OK);
    TEST_ASSERT(editor_has_filter(fx.ws));
    TEST_ASSERT(view_id_is_null(fx.ws->filter.view));
    TEST_ASSERT(ws_close_buffer(fx.ws, doomed, true) == STATUS_OK);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    TEST_ASSERT(process_gone(pid));
    fx_destroy(&fx);
}

static void test_buffer_without_view_discards_result(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    BufferId first = fx_view(&fx)->buffer;
    keys(&fx, "|tr a-z A-Z<CR>");
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx.ws, &other) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), other) == STATUS_OK);
    drain(&fx);
    TEST_ASSERT(fx_message_is(&fx, "filter discarded: buffer is not shown"));
    expect_text_at((uint32_t)__LINE__, ws_buffer_const(fx.ws, first)->buf, "abc\n");
    fx_destroy(&fx);
}

static void test_issuing_view_closed_still_applies(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    ViewId first = session_focus(fx.ws->session);
    keys(&fx, "|tr a-z A-Z<CR>");
    ViewId second = VIEW_NULL;
    TEST_ASSERT(
        ws_split(fx.ws, first, SPLIT_VERTICAL, fx_view_c(&fx)->buffer, &second) == STATUS_OK
    );
    TEST_ASSERT(ws_close_view(fx.ws, first) == STATUS_OK);
    TEST_ASSERT(view_id_is_null(fx.ws->filter.view));
    drain(&fx);
    FX_TEXT(&fx, "ABC\n");
    fx_destroy(&fx);
}

static void test_large_output_and_input(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "seed\n");
    FX_SET(&fx, 0, fwd(0, 4));
    keys(&fx, "|head -c 3000000 /dev/zero | tr '\\0' 'x'<CR>");
    drain(&fx);
    TEST_ASSERT(buffer_total_bytes(fx_buf(&fx)) == 3000001U);
    FX_SELS(&fx, fwd(0, 3000000));
    keys(&fx, "|wc -c<CR>");
    drain(&fx);
    keys(&fx, "u");
    TEST_ASSERT(buffer_total_bytes(fx_buf(&fx)) == 3000001U);
    keys(&fx, "%|true<CR>");
    drain(&fx);
    TEST_ASSERT(buffer_total_bytes(fx_buf(&fx)) == 0);
    fx_destroy(&fx);
}

static void test_child_that_ignores_stdin_with_large_selection(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "");
    ByteBuffer* big = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &big) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(big, 2U * 1024U * 1024U) == STATUS_OK);
    memset(byte_buffer_mutable_data(big), 'q', (size_t)byte_buffer_length(big));
    TEST_ASSERT(
        buffer_apply_edit(fx_buf(&fx), (BufferApplySpec){ .text = byte_buffer_slice(big) }, nullptr)
        == STATUS_OK
    );
    byte_buffer_destroy(big);
    FX_SET(&fx, 0, fwd(0, 2U * 1024U * 1024U));
    keys(&fx, "|echo done<CR>");
    drain(&fx);
    FX_TEXT(&fx, "done\n");
    fx_destroy(&fx);
}

static void test_snapshot_is_unaffected_by_later_edits(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc def\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "|sleep 0.1; cat; echo end<CR>");
    FX_SET(&fx, 0, fwd(1, 2));
    keys(&fx, "cZ<Esc>");
    FX_TEXT(&fx, "aZc def\n");
    drain(&fx);
    FX_TEXT(&fx, "abcend\n def\n");
    fx_destroy(&fx);
}

static void test_destroy_with_running_children(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\n");
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3));
    keys(&fx, "|sleep 10<CR>");
    int32_t pid = process_pid(ffx_target(&fx, 0)->proc);
    uint64_t start = fs_monotonic_ns();
    fx_destroy(&fx);
    TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
    TEST_ASSERT(process_gone(pid));
}

static void test_map_action_names(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, ":map normal Z pipe<CR>");
    keys(&fx, "Z");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND && fx.ws->prompt.kind == PROMPT_PIPE);
    keys(&fx, "<Esc>:map normal Y insert_output<CR>Y");
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_INSERT_OUTPUT);
    keys(&fx, "<Esc>:map normal X append_output<CR>X");
    TEST_ASSERT(fx.ws->prompt.kind == PROMPT_APPEND_OUTPUT);
    keys(&fx, "<Esc>:map normal W :pipe tr a-z A-Z<CR>W");
    drain(&fx);
    FX_TEXT(&fx, "ABC\n");
    fx_destroy(&fx);
}

static void test_completion_lists_new_commands(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    keys(&fx, ":pi<Tab>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx.ws->prompt.text), slice_from_cstr("pipe")));
    keys(&fx, "<Esc>:ins<Tab>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx.ws->prompt.text), slice_from_cstr("insert-output")));
    keys(&fx, "<Esc>:app<Tab>");
    TEST_ASSERT(slice_eq(byte_buffer_slice(fx.ws->prompt.text), slice_from_cstr("append-output")));
    keys(&fx, "<Esc>:set filter<Tab>");
    TEST_ASSERT(
        slice_eq(byte_buffer_slice(fx.ws->prompt.text), slice_from_cstr("set filter_jobs"))
    );
    fx_destroy(&fx);
}

int main(void) {
    const TestCase cases[] = {
        { "pipe_uppercases_every_selection_in_one_undo",
          test_pipe_uppercases_every_selection_in_one_undo },
        { "pipe_sort_whole_buffer", test_pipe_sort_whole_buffer },
        { "pipe_works_from_select_mode_and_returns_to_it",
          test_pipe_works_from_select_mode_and_returns_to_it },
        { "insert_and_append_output", test_insert_and_append_output },
        { "insert_output_uses_empty_stdin", test_insert_output_uses_empty_stdin },
        { "ex_commands", test_ex_commands },
        { "set_filter_jobs", test_set_filter_jobs },
        { "filter_jobs_one_serializes_children", test_filter_jobs_one_serializes_children },
        { "filter_jobs_cap_allows_parallelism", test_filter_jobs_cap_allows_parallelism },
        { "failure_discards_batch_and_shows_stderr", test_failure_discards_batch_and_shows_stderr },
        { "one_failing_child_discards_successful_outputs",
          test_one_failing_child_discards_successful_outputs },
        { "signal_and_spawn_style_failures", test_signal_and_spawn_style_failures },
        { "ctrl_c_cancels_whole_batch", test_ctrl_c_cancels_whole_batch },
        { "second_filter_is_rejected_while_running", test_second_filter_is_rejected_while_running },
        { "prompt_cancel_and_empty_command", test_prompt_cancel_and_empty_command },
        { "insert_before_target_in_same_view_remaps",
          test_insert_before_target_in_same_view_remaps },
        { "edit_in_another_view_remaps", test_edit_in_another_view_remaps },
        { "undo_before_target_remaps_through_steps", test_undo_before_target_remaps_through_steps },
        { "deleted_target_is_dropped_and_reported", test_deleted_target_is_dropped_and_reported },
        { "all_targets_deleted", test_all_targets_deleted },
        { "insert_group_defers_application", test_insert_group_defers_application },
        { "closing_buffer_cancels_batch", test_closing_buffer_cancels_batch },
        { "buffer_without_view_discards_result", test_buffer_without_view_discards_result },
        { "issuing_view_closed_still_applies", test_issuing_view_closed_still_applies },
        { "large_output_and_input", test_large_output_and_input },
        { "child_that_ignores_stdin_with_large_selection",
          test_child_that_ignores_stdin_with_large_selection },
        { "snapshot_is_unaffected_by_later_edits", test_snapshot_is_unaffected_by_later_edits },
        { "destroy_with_running_children", test_destroy_with_running_children },
        { "map_action_names", test_map_action_names },
        { "completion_lists_new_commands", test_completion_lists_new_commands },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
