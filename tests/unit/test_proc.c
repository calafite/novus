/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-29
 */
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <signal.h>
#include <string.h>
#include <time.h>

constexpr u64 PROC_TEST_GUARD_NS = 10ULL * 1000000000ULL;
constexpr u64 PROC_TEST_CHUNK = 65536;

typedef struct {
    PageList* out;
    PageList* err;
    ByteSlice input;
    u64 sent;
    bool stdin_closed_by_child;
    ProcExit exit;
} Run;

/**
 * initialize capture page lists and input state for a subprocess test run.
 *
 * @param run run state to initialize
 * @param input bytes to stream into child stdin
 */
static void run_init(Run* run, ByteSlice input) {
    *run = (Run){ .input = input };
    TEST_ASSERT(page_list_create(test_allocator(), &run->out) == STATUS_OK);
    TEST_ASSERT(page_list_create(test_allocator(), &run->err) == STATUS_OK);
}

/**
 * destroy stdout and stderr capture lists owned by run.
 *
 * @param run run state to tear down
 */
static void run_destroy(Run* run) {
    page_list_destroy(run->out);
    page_list_destroy(run->err);
}

/**
 * drain all currently readable bytes from a child stream into sink.
 *
 * @param proc active child process
 * @param stream stdout or stderr stream selector
 * @param sink page list receiving drained bytes
 */
static void drain(ChildProcess* proc, ProcStream stream, PageList* sink) {
    for (;;) {
        MutByteSlice room = { 0 };
        TEST_ASSERT(page_list_tail(sink, &room) == STATUS_OK);
        ProcIo io = process_read(proc, stream, room.ptr, room.len);
        if (io.status == PROC_IO_OK) {
            page_list_commit(sink, io.count);
            continue;
        }
        if (io.status == PROC_IO_CLOSED) {
            process_close_stream(proc, stream);
        }
        TEST_ASSERT(io.status != PROC_IO_ERROR);
        return;
    }
}

/**
 * write remaining input bytes to child stdin until blocked, complete, or closed.
 *
 * @param proc active child process
 * @param run run state tracking input offset and child close status
 */
static void feed(ChildProcess* proc, Run* run) {
    while (process_stream_fd(proc, PROC_STDIN) >= 0) {
        if (run->sent == run->input.len) {
            process_close_stream(proc, PROC_STDIN);
            return;
        }
        u64 take = min_u64(run->input.len - run->sent, PROC_TEST_CHUNK);
        ProcIo io = process_write(proc, slice_from_parts(run->input.ptr + run->sent, take));
        if (io.status == PROC_IO_OK) {
            run->sent += io.count;
            continue;
        }
        if (io.status == PROC_IO_CLOSED) {
            run->stdin_closed_by_child = true;
            process_close_stream(proc, PROC_STDIN);
        }
        TEST_ASSERT(io.status != PROC_IO_ERROR);
        return;
    }
}

/**
 * pump child stdio streams until the process exits and is reaped.
 *
 * feeds stdin once more afterwards, because the child can be reaped before poll
 * reports that its stdin was closed.
 *
 * @param proc active child process
 * @param run run state collecting output and exit metadata
 */
static void run_to_exit(ChildProcess* proc, Run* run) {
    u64 start = fs_monotonic_ns();
    feed(proc, run);
    while (!process_is_reaped(proc)) {
        TEST_ASSERT(fs_monotonic_ns() - start < PROC_TEST_GUARD_NS);
        PollEntry entries[PROC_STREAM_COUNT];
        u32 count = 0;
        for (u32 index = 0; index < PROC_STREAM_COUNT; index += 1U) {
            i32 stream_fd = process_stream_fd(proc, static_cast(ProcStream, index));
            if (stream_fd >= 0) {
                u16 events = PROC_POLL_IN;
                if (index == static_cast(u32, PROC_STDIN)) {
                    events = PROC_POLL_OUT;
                }
                entries[count] = (PollEntry){
                    .fd = stream_fd,
                    .events = events,
                    .tag = index,
                };
                count += 1U;
            }
        }
        bool expired = false;
        i32 timeout_ms = 1000;
        if (count == 0) {
            timeout_ms = 2;
        }
        TEST_ASSERT(poll_wait(entries, count, timeout_ms, &expired) == STATUS_OK);
        for (u32 index = 0; index < count; index += 1U) {
            if (entries[index].revents == 0) {
                continue;
            }
            if (entries[index].tag == static_cast(u32, PROC_STDIN)) {
                feed(proc, run);
            } else if (entries[index].tag == static_cast(u32, PROC_STDOUT)) {
                drain(proc, PROC_STDOUT, run->out);
            } else {
                drain(proc, PROC_STDERR, run->err);
            }
        }
        if (process_stream_fd(proc, PROC_STDOUT) < 0 && process_stream_fd(proc, PROC_STDERR) < 0) {
            static_cast(void, process_poll_exit(proc));
        }
    }
    feed(proc, run);
    run->exit = process_exit_status(proc);
    process_close_all(proc);
}

/**
 * spawn a shell command, feed input, wait for exit, and populate run.
 *
 * @param command null-terminated shell command string
 * @param input bytes to write to child stdin
 * @param run run state initialized and filled with results
 */
static void run_command(const char* command, ByteSlice input, Run* run) {
    run_init(run, input);
    ChildProcess* proc = nullptr;
    TEST_ASSERT(process_spawn(test_allocator(), slice_from_cstr(command), &proc) == STATUS_OK);
    run_to_exit(proc, run);
    process_destroy(proc);
}

/**
 * compare the flattened bytes of list against a null-terminated expected string.
 *
 * @param list page list to flatten and compare
 * @param text expected null-terminated content
 * @return true when flattened bytes equal text
 */
static bool page_eq(const PageList* list, const char* text) {
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(list, flat) == STATUS_OK);
    bool same = slice_eq(byte_buffer_slice(flat), slice_from_cstr(text));
    byte_buffer_destroy(flat);
    return same;
}

/**
 * verify PageList append, flatten, clear, and null-safety behavior across multiple pages.
 */
static void test_page_list(void) {
    PageList* list = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &list) == STATUS_OK);
    ByteBuffer* want = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &want) == STATUS_OK);
    u8 chunk[1000];
    for (u32 round = 0; round < 200U; round += 1U) {
        for (u32 index = 0; index < sizeof(chunk); index += 1U) {
            chunk[index] = u8_from_u32((round * 7U + index) & 0xFFU);
        }
        TEST_ASSERT(page_list_append(list, slice_from_parts(chunk, sizeof(chunk))) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(want, slice_from_parts(chunk, sizeof(chunk))) == STATUS_OK);
    }
    u64 want_len = byte_buffer_length(want);
    TEST_ASSERT(page_list_length(list) == want_len);
    TEST_ASSERT(page_list_length(list) > 3U * PAGE_LIST_MAX_PAGE_BYTES);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(list, flat) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_length(flat) == want_len
        && memcmp(byte_buffer_data(flat), byte_buffer_data(want), static_cast(usize, want_len)) == 0
    );
    page_list_clear(list);
    TEST_ASSERT(page_list_length(list) == 0);
    TEST_ASSERT(page_list_append(list, slice_from_cstr("x")) == STATUS_OK);
    TEST_ASSERT(page_eq(list, "x"));
    byte_buffer_destroy(flat);
    byte_buffer_destroy(want);
    page_list_destroy(list);
    page_list_destroy(nullptr);
    TEST_ASSERT(page_list_length(nullptr) == 0);
}

/**
 * verify stdin-to-stdout round-trip through cat with empty stderr.
 */
static void test_cat_round_trip(void) {
    Run run;
    run_command("cat", slice_from_cstr("hello\nworld\n"), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 0);
    TEST_ASSERT(page_eq(run.out, "hello\nworld\n"));
    TEST_ASSERT(page_list_length(run.err) == 0);
    run_destroy(&run);
}

/**
 * verify stdout capture for a command that ignores stdin.
 */
static void test_printf_ignores_stdin(void) {
    Run run;
    run_command("printf 'abc'", slice_empty(), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 0);
    TEST_ASSERT(page_eq(run.out, "abc"));
    run_destroy(&run);
}

/**
 * verify reporting of normal exit codes and fatal signals.
 */
static void test_exit_status(void) {
    Run run;
    run_command("exit 3", slice_empty(), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 3);
    run_destroy(&run);

    run_command("kill -9 $$", slice_empty(), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_SIGNALED && run.exit.value == SIGKILL);
    run_destroy(&run);
}

/**
 * verify separate capture of stdout and stderr alongside a non-zero exit code.
 */
static void test_stderr_capture(void) {
    Run run;
    run_command("echo oops >&2; echo fine; exit 1", slice_empty(), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 1);
    TEST_ASSERT(page_eq(run.err, "oops\n"));
    TEST_ASSERT(page_eq(run.out, "fine\n"));
    run_destroy(&run);
}

/**
 * verify that feeding a large stdin to a child that exits immediately closes cleanly.
 */
static void test_ignored_large_stdin(void) {
    ByteBuffer* input = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &input) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(input, 4U * 1024U * 1024U) == STATUS_OK);
    Run run;
    run_command("true", byte_buffer_slice(input), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 0);
    TEST_ASSERT(run.stdin_closed_by_child);
    TEST_ASSERT(run.sent < byte_buffer_length(input));
    run_destroy(&run);
    byte_buffer_destroy(input);
}

/**
 * verify capturing multi-megabyte stdout streams without deadlock or loss.
 */
static void test_large_output(void) {
    Run run;
    run_command("yes | head -n 200000", slice_empty(), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 0);
    TEST_ASSERT(page_list_length(run.out) == 400000U);
    run_destroy(&run);

    run_command("head -c 5000000 /dev/zero | tr '\\0' 'a'", slice_empty(), &run);
    TEST_ASSERT(page_list_length(run.out) == 5000000U);
    run_destroy(&run);
}

/**
 * verify bidirectional streaming of a multi-megabyte payload through cat.
 */
static void test_large_bidirectional_cat(void) {
    ByteBuffer* input = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &input) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(input, 3U * 1024U * 1024U) == STATUS_OK);
    u64 input_len = byte_buffer_length(input);
    u8* input_data = byte_buffer_mutable_data(input);
    for (u64 index = 0; index < input_len; index += 1U) {
        input_data[index] = u8_from_u64('a' + index % 26U);
    }
    Run run;
    run_command("cat", byte_buffer_slice(input), &run);
    TEST_ASSERT(run.exit.kind == PROC_EXIT_NORMAL && run.exit.value == 0);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(run.out, flat) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_length(flat) == input_len
        && memcmp(byte_buffer_data(flat), byte_buffer_data(input), static_cast(usize, input_len))
               == 0
    );
    byte_buffer_destroy(flat);
    run_destroy(&run);
    byte_buffer_destroy(input);
}

/**
 * verify terminating a sleeping child reaps it promptly with SIGTERM and null safety.
 */
static void test_kill_sleeping_child(void) {
    ChildProcess* proc = nullptr;
    TEST_ASSERT(process_spawn(test_allocator(), slice_from_cstr("sleep 10"), &proc) == STATUS_OK);
    TEST_ASSERT(!process_poll_exit(proc));
    u64 start = fs_monotonic_ns();
    process_terminate(proc, PROC_TERM_GRACE_MS);
    TEST_ASSERT(fs_monotonic_ns() - start < PROC_TEST_GUARD_NS);
    TEST_ASSERT(process_is_reaped(proc));
    ProcExit exit_info = process_exit_status(proc);
    TEST_ASSERT(exit_info.kind == PROC_EXIT_SIGNALED && exit_info.value == SIGTERM);
    TEST_ASSERT(
        process_stream_fd(proc, PROC_STDIN) < 0 && process_stream_fd(proc, PROC_STDOUT) < 0
    );
    process_terminate(proc, PROC_TERM_GRACE_MS);
    process_destroy(proc);
    process_destroy(nullptr);
    TEST_ASSERT(process_stream_fd(nullptr, PROC_STDIN) == -1);
    TEST_ASSERT(process_is_reaped(nullptr));
    TEST_ASSERT(process_pid(nullptr) == -1);
}

/**
 * verify terminating a child that ignores SIGTERM escalates and reaps it.
 */
static void test_kill_term_ignored(void) {
    ChildProcess* proc = nullptr;
    TEST_ASSERT(
        process_spawn(test_allocator(), slice_from_cstr("trap '' TERM; sleep 10"), &proc)
        == STATUS_OK
    );
    struct timespec settle = { .tv_sec = 0, .tv_nsec = 100000000L };
    nanosleep(&settle, nullptr);
    process_terminate(proc, PROC_TERM_GRACE_MS);
    TEST_ASSERT(process_is_reaped(proc));
    TEST_ASSERT(process_exit_status(proc).kind == PROC_EXIT_SIGNALED);
    process_destroy(proc);
}

/**
 * verify writing to a closed child stdin returns PROC_IO_CLOSED instead of raising SIGPIPE.
 */
static void test_epipe_non_fatal(void) {
    ChildProcess* proc = nullptr;
    TEST_ASSERT(
        process_spawn(test_allocator(), slice_from_cstr("exec 0<&-; sleep 0.2"), &proc) == STATUS_OK
    );
    u8 byte = 'x';
    ProcIoStatus status = PROC_IO_OK;
    u64 start = fs_monotonic_ns();
    while (status == PROC_IO_OK || status == PROC_IO_AGAIN) {
        TEST_ASSERT(fs_monotonic_ns() - start < PROC_TEST_GUARD_NS);
        status = process_write(proc, slice_from_parts(&byte, 1)).status;
    }
    TEST_ASSERT(status == PROC_IO_CLOSED);
    process_destroy(proc);
}

/**
 * verify spawned child processes become leaders of their own process group.
 */
static void test_environment_and_group(void) {
    Run run;
    run_command(
        "test \"$$\" = \"$(ps -o pgid= -p $$ | tr -d ' ')\" && echo leader", slice_empty(), &run
    );
    TEST_ASSERT(page_eq(run.out, "leader\n"));
    run_destroy(&run);
}

/**
 * verify online CPU detection reports at least one CPU.
 */
static void test_online_cpus(void) {
    TEST_ASSERT(proc_online_cpus() >= 1U);
}

/**
 * run all subprocess and page-list unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "page_list", test_page_list },
        { "cat_round_trip", test_cat_round_trip },
        { "printf_ignores_stdin", test_printf_ignores_stdin },
        { "exit_status", test_exit_status },
        { "stderr_capture", test_stderr_capture },
        { "child_never_reads_large_stdin", test_ignored_large_stdin },
        { "large_output", test_large_output },
        { "large_bidirectional_cat", test_large_bidirectional_cat },
        { "kill_sleeping_child", test_kill_sleeping_child },
        { "kill_term_ignoring_child", test_kill_term_ignored },
        { "epipe_is_reported_not_fatal", test_epipe_non_fatal },
        { "environment_and_group", test_environment_and_group },
        { "online_cpus", test_online_cpus },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
