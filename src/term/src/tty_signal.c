/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "tty_signal.h"

#include "core/types.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static constexpr u32 TTY_SIGNAL_SIGBUS_CAP = 4096U;

/**
 * process-wide signal and crash restoration state accessed from async-signal-safe handlers.
 * only one interactive terminal session is active per process.
 */
static volatile sig_atomic_t g_winch_pending = 0;
static volatile sig_atomic_t g_tstp_pending = 0;
static volatile sig_atomic_t g_cont_pending = 0;
static volatile sig_atomic_t g_crash_armed = 0;

static i32 g_sig_pipe[2] = { -1, -1 };
static i32 g_tty_fd = -1;
static struct termios g_saved_termios;
static u8 g_restore_bytes[TTY_SIGNAL_RESTORE_CAP];
static u32 g_restore_len = 0;
static u8 g_sigbus_path[TTY_SIGNAL_SIGBUS_CAP];
static u32 g_sigbus_path_len = 0;

/**
 * write bytes directly to a file descriptor in an async-signal-safe retry loop.
 *
 * @param descriptor target file descriptor
 * @param bytes source buffer pointer
 * @param length number of bytes to write
 */
static void write_raw(i32 descriptor, const u8* bytes, u32 length) {
    u32 offset = 0;
    while (offset < length) {
        i64 written = write(descriptor, bytes + offset, static_cast(usize, length - offset));
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (written == 0) {
            return;
        }
        offset += narrow_u32(static_cast(u64, written));
    }
}

/**
 * write an ASCII diagnostic literal directly to stderr.
 *
 * @param text non-null byte pointer
 * @param length byte count to emit
 */
static void write_diag(const char* text, u32 length) {
    write_raw(STDERR_FILENO, reinterpret_cast(const u8*, text), length);
}

/**
 * async-signal-safe handler recording resize, suspend, and resume notifications.
 *
 * @param sig POSIX signal number delivered to the process
 */
static void on_notify_signal(i32 sig) {
    i32 saved_errno = errno;
    if (sig == SIGWINCH) {
        g_winch_pending = 1;
    } else if (sig == SIGTSTP) {
        g_tstp_pending = 1;
    } else if (sig == SIGCONT) {
        g_cont_pending = 1;
    }
    if (g_sig_pipe[1] >= 0) {
        u8 byte = 1U;
        i64 ignored = write(g_sig_pipe[1], &byte, 1);
        static_cast(void, ignored);
    }
    errno = saved_errno;
}

/**
 * async-signal-safe handler restoring terminal modes before re-raising a fatal signal.
 *
 * @param sig fatal POSIX signal number
 */
static void on_crash_signal(i32 sig) {
    if (g_crash_armed != 0 && g_tty_fd >= 0) {
        write_raw(g_tty_fd, g_restore_bytes, g_restore_len);
        static_cast(void, tcsetattr(g_tty_fd, TCSAFLUSH, &g_saved_termios));
    }
    if (sig == SIGBUS) {
        constexpr char PREFIX[] = "novus: mapped file was truncated (SIGBUS): ";
        write_diag(PREFIX, static_cast(u32, sizeof(PREFIX) - 1U));
        write_raw(STDERR_FILENO, g_sigbus_path, g_sigbus_path_len);
        write_diag("\n", 1U);
    }
    struct sigaction default_action;
    memset(&default_action, 0, sizeof(default_action));
    default_action.sa_handler = SIG_DFL;
    sigemptyset(&default_action.sa_mask);
    static_cast(void, sigaction(sig, &default_action, nullptr));
    raise(sig);
}

/**
 * install a signal handler with the specified sigaction flags.
 *
 * @param sig POSIX signal number
 * @param handler signal callback function
 * @param flags sigaction sa_flags bitmask
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on sigaction failure
 */
[[nodiscard]] static ExecStatus install_handler(i32 sig, void (*handler)(i32), i32 flags) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = flags;
    if (sigaction(sig, &action, nullptr) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * restore the default POSIX action for the given signal.
 *
 * @param sig POSIX signal number
 */
static void reset_handler(i32 sig) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    static_cast(void, sigaction(sig, &action, nullptr));
}

/**
 * create the non-blocking close-on-exec signal notification self-pipe.
 *
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on failure
 */
[[nodiscard]] ExecStatus tty_signal_open_pipe(void) {
    if (pipe(g_sig_pipe) != 0) {
        g_sig_pipe[0] = -1;
        g_sig_pipe[1] = -1;
        return STATUS_ERR_IO;
    }
    for (u32 index = 0; index < 2U; index += 1U) {
        i32 flags = fcntl(g_sig_pipe[index], F_GETFL, 0);
        if (flags < 0) {
            tty_signal_close_pipe();
            return STATUS_ERR_IO;
        }
        if (fcntl(g_sig_pipe[index], F_SETFL, flags | O_NONBLOCK) != 0) {
            tty_signal_close_pipe();
            return STATUS_ERR_IO;
        }
        if (fcntl(g_sig_pipe[index], F_SETFD, FD_CLOEXEC) != 0) {
            tty_signal_close_pipe();
            return STATUS_ERR_IO;
        }
    }
    return STATUS_OK;
}

/**
 * close both ends of the signal notification self-pipe if open.
 */
void tty_signal_close_pipe(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        if (g_sig_pipe[index] >= 0) {
            close(g_sig_pipe[index]);
            g_sig_pipe[index] = -1;
        }
    }
}

/**
 * return the read end descriptor of the signal notification self-pipe, or -1 if closed.
 *
 * @return pipe read file descriptor or -1
 */
[[nodiscard]] i32 tty_signal_fd(void) {
    return g_sig_pipe[0];
}

/**
 * drain pending notification bytes from the non-blocking signal pipe.
 */
void tty_signal_drain(void) {
    u8 sink[64];
    for (;;) {
        i64 count = read(g_sig_pipe[0], sink, sizeof(sink));
        if (count <= 0) {
            return;
        }
    }
}

/**
 * bind the terminal descriptor used by crash restoration and clear pending flags on open.
 *
 * @param descriptor open terminal descriptor, or -1 to unbind
 */
void tty_signal_bind_fd(i32 descriptor) {
    g_tty_fd = descriptor;
    if (descriptor >= 0) {
        g_winch_pending = 0;
        g_tstp_pending = 0;
        g_cont_pending = 0;
    }
}

/**
 * snapshot the terminal attributes to restore on close, suspend, or fatal signal.
 *
 * @param descriptor open terminal descriptor
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on tcgetattr failure
 */
[[nodiscard]] ExecStatus tty_signal_capture_termios(i32 descriptor) {
    if (tcgetattr(descriptor, &g_saved_termios) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * configure the given terminal descriptor into raw non-echo mode from saved attributes.
 *
 * @param descriptor open terminal descriptor
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on tcsetattr failure
 */
[[nodiscard]] ExecStatus tty_signal_apply_raw(i32 descriptor) {
    struct termios raw = g_saved_termios;
    raw.c_iflag &=
        static_cast(tcflag_t, ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON));
    raw.c_oflag &= static_cast(tcflag_t, ~OPOST);
    raw.c_lflag &= static_cast(tcflag_t, ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN));
    raw.c_cflag &= static_cast(tcflag_t, ~(CSIZE | PARENB));
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(descriptor, TCSAFLUSH, &raw) != 0) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/**
 * replace the cached terminal exit and crash restore escape sequence.
 *
 * @param bytes restore sequence byte slice, at most TTY_SIGNAL_RESTORE_CAP bytes
 */
void tty_signal_set_restore(ByteSlice bytes) {
    assert(bytes.ptr != nullptr || bytes.len == 0);
    assert(bytes.len <= static_cast(u64, TTY_SIGNAL_RESTORE_CAP));
    u32 length = narrow_u32(bytes.len);
    sig_atomic_t was_armed = g_crash_armed;
    g_crash_armed = 0;
    if (length > 0U) {
        memcpy(g_restore_bytes, bytes.ptr, static_cast(usize, length));
    }
    g_restore_len = length;
    g_crash_armed = was_armed;
}

/**
 * write the cached restore sequence and reapply the saved terminal attributes.
 *
 * @param descriptor open terminal descriptor
 */
void tty_signal_restore_tty(i32 descriptor) {
    write_raw(descriptor, g_restore_bytes, g_restore_len);
    static_cast(void, tcsetattr(descriptor, TCSAFLUSH, &g_saved_termios));
}

/**
 * record the path reported on stderr if the process terminates with SIGBUS.
 *
 * @param path file path byte slice, truncated internally to the diagnostic buffer size
 */
void tty_signal_set_sigbus(ByteSlice path) {
    assert(path.ptr != nullptr || path.len == 0);
    u32 length = narrow_u32(min_u64(path.len, static_cast(u64, TTY_SIGNAL_SIGBUS_CAP)));
    if (length > 0U) {
        memcpy(g_sigbus_path, path.ptr, static_cast(usize, length));
    }
    g_sigbus_path_len = length;
}

/**
 * install notification and crash restoration signal handlers without arming crash restore.
 *
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on sigaction failure
 */
[[nodiscard]] ExecStatus tty_signal_install(void) {
    constexpr i32 NOTIFY_SIGNALS[3] = { SIGWINCH, SIGTSTP, SIGCONT };
    constexpr i32 CRASH_SIGNALS[4] = { SIGABRT, SIGSEGV, SIGBUS, SIGFPE };
    for (u32 index = 0; index < 3U; index += 1U) {
        TRY(install_handler(NOTIFY_SIGNALS[index], on_notify_signal, SA_RESTART));
    }
    for (u32 index = 0; index < 4U; index += 1U) {
        TRY(install_handler(CRASH_SIGNALS[index], on_crash_signal, 0));
    }
    return STATUS_OK;
}

/**
 * disarm crash restoration and reset all installed signal handlers to default.
 */
void tty_signal_uninstall(void) {
    constexpr i32 ALL_SIGNALS[7] = {
        SIGWINCH, SIGTSTP, SIGCONT, SIGABRT, SIGSEGV, SIGBUS, SIGFPE,
    };
    g_crash_armed = 0;
    for (u32 index = 0; index < 7U; index += 1U) {
        reset_handler(ALL_SIGNALS[index]);
    }
}

/**
 * arm terminal restoration inside the fatal crash signal handler.
 */
void tty_signal_arm_crash(void) {
    g_crash_armed = 1;
}

/**
 * disarm terminal restoration inside the fatal crash signal handler.
 */
void tty_signal_disarm_crash(void) {
    g_crash_armed = 0;
}

/**
 * reset SIGTSTP to the default action and suspend the current process.
 */
void tty_signal_raise_suspend(void) {
    reset_handler(SIGTSTP);
    raise(SIGTSTP);
}

/**
 * consume and clear the pending SIGWINCH notification flag.
 *
 * @return true when a resize signal was pending
 */
[[nodiscard]] bool tty_signal_take_winch(void) {
    if (g_winch_pending == 0) {
        return false;
    }
    g_winch_pending = 0;
    return true;
}

/**
 * consume and clear the pending SIGTSTP notification flag.
 *
 * @return true when a suspend signal was pending
 */
[[nodiscard]] bool tty_signal_take_tstp(void) {
    if (g_tstp_pending == 0) {
        return false;
    }
    g_tstp_pending = 0;
    return true;
}

/**
 * consume and clear the pending SIGCONT notification flag.
 *
 * @return true when a resume signal was pending
 */
[[nodiscard]] bool tty_signal_take_cont(void) {
    if (g_cont_pending == 0) {
        return false;
    }
    g_cont_pending = 0;
    return true;
}
