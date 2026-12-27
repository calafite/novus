/*
 * author: Walter Linhares
 * created: 2026-09-19
 * modified: 2026-12-27
 */
#include "term/tty.h"

#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"
#include "text/width.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

constexpr uint32_t TTY_NEGOTIATE_TIMEOUT_MS = 100;
constexpr uint32_t TTY_RESTORE_CAP = 128;
constexpr uint32_t TTY_SIGBUS_PATH_CAP = 4096;
static const char MOUSE_ENABLE[] = "\x1b[?1000h\x1b[?1002h\x1b[?1006h";
static const char MOUSE_DISABLE[] = "\x1b[?1006l\x1b[?1002l\x1b[?1000l";

static volatile sig_atomic_t g_winch_pending = 0;
static volatile sig_atomic_t g_tstp_pending = 0;
static volatile sig_atomic_t g_cont_pending = 0;
static volatile sig_atomic_t g_crash_armed = 0;

static int32_t g_sig_pipe[2] = { -1, -1 };
static int32_t g_tty_fd = -1;
static struct termios g_saved_termios;
static uint8_t g_restore_bytes[TTY_RESTORE_CAP];
static uint32_t g_restore_len = 0;
static uint8_t g_sigbus_path[TTY_SIGBUS_PATH_CAP];
static uint32_t g_sigbus_path_len = 0;

static void write_raw(int32_t fd, const uint8_t* bytes, uint32_t len) {
    uint32_t off = 0;
    while (off < len) {
        int64_t n = write(fd, bytes + off, (size_t)(len - off));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        off += u32_from_u64((uint64_t)n);
    }
}

static void write_diag(const char* text, uint32_t len) {
    write_raw(STDERR_FILENO, (const uint8_t*)text, len);
}

static void on_notify_signal(int32_t sig) {
    int32_t saved_errno = errno;
    if (sig == SIGWINCH) {
        g_winch_pending = 1;
    } else if (sig == SIGTSTP) {
        g_tstp_pending = 1;
    } else if (sig == SIGCONT) {
        g_cont_pending = 1;
    }
    if (g_sig_pipe[1] >= 0) {
        uint8_t byte = 1;
        int64_t ignored = write(g_sig_pipe[1], &byte, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

static void on_crash_signal(int32_t sig) {
    if (g_crash_armed != 0 && g_tty_fd >= 0) {
        write_raw(g_tty_fd, g_restore_bytes, g_restore_len);
        (void)tcsetattr(g_tty_fd, TCSAFLUSH, &g_saved_termios);
    }
    if (sig == SIGBUS) {
        constexpr char PREFIX[] = "novus: mapped file was truncated (SIGBUS): ";
        write_diag(PREFIX, (uint32_t)(sizeof(PREFIX) - 1U));
        write_raw(STDERR_FILENO, g_sigbus_path, g_sigbus_path_len);
        write_diag("\n", 1U);
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(sig, &dfl, nullptr);
    raise(sig);
}

static void append_restore(const char* text) {
    uint32_t len = u32_from_u64((uint64_t)strlen(text));
    assert(g_restore_len + len <= TTY_RESTORE_CAP);
    memcpy(g_restore_bytes + g_restore_len, text, (size_t)len);
    g_restore_len += len;
}

static void rebuild_restore_sequence(const TtySession* tty) {
    g_restore_len = 0;
    if (tty->mouse_enabled) {
        append_restore(MOUSE_DISABLE);
    }
    if (tty->kitty_enabled) {
        append_restore("\x1b[<u");
    }
    if (tty->grapheme_mode_enabled) {
        append_restore("\x1b[?2027l");
    }
    append_restore("\x1b[?2004l\x1b[0 q\x1b[?25h\x1b[0m\x1b[?1049l");
}

static ExecStatus set_raw_mode(int32_t fd) {
    struct termios raw = g_saved_termios;
    raw.c_iflag &= (tcflag_t) ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= (tcflag_t)~OPOST;
    raw.c_lflag &= (tcflag_t) ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= (tcflag_t) ~(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSAFLUSH, &raw) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

static void query_window_size(TtySession* tty) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl(tty->tty_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        tty->rows = ws.ws_row;
        tty->cols = ws.ws_col;
    } else if (tty->rows == 0 || tty->cols == 0) {
        tty->rows = 24;
        tty->cols = 80;
    }
}

static ExecStatus install_handler(int32_t sig, void (*handler)(int32_t), int32_t flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = flags;
    if (sigaction(sig, &sa, nullptr) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

static void reset_handler(int32_t sig) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(sig, &sa, nullptr);
}

static ExecStatus install_handlers(void) {
    constexpr int32_t NOTIFY_SIGNALS[] = { SIGWINCH, SIGTSTP, SIGCONT };
    constexpr int32_t CRASH_SIGNALS[] = { SIGABRT, SIGSEGV, SIGBUS, SIGFPE };
    for (uint32_t i = 0; i < 3U; i += 1U) {
        ExecStatus st = install_handler(NOTIFY_SIGNALS[i], on_notify_signal, SA_RESTART);
        if (st != STATUS_OK) {
            return st;
        }
    }
    for (uint32_t i = 0; i < 4U; i += 1U) {
        ExecStatus st = install_handler(CRASH_SIGNALS[i], on_crash_signal, 0);
        if (st != STATUS_OK) {
            return st;
        }
    }
    g_crash_armed = 1;
    return STATUS_OK;
}

static void uninstall_handlers(void) {
    constexpr int32_t ALL_SIGNALS[] = {
        SIGWINCH, SIGTSTP, SIGCONT, SIGABRT, SIGSEGV, SIGBUS, SIGFPE,
    };
    g_crash_armed = 0;
    for (uint32_t i = 0; i < 7U; i += 1U) {
        reset_handler(ALL_SIGNALS[i]);
    }
}

static ExecStatus emit_enter_sequences(TtySession* tty) {
    ExecStatus st = tty_write_all(tty, slice_from_cstr("\x1b[?1049h\x1b[?2004h"));
    if (st != STATUS_OK) {
        return st;
    }
    if (tty->grapheme_mode_enabled) {
        st = tty_write_all(tty, slice_from_cstr("\x1b[?2027h"));
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (tty->kitty_enabled) {
        st = tty_write_all(tty, slice_from_cstr("\x1b[>1u"));
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (tty->mouse_enabled) {
        return tty_write_all(tty, slice_from_cstr(MOUSE_ENABLE));
    }
    return STATUS_OK;
}

static ExecStatus resume_terminal(TtySession* tty) {
    ExecStatus st = install_handlers();
    if (st != STATUS_OK) {
        return st;
    }
    st = set_raw_mode(tty->tty_fd);
    if (st != STATUS_OK) {
        return st;
    }
    st = emit_enter_sequences(tty);
    if (st != STATUS_OK) {
        return st;
    }
    query_window_size(tty);
    return STATUS_OK;
}

static void drain_signal_pipe(void) {
    uint8_t sink[64];
    for (;;) {
        int64_t n = read(g_sig_pipe[0], sink, sizeof(sink));
        if (n <= 0) {
            return;
        }
    }
}

static void close_signal_pipe(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        if (g_sig_pipe[i] >= 0) {
            close(g_sig_pipe[i]);
            g_sig_pipe[i] = -1;
        }
    }
}

static ExecStatus open_signal_pipe(void) {
    if (pipe(g_sig_pipe) != 0) {
        g_sig_pipe[0] = -1;
        g_sig_pipe[1] = -1;
        return STATUS_ERR_IO;
    }
    for (uint32_t i = 0; i < 2U; i += 1U) {
        int32_t flags = fcntl(g_sig_pipe[i], F_GETFL, 0);
        if (flags < 0 || fcntl(g_sig_pipe[i], F_SETFL, flags | O_NONBLOCK) != 0
            || fcntl(g_sig_pipe[i], F_SETFD, FD_CLOEXEC) != 0) {
            close_signal_pipe();
            return STATUS_ERR_IO;
        }
    }
    return STATUS_OK;
}

bool tty_is_stdio_interactive(void) {
    return isatty(STDIN_FILENO) != 0 && isatty(STDOUT_FILENO) != 0;
}

void tty_set_sigbus_path(ByteSlice path) {
    assert(path.ptr != nullptr || path.len == 0);
    uint32_t len = u32_from_u64(min_u64(path.len, (uint64_t)TTY_SIGBUS_PATH_CAP));
    if (len > 0) {
        memcpy(g_sigbus_path, path.ptr, (size_t)len);
    }
    g_sigbus_path_len = len;
}

[[nodiscard]] ExecStatus tty_open(TtySession* tty) {
    assert(tty != nullptr);
    *tty = (TtySession){ .tty_fd = -1, .width_mode = WIDTH_MODE_UNICODE };

    int32_t fd = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return STATUS_ERR_IO;
    }
    if (tcgetattr(fd, &g_saved_termios) != 0) {
        close(fd);
        return STATUS_ERR_IO;
    }
    ExecStatus st = open_signal_pipe();
    if (st != STATUS_OK) {
        close(fd);
        return st;
    }
    st = set_raw_mode(fd);
    if (st != STATUS_OK) {
        close_signal_pipe();
        close(fd);
        return st;
    }

    tty->tty_fd = fd;
    tty->is_open = true;
    query_window_size(tty);
    rebuild_restore_sequence(tty);
    g_tty_fd = fd;
    g_winch_pending = 0;
    g_tstp_pending = 0;
    g_cont_pending = 0;

    st = install_handlers();
    if (st != STATUS_OK) {
        tty_close(tty);
        return st;
    }
    return STATUS_OK;
}

void tty_close(TtySession* tty) {
    assert(tty != nullptr);
    if (!tty->is_open) {
        return;
    }
    uninstall_handlers();
    rebuild_restore_sequence(tty);
    write_raw(tty->tty_fd, g_restore_bytes, g_restore_len);
    (void)tcsetattr(tty->tty_fd, TCSAFLUSH, &g_saved_termios);
    close_signal_pipe();
    close(tty->tty_fd);
    g_tty_fd = -1;
    *tty = (TtySession){ .tty_fd = -1 };
}

[[nodiscard]] ExecStatus tty_write_all(TtySession* tty, ByteSlice bytes) {
    assert(tty != nullptr);
    assert(tty->is_open);
    uint64_t off = 0;
    while (off < bytes.len) {
        int64_t n = write(tty->tty_fd, bytes.ptr + off, (size_t)(bytes.len - off));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = tty->tty_fd, .events = POLLOUT };
                (void)poll(&pfd, 1, 50);
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            return STATUS_ERR_IO;
        }
        off += (uint64_t)n;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tty_read_input(TtySession* tty, InputParser* parser) {
    assert(tty != nullptr);
    assert(tty->is_open);
    assert(parser != nullptr);
    uint8_t buf[4096];
    for (;;) {
        int64_t n = read(tty->tty_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return STATUS_OK;
            }
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            return STATUS_ERR_IO;
        }
        ExecStatus st = input_parser_push(parser, slice_from_parts(buf, (uint64_t)n));
        if (st != STATUS_OK) {
            return st;
        }
    }
}

typedef struct {
    bool got_da1;
    bool got_kitty;
    bool got_mode_2027;
    uint8_t mode_2027_value;
    bool got_cursor_pos;
    uint32_t cursor_col;
} Replies;

static ExecStatus absorb_events(InputParser* parser, Replies* replies) {
    for (;;) {
        InputEvent ev = { 0 };
        bool has_event = false;
        ExecStatus st = input_parser_next(parser, &ev, &has_event);
        if (st != STATUS_OK) {
            return st;
        }
        if (!has_event) {
            return STATUS_OK;
        }
        switch (ev.kind) {
        case INPUT_EVENT_DA1:
            replies->got_da1 = true;
            break;
        case INPUT_EVENT_KITTY_CAPS:
            replies->got_kitty = true;
            break;
        case INPUT_EVENT_DEC_MODE_REPORT:
            if (ev.param_a == 2027U) {
                replies->got_mode_2027 = true;
                replies->mode_2027_value = ev.mode_value;
            }
            break;
        case INPUT_EVENT_CURSOR_POS:
            replies->got_cursor_pos = true;
            replies->cursor_col = ev.param_b;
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

static ExecStatus await_da1(TtySession* tty, InputParser* parser, Replies* replies) {
    uint64_t deadline = fs_monotonic_ns() + (uint64_t)TTY_NEGOTIATE_TIMEOUT_MS * 1000000ULL;
    for (;;) {
        ExecStatus st = absorb_events(parser, replies);
        if (st != STATUS_OK || replies->got_da1) {
            return st;
        }
        uint64_t now = fs_monotonic_ns();
        if (now >= deadline) {
            return STATUS_OK;
        }
        uint64_t remaining_ms = (deadline - now + 999999ULL) / 1000000ULL;
        struct pollfd pfd = { .fd = tty->tty_fd, .events = POLLIN };
        int32_t ready = poll(&pfd, 1, i32_from_u64(remaining_ms));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (ready == 0) {
            return STATUS_OK;
        }
        st = tty_read_input(tty, parser);
        if (st != STATUS_OK) {
            return st;
        }
    }
}

[[nodiscard]] ExecStatus tty_negotiate(TtySession* tty, InputParser* parser) {
    assert(tty != nullptr);
    assert(tty->is_open);
    assert(parser != nullptr);
    ExecStatus st =
        tty_write_all(tty, slice_from_cstr("\x1b[?1049h\x1b[?2004h\x1b[?2027$p\x1b[?u\x1b[c"));
    if (st != STATUS_OK) {
        return st;
    }
    Replies first = { 0 };
    st = await_da1(tty, parser, &first);
    if (st != STATUS_OK) {
        return st;
    }

    if (first.got_mode_2027 && (first.mode_2027_value == 1U || first.mode_2027_value == 2U)) {
        st = tty_write_all(tty, slice_from_cstr("\x1b[?2027h"));
        if (st != STATUS_OK) {
            return st;
        }
        tty->grapheme_mode_enabled = true;
        tty->width_mode = WIDTH_MODE_UNICODE;
    } else {
        st = tty_write_all(
            tty, slice_from_cstr("\x1b[1;1H\xE2\x9D\xA4\xEF\xB8\x8F\x1b[6n\r\x1b[2K\x1b[c")
        );
        if (st != STATUS_OK) {
            return st;
        }
        Replies probe = { 0 };
        st = await_da1(tty, parser, &probe);
        if (st != STATUS_OK) {
            return st;
        }
        bool wide = probe.got_cursor_pos && probe.cursor_col >= 3U;
        tty->width_mode = wide ? WIDTH_MODE_UNICODE : WIDTH_MODE_LEGACY;
    }

    if (first.got_kitty) {
        st = tty_write_all(tty, slice_from_cstr("\x1b[>1u"));
        if (st != STATUS_OK) {
            return st;
        }
        tty->kitty_enabled = true;
    }
    rebuild_restore_sequence(tty);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tty_set_mouse(TtySession* tty, bool enabled) {
    assert(tty != nullptr);
    assert(tty->is_open);
    if (tty->mouse_enabled == enabled) {
        return STATUS_OK;
    }
    ExecStatus st = tty_write_all(tty, slice_from_cstr(enabled ? MOUSE_ENABLE : MOUSE_DISABLE));
    if (st != STATUS_OK) {
        return st;
    }
    tty->mouse_enabled = enabled;
    rebuild_restore_sequence(tty);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tty_suspend(TtySession* tty) {
    assert(tty != nullptr);
    assert(tty->is_open);
    write_raw(tty->tty_fd, g_restore_bytes, g_restore_len);
    (void)tcsetattr(tty->tty_fd, TCSAFLUSH, &g_saved_termios);
    reset_handler(SIGTSTP);
    raise(SIGTSTP);
    ExecStatus st = resume_terminal(tty);
    tty->resume_done = true;
    return st;
}

static ExecStatus collect_signals(TtySession* tty, uint32_t* flags) {
    drain_signal_pipe();
    if (g_tstp_pending != 0) {
        g_tstp_pending = 0;
        ExecStatus st = tty_suspend(tty);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (g_cont_pending != 0 || tty->resume_done) {
        bool already_resumed = tty->resume_done;
        g_cont_pending = 0;
        tty->resume_done = false;
        if (!already_resumed) {
            ExecStatus st = resume_terminal(tty);
            if (st != STATUS_OK) {
                return st;
            }
        }
        *flags |= TTY_POLL_RESUMED | TTY_POLL_RESIZED;
    }
    if (g_winch_pending != 0) {
        g_winch_pending = 0;
        query_window_size(tty);
        *flags |= TTY_POLL_RESIZED;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tty_poll(
    TtySession* tty,
    PollEntry* extra,
    uint32_t extra_count,
    int32_t timeout_ms,
    uint32_t* out_flags
) {
    assert(tty != nullptr);
    assert(tty->is_open);
    assert(out_flags != nullptr);
    assert(extra_count <= PROC_POLL_MAX - 2U);
    assert(extra_count == 0 || extra != nullptr);

    *out_flags = 0;
    for (uint32_t i = 0; i < extra_count; i += 1U) {
        extra[i].revents = 0;
    }

    ExecStatus st = collect_signals(tty, out_flags);
    if (st != STATUS_OK || *out_flags != 0) {
        return st;
    }

    PollEntry entries[PROC_POLL_MAX];
    entries[0] = (PollEntry){ .fd = tty->tty_fd, .events = PROC_POLL_IN };
    entries[1] = (PollEntry){ .fd = g_sig_pipe[0], .events = PROC_POLL_IN };
    for (uint32_t i = 0; i < extra_count; i += 1U) {
        entries[2U + i] = extra[i];
    }

    bool expired = false;
    st = poll_wait(entries, 2U + extra_count, timeout_ms, &expired);
    if (st != STATUS_OK) {
        return st;
    }
    if (expired) {
        *out_flags |= TTY_POLL_TIMEOUT;
        return STATUS_OK;
    }
    for (uint32_t i = 0; i < extra_count; i += 1U) {
        extra[i].revents = entries[2U + i].revents;
        if (extra[i].revents != 0) {
            *out_flags |= TTY_POLL_EXTRA;
        }
    }

    st = collect_signals(tty, out_flags);
    if (st != STATUS_OK) {
        return st;
    }
    if (entries[0].revents != 0) {
        *out_flags |= TTY_POLL_INPUT;
    }
    return STATUS_OK;
}
