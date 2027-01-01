/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#include "app_port.h"
#include "core/slice.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "test_harness.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

constexpr u64 NS_PER_MS = 1000000ULL;
constexpr u64 ESC_WAIT_NS = 30ULL * NS_PER_MS;
constexpr u64 OOM_MAX_STEPS = 4096U;
constexpr u16 BASE_ROWS = 24U;
constexpr u16 BASE_COLS = 80U;
constexpr u16 RESIZED_ROWS = 40U;
constexpr u16 RESIZED_COLS = 100U;
constexpr usize INPUT_CAP = 256U;
constexpr usize ANSI_CAP = 131072U;

typedef struct FakeHost FakeHost;

typedef ExecStatus (*FakePollFn)(FakeHost* host, i32 timeout_ms, u32* out_flags);

struct FakeHost {
    FaultAllocator fault;
    u64 now_ns;
    u16 rows;
    u16 cols;
    WidthMode width_mode;
    bool open_called;
    bool opened;
    bool close_called;
    bool mouse_enabled;
    bool fail_after_open;
    bool fail_key;
    bool oom_shown;
    u64 fail_point;
    const char* save_path;
    bool ansi_overflow;
    ExecStatus open_status;
    ExecStatus negotiate_status;
    u8 input[INPUT_CAP];
    usize input_len;
    u8 ansi[ANSI_CAP];
    usize ansi_len;
    u32 poll_step;
    i32 last_timeout_ms;
    FakePollFn on_poll;
};

/**
 * clear captured ANSI output bytes between test assertions.
 *
 * @param host fake host state to clear.
 */
static void fake_reset_ansi(FakeHost* host) {
    host->ansi_len = 0U;
    host->ansi_overflow = false;
}

/**
 * append raw input bytes to be returned on the next TTY_POLL_INPUT read.
 *
 * @param host fake host state receiving input bytes.
 * @param bytes byte slice to queue.
 */
static void fake_feed(FakeHost* host, ByteSlice bytes) {
    TEST_ASSERT(host->input_len + bytes.len <= INPUT_CAP);
    memcpy(host->input + host->input_len, bytes.ptr, bytes.len);
    host->input_len += bytes.len;
}

/**
 * report whether needle occurs within the captured ANSI output buffer.
 *
 * @param host fake host holding captured output.
 * @param needle byte sequence to search for.
 * @return true when needle appears verbatim in captured ANSI output.
 */
[[nodiscard]] static bool fake_has_ansi(const FakeHost* host, ByteSlice needle) {
    TEST_ASSERT(!host->ansi_overflow);
    if (needle.len == 0U) {
        return true;
    }
    if (needle.len > host->ansi_len) {
        return false;
    }
    const usize limit = host->ansi_len - needle.len;
    for (usize offset = 0U; offset <= limit; offset += 1U) {
        if (memcmp(host->ansi + offset, needle.ptr, needle.len) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * fake terminal open callback supporting deterministic failure injection.
 *
 * @param context pointer to FakeHost.
 * @param allocator editor allocator, unused by the in-memory host.
 * @return host->open_status.
 */
[[nodiscard]] static ExecStatus fake_open(void* context, Allocator allocator) {
    static_cast(void, allocator);
    FakeHost* host = static_cast(FakeHost*, context);
    host->open_called = true;
    if (host->open_status != STATUS_OK) {
        return host->open_status;
    }
    host->opened = true;
    return STATUS_OK;
}

/**
 * fake terminal close callback recording teardown symmetry.
 *
 * @param context pointer to FakeHost.
 */
static void fake_close(void* context) {
    FakeHost* host = static_cast(FakeHost*, context);
    host->close_called = true;
    host->opened = false;
}

/**
 * report interactivity for the fake host.
 *
 * @param context unused host context.
 * @return always true.
 */
[[nodiscard]] static bool fake_interactive(void* context) {
    static_cast(void, context);
    return true;
}

/**
 * ignore SIGBUS path registration in headless tests.
 *
 * @param context unused host context.
 * @param path unused file path slice.
 */
static void fake_sigbus(void* context, ByteSlice path) {
    static_cast(void, context);
    static_cast(void, path);
}

/**
 * fake capability negotiation callback supporting failure and post-open OOM arming.
 *
 * @param context pointer to FakeHost.
 * @param parser unused input parser.
 * @return host->negotiate_status.
 */
[[nodiscard]] static ExecStatus fake_negotiate(void* context, InputParser* parser) {
    static_cast(void, parser);
    FakeHost* host = static_cast(FakeHost*, context);
    if (host->negotiate_status != STATUS_OK) {
        return host->negotiate_status;
    }
    if (host->fail_after_open) {
        fault_allocator_arm(&host->fault, 0U);
    }
    return STATUS_OK;
}

/**
 * return fake terminal row count.
 *
 * @param context pointer to FakeHost.
 * @return configured row count.
 */
[[nodiscard]] static u16 fake_rows(void* context) {
    FakeHost* host = static_cast(FakeHost*, context);
    return host->rows;
}

/**
 * return fake terminal column count.
 *
 * @param context pointer to FakeHost.
 * @return configured column count.
 */
[[nodiscard]] static u16 fake_cols(void* context) {
    FakeHost* host = static_cast(FakeHost*, context);
    return host->cols;
}

/**
 * return fake terminal display width mode.
 *
 * @param context pointer to FakeHost.
 * @return configured width mode.
 */
[[nodiscard]] static WidthMode fake_width(void* context) {
    FakeHost* host = static_cast(FakeHost*, context);
    return host->width_mode;
}

/**
 * record mouse tracking toggle without emitting device I/O.
 *
 * the loop calls this once its input is handled and before it renders, so a scenario that fails
 * keys alone stops failing allocations here.
 *
 * @param context pointer to FakeHost.
 * @param enabled requested mouse reporting mode.
 * @return success when the mouse tracking request is recorded.
 */
[[nodiscard]] static ExecStatus fake_mouse(void* context, bool enabled) {
    FakeHost* host = static_cast(FakeHost*, context);
    host->mouse_enabled = enabled;
    if (host->fail_key) {
        fault_allocator_disarm(&host->fault);
    }
    return STATUS_OK;
}

/**
 * append emitted terminal bytes to the fake host capture buffer.
 *
 * @param context pointer to FakeHost.
 * @param bytes bytes written by the editor.
 * @return success after capture, including empty input or flagged overflow.
 */
[[nodiscard]] static ExecStatus fake_write(void* context, ByteSlice bytes) {
    FakeHost* host = static_cast(FakeHost*, context);
    if (bytes.len == 0U) {
        return STATUS_OK;
    }
    if (host->ansi_len + bytes.len > ANSI_CAP) {
        host->ansi_overflow = true;
        return STATUS_OK;
    }
    memcpy(host->ansi + host->ansi_len, bytes.ptr, bytes.len);
    host->ansi_len += bytes.len;
    return STATUS_OK;
}

/**
 * push queued input bytes into the editor input parser and drain the queue.
 *
 * @param context pointer to FakeHost.
 * @param parser input parser owned by the editor loop.
 * @return success when no input remains or the parser accepts the queued bytes.
 */
[[nodiscard]] static ExecStatus fake_read(void* context, InputParser* parser) {
    FakeHost* host = static_cast(FakeHost*, context);
    if (host->input_len == 0U) {
        return STATUS_OK;
    }
    const ByteSlice chunk = { .ptr = host->input, .len = host->input_len };
    host->input_len = 0U;
    return input_parser_push(parser, chunk);
}

/**
 * drive one deterministic poll step through the host callback.
 *
 * @param context pointer to FakeHost.
 * @param extra unused subsystem poll descriptors.
 * @param extra_count unused descriptor count.
 * @param timeout_ms timeout requested by the editor loop.
 * @param out_flags output readiness bitmask.
 * @return status returned by the test scenario callback.
 */
[[nodiscard]] static ExecStatus fake_poll(
    void* context,
    PollEntry* extra,
    u32 extra_count,
    i32 timeout_ms,
    u32* out_flags
) {
    static_cast(void, extra);
    static_cast(void, extra_count);
    FakeHost* host = static_cast(FakeHost*, context);
    host->last_timeout_ms = timeout_ms;
    *out_flags = 0U;
    TEST_ASSERT(host->on_poll != nullptr);
    const ExecStatus status = host->on_poll(host, timeout_ms, out_flags);
    host->poll_step += 1U;
    return status;
}

/**
 * return the fake monotonic clock timestamp in nanoseconds.
 *
 * @param context pointer to FakeHost.
 * @return current fake clock timestamp.
 */
[[nodiscard]] static u64 fake_now(void* context) {
    FakeHost* host = static_cast(FakeHost*, context);
    return host->now_ns;
}

/**
 * initialize a FakeHost with default dimensions and a disarmed FaultAllocator.
 *
 * @param host destination state to initialize.
 * @param on_poll scenario callback executed on each event loop poll.
 */
static void fake_init(FakeHost* host, FakePollFn on_poll) {
    memset(host, 0, sizeof(*host));
    fault_allocator_init(&host->fault, nullptr);
    host->now_ns = 1000ULL * NS_PER_MS;
    host->rows = BASE_ROWS;
    host->cols = BASE_COLS;
    host->width_mode = WIDTH_MODE_LEGACY;
    host->open_status = STATUS_OK;
    host->negotiate_status = STATUS_OK;
    host->on_poll = on_poll;
}

/**
 * construct an AppHostPort wired to the supplied FakeHost.
 *
 * @param host initialized fake host outliving the app loop.
 * @return populated AppHostPort.
 */
[[nodiscard]] static AppHostPort fake_port(FakeHost* host) {
    return (AppHostPort){
        .context = host,
        .allocator = fault_allocator_iface(&host->fault),
        .term = {
            .open = fake_open,
            .close = fake_close,
            .is_interactive = fake_interactive,
            .set_sigbus = fake_sigbus,
            .negotiate = fake_negotiate,
            .rows = fake_rows,
            .cols = fake_cols,
            .width_mode = fake_width,
            .set_mouse = fake_mouse,
        },
        .io = {
            .write_all = fake_write,
            .read_input = fake_read,
            .poll = fake_poll,
        },
        .clock = {
            .now_ns = fake_now,
        },
    };
}

/**
 * build an AppConfig that skips user rc and languages files on disk.
 *
 * @return headless test AppConfig.
 */
[[nodiscard]] static AppConfig headless_config(void) {
    return (AppConfig){
        .paths = nullptr,
        .path_count = 0U,
        .rc_path = slice_empty(),
        .languages_path = slice_empty(),
        .skip_rc = true,
        .skip_languages = true,
    };
}

/**
 * poll callback that immediately sends force-quit for startup sweep tests, and sends it again
 * with memory available when the first attempt ran out.
 *
 * @param host fake host state.
 * @param timeout_ms unused requested timeout.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_quit_now(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    static_cast(void, timeout_ms);
    TEST_ASSERT(host->poll_step <= 1U);
    if (host->poll_step == 1U) {
        TEST_ASSERT(host->fault.total_failures > 0U);
        fault_allocator_disarm(&host->fault);
        fake_feed(host, SLICE_LIT("\r"));
    }
    fake_feed(host, SLICE_LIT(":q!\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * sweep allocator OOM fail points across startup, render, quit, and teardown.
 */
static void test_oom_startup(void) {
    const AppConfig config = headless_config();
    u64 fail_point = 0U;
    while (fail_point < OOM_MAX_STEPS) {
        FakeHost host;
        fake_init(&host, poll_quit_now);
        fault_allocator_arm(&host.fault, fail_point);
        const AppHostPort port = fake_port(&host);
        const ExecStatus status = app_run_with_host(&config, &port);
        TEST_ASSERT(fault_allocator_is_clean(&host.fault));
        if (host.fault.total_failures == 0U) {
            TEST_ASSERT(status == STATUS_OK);
            TEST_ASSERT(host.open_called);
            TEST_ASSERT(host.close_called);
            fprintf(stdout, "  app_loop oom sweep: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        if (host.poll_step == 0U) {
            TEST_ASSERT(status == STATUS_ERR_OOM);
        } else {
            TEST_ASSERT(status == STATUS_OK);
        }
        if (host.open_called && host.open_status == STATUS_OK) {
            TEST_ASSERT(host.close_called);
        }
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * verify rollback cleanliness on terminal open, negotiate, and composer failures.
 */
static void test_init_rollback(void) {
    const AppConfig config = headless_config();
    FakeHost host;

    fake_init(&host, poll_quit_now);
    host.open_status = STATUS_ERR_IO;
    AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_ERR_IO);
    TEST_ASSERT(host.open_called);
    TEST_ASSERT(!host.close_called);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));

    fake_init(&host, poll_quit_now);
    host.negotiate_status = STATUS_ERR_IO;
    port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_ERR_IO);
    TEST_ASSERT(host.open_called);
    TEST_ASSERT(host.close_called);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));

    fake_init(&host, poll_quit_now);
    host.fail_after_open = true;
    port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_ERR_OOM);
    TEST_ASSERT(host.open_called);
    TEST_ASSERT(host.close_called);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * poll callback exercising WINCH resize from 24x80 to 40x100 before quitting.
 *
 * @param host fake host state.
 * @param timeout_ms unused requested timeout.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_resize(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    static_cast(void, timeout_ms);
    if (host->poll_step == 0U) {
        fake_reset_ansi(host);
        host->rows = RESIZED_ROWS;
        host->cols = RESIZED_COLS;
        *out_flags = TTY_POLL_RESIZED;
        return STATUS_OK;
    }
    TEST_ASSERT(host->poll_step == 1U);
    TEST_ASSERT(host->ansi_len > 0U);
    TEST_ASSERT(fake_has_ansi(host, SLICE_LIT("\x1b[40;")));
    fake_feed(host, SLICE_LIT(":q!\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * verify WINCH triggers workspace and composer resize and emits resized ANSI rows.
 */
static void test_resize_winch(void) {
    const AppConfig config = headless_config();
    FakeHost host;
    fake_init(&host, poll_resize);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(host.poll_step == 2U);
    TEST_ASSERT(host.rows == RESIZED_ROWS);
    TEST_ASSERT(host.cols == RESIZED_COLS);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * poll callback verifying standalone Escape disambiguation via fake clock advance.
 *
 * @param host fake host state.
 * @param timeout_ms timeout requested by the editor loop.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_escape_timeout(
    FakeHost* host,
    i32 timeout_ms,
    u32* out_flags
) {
    if (host->poll_step == 0U) {
        fake_reset_ansi(host);
        fake_feed(host, SLICE_LIT("i"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    if (host->poll_step == 1U) {
        TEST_ASSERT(fake_has_ansi(host, SLICE_LIT("INS")));
        fake_reset_ansi(host);
        fake_feed(host, SLICE_LIT("\x1b"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    if (host->poll_step == 2U) {
        TEST_ASSERT(timeout_ms >= 0 && timeout_ms <= 30);
        TEST_ASSERT(!fake_has_ansi(host, SLICE_LIT("NOR")));
        fake_reset_ansi(host);
        host->now_ns += ESC_WAIT_NS;
        *out_flags = TTY_POLL_TIMEOUT;
        return STATUS_OK;
    }
    TEST_ASSERT(host->poll_step == 3U);
    TEST_ASSERT(fake_has_ansi(host, SLICE_LIT("NOR")));
    fake_feed(host, SLICE_LIT(":q!\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * verify pending Escape requests a bounded poll timeout and commits when clock advances.
 */
static void test_escape_timeout(void) {
    const AppConfig config = headless_config();
    FakeHost host;
    fake_init(&host, poll_escape_timeout);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(host.poll_step == 4U);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * poll callback typing text into insert mode, exiting via Escape timeout, and quitting.
 *
 * @param host fake host state.
 * @param timeout_ms timeout requested by the editor loop.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_insert_quit(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    if (host->poll_step == 0U) {
        fake_reset_ansi(host);
        fake_feed(host, SLICE_LIT("ihello"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    if (host->poll_step == 1U) {
        TEST_ASSERT(fake_has_ansi(host, SLICE_LIT("hello")));
        fake_feed(host, SLICE_LIT("\x1b"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    if (host->poll_step == 2U) {
        TEST_ASSERT(timeout_ms >= 0 && timeout_ms <= 30);
        host->now_ns += ESC_WAIT_NS;
        *out_flags = TTY_POLL_TIMEOUT;
        return STATUS_OK;
    }
    TEST_ASSERT(host->poll_step == 3U);
    fake_feed(host, SLICE_LIT(":q!\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * verify typing text renders into the frame and :q! exits cleanly with zero leaks.
 */
static void test_insert_and_quit(void) {
    const AppConfig config = headless_config();
    FakeHost host;
    fake_init(&host, poll_insert_quit);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(host.poll_step == 4U);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * poll callback verifying :q warns on a dirty buffer before :q! exits cleanly.
 *
 * @param host fake host state.
 * @param timeout_ms timeout requested by the editor loop.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_dirty_quit(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    if (host->poll_step == 0U) {
        fake_feed(host, SLICE_LIT("idirty"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    if (host->poll_step == 1U) {
        fake_feed(host, SLICE_LIT("\x1b"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    if (host->poll_step == 2U) {
        TEST_ASSERT(timeout_ms >= 0 && timeout_ms <= 30);
        host->now_ns += ESC_WAIT_NS;
        *out_flags = TTY_POLL_TIMEOUT;
        return STATUS_OK;
    }
    if (host->poll_step == 3U) {
        fake_reset_ansi(host);
        fake_feed(host, SLICE_LIT(":q\r"));
        *out_flags = TTY_POLL_INPUT;
        return STATUS_OK;
    }
    TEST_ASSERT(host->poll_step == 4U);
    TEST_ASSERT(fake_has_ansi(host, SLICE_LIT("unsaved changes: use :q! to quit")));
    fake_feed(host, SLICE_LIT(":q!\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * verify :q refuses to exit a dirty buffer with a visible warning and :q! succeeds.
 */
static void test_dirty_quit_warning(void) {
    const AppConfig config = headless_config();
    FakeHost host;
    fake_init(&host, poll_dirty_quit);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(host.poll_step == 5U);
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * poll a normal quit command and return one input-ready result.
 *
 * @param host fake host state receiving the command.
 * @param timeout_ms unused requested timeout.
 * @param out_flags output readiness bitmask.
 * @return success after the command is queued.
 */
[[nodiscard]] static ExecStatus poll_clean_quit(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    static_cast(void, timeout_ms);
    TEST_ASSERT(host->poll_step == 0U);
    fake_feed(host, SLICE_LIT(":q\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * verify an empty startup shows the hint and remains clean enough for :q.
 */
static void test_first_run_hint(void) {
    const AppConfig config = headless_config();
    FakeHost host;
    fake_init(&host, poll_clean_quit);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(fake_has_ansi(&host, SLICE_LIT(":? help, :q quit")));
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * verify an ordinary rc confirmation does not hide the empty-startup hint.
 */
static void test_hint_rc_message(void) {
    char path[] = "/tmp/novus-rc-XXXXXX";
    i32 descriptor = mkstemp(path);
    TEST_ASSERT(descriptor >= 0);
    const char commands[] = "set tabstop 2\n";
    ssize_t written = write(descriptor, commands, sizeof(commands) - 1U);
    TEST_ASSERT(written == static_cast(ssize_t, sizeof(commands) - 1U));
    TEST_ASSERT(close(descriptor) == 0);

    const AppConfig config = {
        .paths = nullptr,
        .path_count = 0U,
        .rc_path = slice_from_cstr(path),
        .languages_path = slice_empty(),
        .skip_rc = false,
        .skip_languages = true,
    };
    FakeHost host;
    fake_init(&host, poll_clean_quit);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(fake_has_ansi(&host, SLICE_LIT(":? help, :q quit")));
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
    TEST_ASSERT(unlink(path) == 0);
}

/**
 * verify the rc option disables the empty-startup hint.
 */
static void test_hint_disabled(void) {
    char path[] = "/tmp/novus-rc-XXXXXX";
    i32 descriptor = mkstemp(path);
    TEST_ASSERT(descriptor >= 0);
    const char setting[] = "set nofirst_run_hint\n";
    ssize_t written = write(descriptor, setting, sizeof(setting) - 1U);
    TEST_ASSERT(written == static_cast(ssize_t, sizeof(setting) - 1U));
    TEST_ASSERT(close(descriptor) == 0);

    const AppConfig config = {
        .paths = nullptr,
        .path_count = 0U,
        .rc_path = slice_from_cstr(path),
        .languages_path = slice_empty(),
        .skip_rc = false,
        .skip_languages = true,
    };
    FakeHost host;
    fake_init(&host, poll_clean_quit);
    host.cols = 160U;
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(!fake_has_ansi(&host, SLICE_LIT(":? help, :q quit")));
    TEST_ASSERT(!fake_has_ansi(&host, SLICE_LIT("config:")));
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
    TEST_ASSERT(unlink(path) == 0);
}

/**
 * verify an rc-opened file suppresses the empty-startup hint.
 */
static void test_hint_file(void) {
    char directory[] = "/tmp/novus-startup-XXXXXX";
    TEST_ASSERT(mkdtemp(directory) != nullptr);
    char file_path[256];
    char rc_path[256];
    i32 path_len = snprintf(file_path, sizeof(file_path), "%s/note.txt", directory);
    TEST_ASSERT(path_len > 0 && static_cast(usize, path_len) < sizeof(file_path));
    path_len = snprintf(rc_path, sizeof(rc_path), "%s/rc", directory);
    TEST_ASSERT(path_len > 0 && static_cast(usize, path_len) < sizeof(rc_path));
    i32 file = open(file_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    TEST_ASSERT(file >= 0);
    const char content[] = "startup-file-content\n";
    ssize_t written = write(file, content, sizeof(content) - 1U);
    TEST_ASSERT(written == static_cast(ssize_t, sizeof(content) - 1U));
    TEST_ASSERT(close(file) == 0);
    i32 rc = open(rc_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    TEST_ASSERT(rc >= 0);
    char command[512];
    i32 length = snprintf(command, sizeof(command), "e %s\nenew\n\n", file_path);
    TEST_ASSERT(length > 0 && static_cast(usize, length) < sizeof(command));
    written = write(rc, command, static_cast(usize, length));
    TEST_ASSERT(written == static_cast(ssize_t, length));
    TEST_ASSERT(close(rc) == 0);

    const AppConfig config = {
        .paths = nullptr,
        .path_count = 0U,
        .rc_path = slice_from_cstr(rc_path),
        .languages_path = slice_empty(),
        .skip_rc = false,
        .skip_languages = true,
    };
    FakeHost host;
    fake_init(&host, poll_clean_quit);
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(fake_has_ansi(&host, SLICE_LIT("note.txt")));
    TEST_ASSERT(!fake_has_ansi(&host, SLICE_LIT(":? help, :q quit")));
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
    TEST_ASSERT(unlink(rc_path) == 0);
    TEST_ASSERT(unlink(file_path) == 0);
    TEST_ASSERT(rmdir(directory) == 0);
}

/**
 * verify the complete startup hint fits a narrow terminal.
 */
static void test_hint_narrow_terminal(void) {
    const AppConfig config = headless_config();
    FakeHost host;
    fake_init(&host, poll_clean_quit);
    host.cols = 35U;
    const AppHostPort port = fake_port(&host);
    TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
    TEST_ASSERT(fake_has_ansi(&host, SLICE_LIT(":? help, :q quit")));
    TEST_ASSERT(fault_allocator_is_clean(&host.fault));
}

/**
 * poll callback running out of memory on a resize, then freeing some and quitting.
 *
 * @param host fake host state.
 * @param timeout_ms requested timeout, zero while the resize is still owed.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_resize_oom(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    static_cast(void, timeout_ms);
    *out_flags = TTY_POLL_TIMEOUT;
    if (host->poll_step == 0U) {
        fake_reset_ansi(host);
        host->rows = RESIZED_ROWS;
        host->cols = RESIZED_COLS;
        fault_allocator_arm(&host->fault, host->fail_point);
        *out_flags = TTY_POLL_RESIZED;
        return STATUS_OK;
    }
    if (host->poll_step == 1U) {
        fault_allocator_disarm(&host->fault);
        return STATUS_OK;
    }
    TEST_ASSERT(host->poll_step == 2U);
    TEST_ASSERT(fake_has_ansi(host, SLICE_LIT("\x1b[40;")));
    fake_feed(host, SLICE_LIT(":q!\r"));
    *out_flags = TTY_POLL_INPUT;
    return STATUS_OK;
}

/**
 * verify a resize that runs out of memory keeps the editor open and is done once memory is back.
 */
static void test_resize_oom(void) {
    const AppConfig config = headless_config();
    for (u64 fail_point = 0U; fail_point < OOM_MAX_STEPS; fail_point += 1U) {
        FakeHost host;
        fake_init(&host, poll_resize_oom);
        host.fail_point = fail_point;
        const AppHostPort port = fake_port(&host);
        TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
        TEST_ASSERT(host.poll_step == 3U);
        TEST_ASSERT(fault_allocator_is_clean(&host.fault));
        if (host.fault.total_failures == 0U) {
            TEST_ASSERT(fail_point > 0U);
            return;
        }
    }
    TEST_ASSERT(false);
}

/**
 * poll callback typing text, running out of memory on later keys, then saving and quitting.
 *
 * @param host fake host state.
 * @param timeout_ms unused requested timeout.
 * @param out_flags output readiness bitmask.
 * @return success when the scenario callback completes.
 */
[[nodiscard]] static ExecStatus poll_key_oom(FakeHost* host, i32 timeout_ms, u32* out_flags) {
    static_cast(void, timeout_ms);
    *out_flags = TTY_POLL_INPUT;
    if (host->poll_step == 0U) {
        fake_feed(host, SLICE_LIT("ihello"));
        return STATUS_OK;
    }
    if (host->poll_step == 1U) {
        fake_feed(host, SLICE_LIT("\x1b"));
        return STATUS_OK;
    }
    if (host->poll_step == 2U) {
        host->now_ns += ESC_WAIT_NS;
        *out_flags = TTY_POLL_TIMEOUT;
        return STATUS_OK;
    }
    if (host->poll_step == 3U) {
        fake_reset_ansi(host);
        fake_feed(host, SLICE_LIT("%yp"));
        host->fail_key = true;
        fault_allocator_arm(&host->fault, host->fail_point);
        return STATUS_OK;
    }
    TEST_ASSERT(host->poll_step == 4U);
    host->oom_shown = fake_has_ansi(host, SLICE_LIT("out of memory"));
    fake_feed(host, SLICE_LIT(":w "));
    fake_feed(host, slice_from_cstr(host->save_path));
    fake_feed(host, SLICE_LIT("\r:q!\r"));
    return STATUS_OK;
}

/**
 * verify a saved scenario file starts with the text typed before memory ran out.
 *
 * @param path zero-terminated path of the saved file.
 */
static void check_saved_text(const char* path) {
    i32 file = open(path, O_RDONLY);
    TEST_ASSERT(file >= 0);
    char text[16] = { 0 };
    TEST_ASSERT(read(file, text, sizeof(text) - 1U) >= 5);
    TEST_ASSERT(memcmp(text, "hello", 5U) == 0);
    TEST_ASSERT(close(file) == 0);
}

/**
 * verify keys that run out of memory leave the editor open with its text still savable.
 */
static void test_key_oom(void) {
    const AppConfig config = headless_config();
    char directory[] = "/tmp/novus-key-oom-XXXXXX";
    TEST_ASSERT(mkdtemp(directory) != nullptr);
    char path[256];
    i32 path_len = snprintf(path, sizeof(path), "%s/saved.txt", directory);
    TEST_ASSERT(path_len > 0 && static_cast(usize, path_len) < sizeof(path));
    bool reported = false;
    for (u64 fail_point = 0U; fail_point < OOM_MAX_STEPS; fail_point += 1U) {
        FakeHost host;
        fake_init(&host, poll_key_oom);
        host.fail_point = fail_point;
        host.save_path = path;
        const AppHostPort port = fake_port(&host);
        TEST_ASSERT(app_run_with_host(&config, &port) == STATUS_OK);
        TEST_ASSERT(host.poll_step == 5U);
        TEST_ASSERT(fault_allocator_is_clean(&host.fault));
        check_saved_text(path);
        reported = reported || host.oom_shown;
        TEST_ASSERT(unlink(path) == 0);
        if (host.fault.total_failures == 0U) {
            TEST_ASSERT(!host.oom_shown);
            TEST_ASSERT(reported);
            TEST_ASSERT(rmdir(directory) == 0);
            return;
        }
    }
    TEST_ASSERT(false);
}

/**
 * execute all deterministic headless app loop test cases.
 *
 * @return zero on success.
 */
int main(void) {
    char config_home[] = "/tmp/novus-test-config-XXXXXX";
    TEST_ASSERT(mkdtemp(config_home) != nullptr);
    TEST_ASSERT(setenv("XDG_CONFIG_HOME", config_home, 1) == 0);
    const TestCase cases[] = {
        { "oom_startup", test_oom_startup },
        { "init_rollback", test_init_rollback },
        { "resize_winch", test_resize_winch },
        { "resize_oom", test_resize_oom },
        { "escape_timeout", test_escape_timeout },
        { "insert_and_quit", test_insert_and_quit },
        { "key_oom", test_key_oom },
        { "dirty_quit_warning", test_dirty_quit_warning },
        { "first_run_hint", test_first_run_hint },
        { "hint_rc_message", test_hint_rc_message },
        { "hint_disabled", test_hint_disabled },
        { "hint_file", test_hint_file },
        { "hint_narrow_terminal", test_hint_narrow_terminal },
    };
    const u32 count = static_cast(u32, sizeof(cases) / sizeof(cases[0]));
    test_run_all(cases, count);
    TEST_ASSERT(rmdir(config_home) == 0);
    return 0;
}
