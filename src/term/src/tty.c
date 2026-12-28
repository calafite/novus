/*
 * author: Walter Linhares
 * created: 2026-09-19
 * modified: 2026-12-28
 */
#include "term/tty.h"

#include "core/allocator.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"
#include "text/width.h"
#include "tty_signal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static constexpr u32 TTY_NEGOTIATE_TIMEOUT_MS = 100U;
static constexpr u16 TTY_FALLBACK_ROWS = 24U;
static constexpr u16 TTY_FALLBACK_COLS = 80U;
static const char MOUSE_ENABLE[] = "\x1b[?1000h\x1b[?1002h\x1b[?1006h";
static const char MOUSE_DISABLE[] = "\x1b[?1006l\x1b[?1002l\x1b[?1000l";

struct TtySession {
    Allocator allocator;
    i32 tty_fd;
    bool is_open;
    bool kitty_enabled;
    bool grapheme_mode_enabled;
    bool mouse_enabled;
    bool resume_done;
    WidthMode width_mode;
    u16 rows;
    u16 cols;
};

typedef struct {
    bool got_da1;
    bool got_kitty;
    bool got_mode_2027;
    u8 mode_2027_value;
    bool got_cursor_pos;
    u32 cursor_column;
} CapabilityReplies;

/**
 * append a NUL-terminated escape sequence fragment to a local restore buffer.
 *
 * @param buffer destination buffer holding TTY_SIGNAL_RESTORE_CAP bytes
 * @param length current byte offset updated in place
 * @param text null-terminated restore sequence fragment
 */
static void append_restore(u8* buffer, u32* length, const char* text) {
    u32 fragment_len = narrow_u32(static_cast(u64, strlen(text)));
    assert(*length + fragment_len <= TTY_SIGNAL_RESTORE_CAP);
    memcpy(buffer + *length, text, static_cast(usize, fragment_len));
    *length += fragment_len;
}

/**
 * rebuild the cached terminal exit and crash restore escape sequence for tty.
 *
 * @param tty non-null session describing active terminal modes
 */
static void rebuild_restore_sequence(const TtySession* tty) {
    u8 buffer[TTY_SIGNAL_RESTORE_CAP];
    u32 length = 0;
    if (tty->mouse_enabled) {
        append_restore(buffer, &length, MOUSE_DISABLE);
    }
    if (tty->kitty_enabled) {
        append_restore(buffer, &length, "\x1b[<u");
    }
    if (tty->grapheme_mode_enabled) {
        append_restore(buffer, &length, "\x1b[?2027l");
    }
    append_restore(buffer, &length, "\x1b[?2004l\x1b[0 q\x1b[?25h\x1b[0m\x1b[?1049l");
    tty_signal_set_restore(slice_from_parts(buffer, static_cast(u64, length)));
}

/**
 * query the terminal window dimensions via TIOCGWINSZ, falling back to 24x80.
 *
 * @param tty non-null open session handle updated in place
 */
static void query_window_size(TtySession* tty) {
    struct winsize size;
    memset(&size, 0, sizeof(size));
    bool has_size = false;
    if (ioctl(tty->tty_fd, TIOCGWINSZ, &size) == 0) {
        has_size = size.ws_row > 0 && size.ws_col > 0;
    }
    if (has_size) {
        tty->rows = size.ws_row;
        tty->cols = size.ws_col;
    } else if (tty->rows == 0 || tty->cols == 0) {
        tty->rows = TTY_FALLBACK_ROWS;
        tty->cols = TTY_FALLBACK_COLS;
    }
}

/**
 * install all notification and crash restoration signal handlers and arm restoration.
 *
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on failure
 */
[[nodiscard]] static ExecStatus install_handlers(void) {
    TRY(tty_signal_install());
    tty_signal_arm_crash();
    return STATUS_OK;
}

/**
 * disarm crash restoration and reset all installed signal handlers to default.
 */
static void uninstall_handlers(void) {
    tty_signal_disarm_crash();
    tty_signal_uninstall();
}

/**
 * emit terminal entry sequences for alternate screen, paste, grapheme, kitty, and mouse.
 *
 * @param tty non-null open session handle
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on write failure
 */
[[nodiscard]] static ExecStatus emit_enter_sequences(TtySession* tty) {
    TRY(tty_write_all(tty, SLICE_LIT("\x1b[?1049h\x1b[?2004h")));
    if (tty->grapheme_mode_enabled) {
        TRY(tty_write_all(tty, SLICE_LIT("\x1b[?2027h")));
    }
    if (tty->kitty_enabled) {
        TRY(tty_write_all(tty, SLICE_LIT("\x1b[>1u")));
    }
    if (tty->mouse_enabled) {
        return tty_write_all(tty, slice_from_cstr(MOUSE_ENABLE));
    }
    return STATUS_OK;
}

/**
 * reinstall handlers, raw mode, terminal modes, and window size after resume.
 *
 * @param tty non-null open session handle
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on failure
 */
[[nodiscard]] static ExecStatus resume_terminal(TtySession* tty) {
    TRY(install_handlers());
    TRY(tty_signal_apply_raw(tty->tty_fd));
    TRY(emit_enter_sequences(tty));
    query_window_size(tty);
    return STATUS_OK;
}

/**
 * consume queued parser events and record terminal capability replies.
 *
 * @param parser non-null input parser handle
 * @param replies non-null capability reply accumulator
 * @return execution status; STATUS_OK on success or parser error
 */
[[nodiscard]] static ExecStatus absorb_events(InputParser* parser, CapabilityReplies* replies) {
    for (;;) {
        InputEvent event = { 0 };
        bool has_event = false;
        TRY(input_parser_next(parser, &event, &has_event));
        if (!has_event) {
            return STATUS_OK;
        }
        switch (event.kind) {
        case INPUT_EVENT_DA1:
            replies->got_da1 = true;
            break;
        case INPUT_EVENT_KITTY_CAPS:
            replies->got_kitty = true;
            break;
        case INPUT_EVENT_DEC_MODE_REPORT:
            if (event.as.dec_mode.mode_number == 2027U) {
                replies->got_mode_2027 = true;
                replies->mode_2027_value = event.as.dec_mode.mode_value;
            }
            break;
        case INPUT_EVENT_CURSOR_POS:
            replies->got_cursor_pos = true;
            replies->cursor_column = event.as.cursor.column;
            break;
        case INPUT_EVENT_KEY:
        case INPUT_EVENT_PASTE_START:
        case INPUT_EVENT_PASTE_CHUNK:
        case INPUT_EVENT_PASTE_END:
        case INPUT_EVENT_OSC52_CLIPBOARD:
        case INPUT_EVENT_MOUSE:
            break;
        }
    }
}

/**
 * wait up to TTY_NEGOTIATE_TIMEOUT_MS for a DA1 reply while collecting capability events.
 *
 * @param tty non-null open session handle
 * @param parser non-null input parser handle
 * @param replies non-null capability reply accumulator
 * @return execution status; STATUS_OK on reply or timeout, or first I/O/parser error
 */
[[nodiscard]] static ExecStatus await_da1(
    TtySession* tty,
    InputParser* parser,
    CapabilityReplies* replies
) {
    u64 deadline = fs_monotonic_ns() + static_cast(u64, TTY_NEGOTIATE_TIMEOUT_MS) * 1000000ULL;
    for (;;) {
        TRY(absorb_events(parser, replies));
        if (replies->got_da1) {
            return STATUS_OK;
        }
        u64 now = fs_monotonic_ns();
        if (now >= deadline) {
            return STATUS_OK;
        }
        u64 remaining_ms = (deadline - now + 999999ULL) / 1000000ULL;
        struct pollfd descriptor = { .fd = tty->tty_fd, .events = POLLIN };
        i32 ready = poll(&descriptor, 1, narrow_i32(remaining_ms));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (ready == 0) {
            return STATUS_OK;
        }
        TRY(tty_read_input(tty, parser));
    }
}

/**
 * handle pending suspend, resume, and resize signal flags collected by tty_poll.
 *
 * @param tty non-null open session handle
 * @param flags non-null output bitmask receiving TTY_POLL_* flags
 * @return execution status; STATUS_OK on success or resume/suspend error
 */
[[nodiscard]] static ExecStatus collect_signals(TtySession* tty, u32* flags) {
    tty_signal_drain();
    if (tty_signal_take_tstp()) {
        TRY(tty_suspend(tty));
    }
    bool cont_pending = tty_signal_take_cont();
    if (cont_pending || tty->resume_done) {
        bool already_resumed = tty->resume_done;
        tty->resume_done = false;
        if (!already_resumed) {
            TRY(resume_terminal(tty));
        }
        *flags |= TTY_POLL_RESUMED | TTY_POLL_RESIZED;
    }
    if (tty_signal_take_winch()) {
        query_window_size(tty);
        *flags |= TTY_POLL_RESIZED;
    }
    return STATUS_OK;
}

/**
 * allocate an unopened terminal session backed by the given allocator.
 *
 * @param allocator valid allocator owning the session handle
 * @param out_tty non-null output receiving the created session handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus tty_create(Allocator allocator, TtySession** out_tty) {
    if (out_tty == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_tty = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    TtySession* tty = nullptr;
    TRY(allocator_new(allocator, TtySession, &tty));
    tty->allocator = allocator;
    tty->tty_fd = -1;
    tty->width_mode = WIDTH_MODE_UNICODE;
    *out_tty = tty;
    return STATUS_OK;
}

/**
 * close a terminal session if open and release its handle.
 *
 * @param tty session handle to destroy, or null for a no-op
 */
void tty_destroy(TtySession* tty) {
    if (tty == nullptr) {
        return;
    }
    Allocator allocator = tty->allocator;
    if (tty->is_open) {
        tty_close(tty);
    }
    allocator_delete(allocator, TtySession, tty);
}

/**
 * report whether standard input and output are both attached to terminals.
 *
 * @return true when both stdin and stdout refer to interactive ttys
 */
[[nodiscard]] bool tty_is_interactive(void) {
    return isatty(STDIN_FILENO) != 0 && isatty(STDOUT_FILENO) != 0;
}

/**
 * record the path reported on stderr if the process terminates with SIGBUS.
 *
 * @param path file path byte slice, truncated internally to the diagnostic buffer size
 */
void tty_set_sigbus(ByteSlice path) {
    tty_signal_set_sigbus(path);
}

/**
 * open /dev/tty in raw non-blocking mode and arm signal and crash handlers.
 *
 * @param tty non-null session handle
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on device or handler failure
 */
[[nodiscard]] ExecStatus tty_open(TtySession* tty) {
    assert(tty != nullptr);
    Allocator allocator = tty->allocator;
    *tty = (TtySession){
        .allocator = allocator,
        .tty_fd = -1,
        .width_mode = WIDTH_MODE_UNICODE,
    };

    i32 fd = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return STATUS_ERR_IO;
    }
    ExecStatus status = tty_signal_capture_termios(fd);
    if (status != STATUS_OK) {
        close(fd);
        return status;
    }
    status = tty_signal_open_pipe();
    if (status != STATUS_OK) {
        close(fd);
        return status;
    }
    status = tty_signal_apply_raw(fd);
    if (status != STATUS_OK) {
        tty_signal_close_pipe();
        close(fd);
        return status;
    }
    tty->tty_fd = fd;
    tty->is_open = true;
    query_window_size(tty);
    rebuild_restore_sequence(tty);
    tty_signal_bind_fd(fd);

    status = install_handlers();
    if (status != STATUS_OK) {
        tty_close(tty);
        return status;
    }
    return STATUS_OK;
}

/**
 * restore terminal attributes, disarm handlers, and close the device descriptor.
 *
 * @param tty non-null session handle
 */
void tty_close(TtySession* tty) {
    assert(tty != nullptr);
    if (!tty->is_open) {
        return;
    }
    uninstall_handlers();
    rebuild_restore_sequence(tty);
    tty_signal_restore_tty(tty->tty_fd);
    tty_signal_close_pipe();
    close(tty->tty_fd);
    tty_signal_bind_fd(-1);
    Allocator allocator = tty->allocator;
    *tty = (TtySession){ .allocator = allocator, .tty_fd = -1 };
}

/**
 * report whether the terminal session is currently open.
 *
 * @param tty non-null session handle
 * @return true when open
 */
[[nodiscard]] bool tty_is_open(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->is_open;
}

/**
 * return the last queried terminal height in rows.
 *
 * @param tty non-null session handle
 * @return terminal row count
 */
[[nodiscard]] u16 tty_rows(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->rows;
}

/**
 * return the last queried terminal width in columns.
 *
 * @param tty non-null session handle
 * @return terminal column count
 */
[[nodiscard]] u16 tty_cols(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->cols;
}

/**
 * return the negotiated Unicode display width mode.
 *
 * @param tty non-null session handle
 * @return active WidthMode
 */
[[nodiscard]] WidthMode tty_width_mode(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->width_mode;
}

/**
 * report whether kitty keyboard protocol enhancement was enabled.
 *
 * @param tty non-null session handle
 * @return true when enabled
 */
[[nodiscard]] bool tty_kitty_enabled(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->kitty_enabled;
}

/**
 * report whether DEC mode 2027 grapheme clustering was enabled.
 *
 * @param tty non-null session handle
 * @return true when enabled
 */
[[nodiscard]] bool tty_grapheme_enabled(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->grapheme_mode_enabled;
}

/**
 * report whether SGR mouse reporting is currently enabled.
 *
 * @param tty non-null session handle
 * @return true when enabled
 */
[[nodiscard]] bool tty_mouse_enabled(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->mouse_enabled;
}

/**
 * report whether the session recently resumed from an inline suspend request.
 *
 * @param tty non-null session handle
 * @return true when a resume notification is pending collection
 */
[[nodiscard]] bool tty_resumed(const TtySession* tty) {
    assert(tty != nullptr);
    return tty->resume_done;
}

/**
 * return true when error_code indicates a non-blocking operation would block.
 *
 * guards against EAGAIN and EWOULDBLOCK sharing a value on Linux glibc.
 *
 * @param error_code POSIX errno value captured from read or write
 * @return true when the caller should retry after readiness notification
 */
[[nodiscard]] static bool is_would_block(i32 error_code) {
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    if (error_code == EWOULDBLOCK) {
        return true;
    }
#endif
    return error_code == EAGAIN;
}

/**
 * write an entire byte slice to the open terminal descriptor, retrying partial writes.
 *
 * @param tty non-null open session handle
 * @param bytes byte slice to transmit
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on write failure
 */
[[nodiscard]] ExecStatus tty_write_all(TtySession* tty, ByteSlice bytes) {
    assert(tty != nullptr);
    assert(tty->is_open);
    u64 offset = 0;
    while (offset < bytes.len) {
        i64 written =
            write(tty->tty_fd, bytes.ptr + offset, static_cast(usize, bytes.len - offset));
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (is_would_block(errno)) {
                struct pollfd descriptor = { .fd = tty->tty_fd, .events = POLLOUT };
                static_cast(void, poll(&descriptor, 1, 50));
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (written == 0) {
            return STATUS_ERR_IO;
        }
        offset += static_cast(u64, written);
    }
    return STATUS_OK;
}

/**
 * drain currently available bytes from the terminal descriptor into the input parser.
 *
 * @param tty non-null open session handle
 * @param parser non-null input parser receiving read bytes
 * @return execution status; STATUS_OK on success, STATUS_ERR_IO on read error or EOF,
 * or parser push error
 */
[[nodiscard]] ExecStatus tty_read_input(TtySession* tty, InputParser* parser) {
    assert(tty != nullptr);
    assert(tty->is_open);
    assert(parser != nullptr);
    u8 buffer[4096];
    for (;;) {
        i64 count = read(tty->tty_fd, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (is_would_block(errno)) {
                return STATUS_OK;
            }
            return STATUS_ERR_IO;
        }
        if (count == 0) {
            return STATUS_ERR_IO;
        }
        TRY(input_parser_push(parser, slice_from_parts(buffer, static_cast(u64, count))));
    }
}

/**
 * enter the alternate screen and negotiate grapheme clustering, width mode, and kitty keys.
 *
 * @param tty non-null open session handle
 * @param parser non-null input parser used to consume capability replies
 * @return execution status; STATUS_OK on success or the first I/O or parser error
 */
[[nodiscard]] ExecStatus tty_negotiate(TtySession* tty, InputParser* parser) {
    assert(tty != nullptr);
    assert(tty->is_open);
    assert(parser != nullptr);
    TRY(tty_write_all(tty, SLICE_LIT("\x1b[?1049h\x1b[?2004h\x1b[?2027$p\x1b[?u\x1b[c")));
    CapabilityReplies first = { 0 };
    TRY(await_da1(tty, parser, &first));

    bool mode_2027_supported = first.mode_2027_value == 1U || first.mode_2027_value == 2U;
    if (first.got_mode_2027 && mode_2027_supported) {
        TRY(tty_write_all(tty, SLICE_LIT("\x1b[?2027h")));
        tty->grapheme_mode_enabled = true;
        tty->width_mode = WIDTH_MODE_UNICODE;
    } else {
        TRY(
            tty_write_all(tty, SLICE_LIT("\x1b[1;1H\xE2\x9D\xA4\xEF\xB8\x8F\x1b[6n\r\x1b[2K\x1b[c"))
        );
        CapabilityReplies probe = { 0 };
        TRY(await_da1(tty, parser, &probe));
        bool is_wide = probe.got_cursor_pos && probe.cursor_column >= 3U;
        if (is_wide) {
            tty->width_mode = WIDTH_MODE_UNICODE;
        } else {
            tty->width_mode = WIDTH_MODE_LEGACY;
        }
    }

    if (first.got_kitty) {
        TRY(tty_write_all(tty, SLICE_LIT("\x1b[>1u")));
        tty->kitty_enabled = true;
    }
    rebuild_restore_sequence(tty);
    return STATUS_OK;
}

/**
 * toggle SGR mouse reporting modes 1000, 1002, and 1006 and update the restore sequence.
 *
 * @param tty non-null open session handle
 * @param enabled true to enable mouse reporting, false to disable
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on write failure
 */
[[nodiscard]] ExecStatus tty_set_mouse(TtySession* tty, bool enabled) {
    assert(tty != nullptr);
    assert(tty->is_open);
    if (tty->mouse_enabled == enabled) {
        return STATUS_OK;
    }
    const char* sequence = MOUSE_DISABLE;
    if (enabled) {
        sequence = MOUSE_ENABLE;
    }
    TRY(tty_write_all(tty, slice_from_cstr(sequence)));
    tty->mouse_enabled = enabled;
    rebuild_restore_sequence(tty);
    return STATUS_OK;
}

/**
 * restore terminal state, suspend the process with SIGTSTP, and re-enter on resume.
 *
 * @param tty non-null open session handle
 * @return execution status; STATUS_OK on success or resume I/O error
 */
[[nodiscard]] ExecStatus tty_suspend(TtySession* tty) {
    assert(tty != nullptr);
    assert(tty->is_open);
    tty_signal_restore_tty(tty->tty_fd);
    tty_signal_raise_suspend();
    ExecStatus status = resume_terminal(tty);
    tty->resume_done = true;
    return status;
}

/**
 * wait for terminal input, signals, or readiness on optional extra poll entries.
 *
 * @param tty non-null open session handle
 * @param extra optional array of extra poll entries
 * @param extra_count number of entries in extra
 * @param timeout_ms timeout in milliseconds, or negative for unbounded wait
 * @param out_flags non-null output receiving TTY_POLL_* flags
 * @return execution status; STATUS_OK on success or the first poll or signal-handling error
 */
[[nodiscard]] ExecStatus tty_poll(
    TtySession* tty,
    PollEntry* extra,
    u32 extra_count,
    i32 timeout_ms,
    u32* out_flags
) {
    assert(tty != nullptr);
    assert(tty->is_open);
    assert(out_flags != nullptr);
    assert(extra_count <= PROC_POLL_MAX - 2U);
    assert(extra_count == 0 || extra != nullptr);

    *out_flags = 0;
    for (u32 index = 0; index < extra_count; index += 1U) {
        extra[index].revents = 0;
    }

    TRY(collect_signals(tty, out_flags));
    if (*out_flags != 0) {
        return STATUS_OK;
    }

    PollEntry entries[PROC_POLL_MAX];
    entries[0] = (PollEntry){ .fd = tty->tty_fd, .events = PROC_POLL_IN };
    entries[1] = (PollEntry){ .fd = tty_signal_fd(), .events = PROC_POLL_IN };
    for (u32 index = 0; index < extra_count; index += 1U) {
        entries[2U + index] = extra[index];
    }

    bool expired = false;
    TRY(poll_wait(entries, 2U + extra_count, timeout_ms, &expired));
    if (expired) {
        *out_flags |= TTY_POLL_TIMEOUT;
        return STATUS_OK;
    }
    for (u32 index = 0; index < extra_count; index += 1U) {
        extra[index].revents = entries[2U + index].revents;
        if (extra[index].revents != 0) {
            *out_flags |= TTY_POLL_EXTRA;
        }
    }

    TRY(collect_signals(tty, out_flags));
    if (entries[0].revents != 0) {
        *out_flags |= TTY_POLL_INPUT;
    }
    return STATUS_OK;
}
