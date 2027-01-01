/*
 * author: Walter Linhares
 * created: 2026-11-19
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "ex.h"
#include "fault_allocator.h"
#include "filter.h"
#include "keymap.h"
#include "selection/selection.h"
#include "selection_test_util.h"
#include "test_harness.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <errno.h>
#include <signal.h>
#include <string.h>

constexpr u64 FILTER_TEST_GUARD_NS = 10ULL * 1000000000ULL;
constexpr i32 FILTER_TEST_POLL_MS = 20;
constexpr u16 FILTER_TEST_COLS = 120;
constexpr u64 FILTER_OOM_POINTS = 200U;
constexpr u32 FILTER_TEST_POLL_CAP = 3U * FILTER_JOBS_MAX;

/**
 * initialize a filter test fixture with four parallel jobs enabled.
 *
 * @param fx fixture to initialize
 * @param text initial buffer text
 */
static void ffx_init(Fx* fx, const char* text) {
    fx_init_sized(fx, text, FX_ROWS, FILTER_TEST_COLS);
    fx->ws->options.filter_jobs = 4;
}

/**
 * return a mutable pointer to a filter target by index.
 *
 * @param fx fixture owning the active filter state
 * @param index target index within the current filter batch
 * @return mutable target pointer
 */
static FilterTarget* ffx_target(Fx* fx, u64 index) {
    return &reinterpret_cast(
        FilterTarget*, byte_buffer_mutable_data(fx->ws->filter.targets)
    )[index];
}

/**
 * wait once for editor filter fds and dispatch ready events.
 *
 * @param fx fixture owning the workspace to poll
 */
static void pump(Fx* fx) {
    PollEntry fds[FILTER_TEST_POLL_CAP];
    u32 count = editor_poll_fds(fx->ws, fds, FILTER_TEST_POLL_CAP);
    i32 timeout = editor_poll_timeout_ms(fx->ws);
    if (timeout < 0) {
        timeout = FILTER_TEST_POLL_MS;
    }
    bool expired = false;
    TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
    bool changed = false;
    TEST_ASSERT(editor_handle_poll(fx->ws, fds, count, &changed) == STATUS_OK);
}

/**
 * pump editor events until the active filter completes or times out.
 *
 * @param fx fixture owning the workspace to poll
 */
static void drain(Fx* fx) {
    u64 start = fs_monotonic_ns();
    while (editor_has_filter(fx->ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        pump(fx);
    }
}

/**
 * pump editor events until the active filter reaches the given phase.
 *
 * @param fx fixture owning the workspace to poll
 * @param phase target filter phase
 */
static void pump_until_phase(Fx* fx, FilterPhase phase) {
    u64 start = fs_monotonic_ns();
    while (fx->ws->filter.phase != phase) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        pump(fx);
    }
}

/**
 * check whether a child process id no longer exists.
 *
 * @param pid process id to probe
 * @return true when kill reports ESRCH
 */
static bool process_gone(i32 pid) {
    return kill(static_cast(pid_t, pid), 0) != 0 && errno == ESRCH;
}

/**
 * check whether the status message starts with the given prefix.
 *
 * @param fx fixture supplying the message log
 * @param prefix null-terminated prefix to match
 * @return true when the message begins with prefix
 */
static bool message_has(const Fx* fx, const char* prefix) {
    ByteSlice msg = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(prefix);
    return msg.len >= want.len && slice_eq(slice_take(msg, want.len), want);
}

/**
 * verify piping uppercases all selections in a single undo step.
 */
static void test_pipe_multi_undo(void) {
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

/**
 * verify piping the whole buffer through sort replaces its contents.
 */
static void test_pipe_sort_buffer(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "pear\napple\nfig\n");
    keys(&fx, "%|sort<CR>");
    drain(&fx);
    FX_TEXT(&fx, "apple\nfig\npear\n");
    FX_SELS(&fx, fwd(0, 15));
    fx_destroy(&fx);
}

/**
 * verify piping from select mode preserves select mode afterward.
 */
static void test_pipe_select_mode(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc def\n");
    FX_SET(&fx, 0, fwd(0, 3));
    keys(&fx, "v|tr a-z A-Z<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    drain(&fx);
    FX_TEXT(&fx, "ABC def\n");
    fx_destroy(&fx);
}

/**
 * verify insert-output and append-output around multiple selections.
 */
static void test_insert_append_out(void) {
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

/**
 * verify insert-output provides an empty stdin stream to the child.
 */
static void test_insert_empty_stdin(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "ab\n");
    FX_SET(&fx, 0, fwd(0, 2));
    keys(&fx, "!cat; echo end<CR>");
    drain(&fx);
    FX_TEXT(&fx, "end\nab\n");
    fx_destroy(&fx);
}

/**
 * verify pipe, insert-output, and append-output ex commands.
 */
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

/**
 * verify validation of the filter_jobs option.
 */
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

/**
 * verify filter_jobs set to one runs children sequentially.
 */
static void test_jobs_one_serial(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\nc\nd\ne\nf\n");
    fx.ws->options.filter_jobs = 1;
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3), fwd(4, 5), fwd(6, 7), fwd(8, 9), fwd(10, 11));
    keys(&fx, "|sleep 0.02; tr a-z A-Z<CR>");
    u64 start = fs_monotonic_ns();
    while (editor_has_filter(fx.ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        TEST_ASSERT(fx.ws->filter.live <= 1U);
        pump(&fx);
    }
    FX_TEXT(&fx, "A\nB\nC\nD\nE\nF\n");
    fx_destroy(&fx);
}

/**
 * verify filter_jobs caps concurrent live children at the configured limit.
 */
static void test_jobs_cap_parallel(void) {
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

/**
 * verify a failing child discards the batch and reports stderr.
 */
static void test_failure_stderr(void) {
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

/**
 * verify one failing child discards outputs from sibling children.
 */
static void test_partial_fail_drops(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "ok\nbad\nok\n");
    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 6), fwd(7, 9));
    keys(&fx, "|read w; if [ $w = bad ]; then echo nope >&2; exit 1; fi; echo $w$w<CR>");
    drain(&fx);
    FX_TEXT(&fx, "ok\nbad\nok\n");
    TEST_ASSERT(fx_message_is(&fx, "filter failed (exit 1): nope"));
    fx_destroy(&fx);
}

/**
 * verify signal death and missing command failures are reported.
 */
static void test_signal_spawn_fail(void) {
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

/**
 * verify ctrl-c cancels all running filter children promptly.
 */
static void test_ctrl_c_cancels(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\nc\n");
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3), fwd(4, 5));
    keys(&fx, "|sleep 10; cat<CR>");
    TEST_ASSERT(fx.ws->filter.live == 3U);
    i32 pids[3];
    for (u64 index = 0; index < 3U; index += 1U) {
        pids[index] = process_pid(ffx_target(&fx, index)->proc);
    }
    u64 start = fs_monotonic_ns();
    keys(&fx, "<C-c>");
    TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "cancelled"));
    for (u64 index = 0; index < 3U; index += 1U) {
        TEST_ASSERT(process_gone(pids[index]));
    }
    FX_TEXT(&fx, "a\nb\nc\n");
    fx_destroy(&fx);
}

/**
 * verify starting a second filter while one runs is rejected.
 */
static void test_reject_second_run(void) {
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

/**
 * verify canceling the prompt or submitting an empty command does not spawn.
 */
static void test_prompt_cancel_empty(void) {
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

/**
 * verify inserting before a running target in the same view remaps it.
 */
static void test_same_view_remap(void) {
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

/**
 * verify editing in a split view remaps the issuing view target.
 */
static void test_other_view_remap(void) {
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

/**
 * verify undoing an edit before a running target remaps across undo steps.
 */
static void test_undo_before_remap(void) {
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

/**
 * verify deleting one target drops it, kills its child, and reports the drop.
 */
static void test_deleted_target_drop(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "aa\nbb\ncc\n");
    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 5), fwd(6, 8));
    keys(&fx, "|sleep 0.2; tr a-z A-Z<CR>");
    i32 middle = process_pid(ffx_target(&fx, 1)->proc);
    FX_SET(&fx, 0, fwd(3, 5));
    keys(&fx, "d");
    FX_TEXT(&fx, "aa\n\ncc\n");
    drain(&fx);
    FX_TEXT(&fx, "AA\n\nCC\n");
    TEST_ASSERT(message_has(&fx, "filtered 2 selections, 1 target dropped"));
    TEST_ASSERT(process_gone(middle));
    fx_destroy(&fx);
}

/**
 * verify deleting every target reports all targets dropped.
 */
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

/**
 * verify an open insert group defers filter application until closed.
 */
static void test_insert_defers_apply(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two\n");
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "|tr a-z A-Z<CR>");
    keys(&fx, "i");
    keys(&fx, "ab");
    TEST_ASSERT(fx_slot(&fx)->group_open);
    pump_until_phase(&fx, FILTER_READY);
    for (u32 index = 0; index < 3U; index += 1U) {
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

/**
 * apply a finished filter with memory failing at a chosen point and check nothing stays open.
 *
 * @param point number of allocations to allow before failing
 * @return execution status of the apply step
 */
static ExecStatus apply_oom(u64 point) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = FILTER_TEST_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, spec, &fx.ws) == STATUS_OK);
    fx_pin_classic_look(fx.ws);
    const BufferApplySpec fill = { .text = slice_from_cstr("one two\n") };
    TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "|tr a-z A-Z<CR>");
    keys(&fx, "i");
    pump_until_phase(&fx, FILTER_READY);
    keys(&fx, "<Esc>");

    bool changed = false;
    fault_allocator_arm(&fault, point);
    const ExecStatus status = editor_handle_poll(fx.ws, nullptr, 0, &changed);
    fault_allocator_disarm(&fault);
    TEST_ASSERT(buffer_open_gen(fx_buf(&fx)) == 0U);
    TEST_ASSERT(!fx_slot(&fx)->group_open);
    if (status == STATUS_OK) {
        FX_TEXT(&fx, "one TWO\n");
    }
    keys(&fx, "du");
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    return status;
}

/**
 * verify filter output that runs out of memory while it is applied leaves no edit group open.
 */
static void test_apply_oom(void) {
    u64 point = 0U;
    while (apply_oom(point) != STATUS_OK) {
        point += 1U;
        TEST_ASSERT(point < FILTER_OOM_POINTS);
    }
    TEST_ASSERT(point > 0U);
}

/**
 * verify a running filter that runs out of memory ends and leaves the text alone.
 */
static void test_run_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = FILTER_TEST_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, spec, &fx.ws) == STATUS_OK);
    const BufferApplySpec fill = { .text = slice_from_cstr("one two\n") };
    TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "|tr a-z A-Z<CR>");
    TEST_ASSERT(fx.ws->filter.phase == FILTER_RUNNING);

    const u64 start = fs_monotonic_ns();
    ExecStatus status = STATUS_OK;
    fault_allocator_arm(&fault, 0U);
    while (status == STATUS_OK && editor_has_filter(fx.ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
        PollEntry fds[FILTER_TEST_POLL_CAP];
        const u32 count = editor_poll_fds(fx.ws, fds, FILTER_TEST_POLL_CAP);
        bool expired = false;
        TEST_ASSERT(poll_wait(fds, count, FILTER_TEST_POLL_MS, &expired) == STATUS_OK);
        bool changed = false;
        status = editor_handle_poll(fx.ws, fds, count, &changed);
    }
    fault_allocator_disarm(&fault);
    TEST_ASSERT(status == STATUS_ERR_OOM);
    TEST_ASSERT(!editor_has_filter(fx.ws));
    FX_TEXT(&fx, "one two\n");
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * start another filter when a buffer changes between saved and unsaved.
 *
 * @param context fixture owning the workspace
 * @param event delivered workspace event
 */
static void filter_again(void* context, const WsEvent* event) {
    Fx* fx = context;
    if (event->kind == WS_EVT_DIRTY_CHANGED) {
        const ByteSlice line = slice_from_cstr("pipe tr A-Z a-z");
        TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, line) == STATUS_OK);
        TEST_ASSERT(message_has(fx, "filter already running"));
    }
}

/**
 * verify a filter that a hook starts while another is applied is refused, not silently dropped.
 */
static void test_hook_filter(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two\n");
    FX_SET(&fx, 0, fwd(4, 7));
    u32 id = 0;
    const WsObserver observer = { &fx, filter_again, "again" };
    TEST_ASSERT(ws_bus_subscribe(fx.ws->bus, observer, &id) == STATUS_OK);
    keys(&fx, "|tr a-z A-Z<CR>");
    drain(&fx);
    FX_TEXT(&fx, "one TWO\n");
    TEST_ASSERT(ws_buffer_dirty(fx.ws, fx_view(&fx)->buffer));
    fx_destroy(&fx);
}

/**
 * close the buffer once it changes between saved and unsaved.
 *
 * @param context fixture owning the workspace
 * @param event delivered workspace event
 */
static void close_dirty(void* context, const WsEvent* event) {
    Fx* fx = context;
    if (event->kind == WS_EVT_DIRTY_CHANGED) {
        TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr("bd!")) == STATUS_OK);
    }
}

/**
 * verify a hook may close the buffer a filter has just changed.
 */
static void test_hook_close(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "one two\n");
    const BufferId filtered = fx_view(&fx)->buffer;
    u32 id = 0;
    const WsObserver observer = { &fx, close_dirty, "close" };
    TEST_ASSERT(ws_bus_subscribe(fx.ws->bus, observer, &id) == STATUS_OK);
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "|tr a-z A-Z<CR>");
    drain(&fx);
    TEST_ASSERT(!buffer_id_eq(fx_view(&fx)->buffer, filtered));
    TEST_ASSERT(fx.ws->filter.phase == FILTER_IDLE);
    fx_destroy(&fx);
}

/**
 * verify closing the filtered buffer cancels the active batch and kills its child.
 */
static void test_close_buf_cancels(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "abc\n");
    FX_SET(&fx, 0, fwd(0, 3));
    BufferId doomed = fx_view(&fx)->buffer;
    keys(&fx, "|sleep 10; cat<CR>");
    i32 pid = process_pid(ffx_target(&fx, 0)->proc);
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

/**
 * verify results for a buffer no longer displayed are discarded.
 */
static void test_hidden_buf_discards(void) {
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
    expect_text_at(static_cast(u32, __LINE__), ws_buffer_const(fx.ws, first)->buf, "abc\n");
    fx_destroy(&fx);
}

/**
 * verify closing only the issuing view still applies results to the buffer.
 */
static void test_closed_view_applies(void) {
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

/**
 * verify large child outputs and inputs round-trip and undo cleanly.
 */
static void test_large_io(void) {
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

/**
 * verify a child ignoring stdin finishes cleanly with a large selection.
 */
static void test_ignore_stdin_large(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "");
    ByteBuffer* big = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &big) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(big, 2U * 1024U * 1024U) == STATUS_OK);
    memset(byte_buffer_mutable_data(big), 'q', static_cast(usize, byte_buffer_length(big)));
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

/**
 * verify later edits do not affect the stdin snapshot sent to a child.
 */
static void test_snapshot_isolated(void) {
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

/**
 * verify destroying the fixture kills running filter children promptly.
 */
static void test_destroy_kills_kids(void) {
    Fx fx = { 0 };
    ffx_init(&fx, "a\nb\n");
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3));
    keys(&fx, "|sleep 10<CR>");
    i32 pid = process_pid(ffx_target(&fx, 0)->proc);
    u64 start = fs_monotonic_ns();
    fx_destroy(&fx);
    TEST_ASSERT(fs_monotonic_ns() - start < FILTER_TEST_GUARD_NS);
    TEST_ASSERT(process_gone(pid));
}

/**
 * verify keymap action names bind filter prompts and ex commands.
 */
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

/**
 * verify command-line completion discovers the filter commands and option.
 */
static void test_completion_commands(void) {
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

/**
 * run all filter unit tests.
 *
 * @return zero when all test cases succeed
 */
int main(void) {
    const TestCase cases[] = {
        { "pipe_uppercases_every_selection_in_one_undo", test_pipe_multi_undo },
        { "pipe_sort_whole_buffer", test_pipe_sort_buffer },
        { "pipe_works_from_select_mode_and_returns_to_it", test_pipe_select_mode },
        { "insert_and_append_output", test_insert_append_out },
        { "insert_output_uses_empty_stdin", test_insert_empty_stdin },
        { "ex_commands", test_ex_commands },
        { "set_filter_jobs", test_set_filter_jobs },
        { "filter_jobs_one_serializes_children", test_jobs_one_serial },
        { "filter_jobs_cap_allows_parallelism", test_jobs_cap_parallel },
        { "failure_discards_batch_and_shows_stderr", test_failure_stderr },
        { "one_failing_child_discards_successful_outputs", test_partial_fail_drops },
        { "signal_and_spawn_style_failures", test_signal_spawn_fail },
        { "ctrl_c_cancels_whole_batch", test_ctrl_c_cancels },
        { "second_filter_is_rejected_while_running", test_reject_second_run },
        { "prompt_cancel_and_empty_command", test_prompt_cancel_empty },
        { "insert_before_target_in_same_view_remaps", test_same_view_remap },
        { "edit_in_another_view_remaps", test_other_view_remap },
        { "undo_before_target_remaps_through_steps", test_undo_before_remap },
        { "deleted_target_is_dropped_and_reported", test_deleted_target_drop },
        { "all_targets_deleted", test_all_targets_deleted },
        { "insert_group_defers_application", test_insert_defers_apply },
        { "apply_oom", test_apply_oom },
        { "hook_filter", test_hook_filter },
        { "hook_close", test_hook_close },
        { "closing_buffer_cancels_batch", test_close_buf_cancels },
        { "buffer_without_view_discards_result", test_hidden_buf_discards },
        { "issuing_view_closed_still_applies", test_closed_view_applies },
        { "large_output_and_input", test_large_io },
        { "child_that_ignores_stdin_with_large_selection", test_ignore_stdin_large },
        { "snapshot_is_unaffected_by_later_edits", test_snapshot_isolated },
        { "destroy_with_running_children", test_destroy_kills_kids },
        { "run_oom", test_run_oom },
        { "map_action_names", test_map_action_names },
        { "completion_lists_new_commands", test_completion_commands },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
