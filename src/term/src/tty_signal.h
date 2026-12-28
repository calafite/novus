/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 TTY_SIGNAL_RESTORE_CAP = 128U;

/**
 * create the non-blocking close-on-exec signal notification self-pipe.
 *
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on failure
 */
[[nodiscard]] ExecStatus tty_signal_open_pipe(void);

/**
 * close both ends of the signal notification self-pipe if open.
 */
void tty_signal_close_pipe(void);

/**
 * return the read end descriptor of the signal notification self-pipe, or -1 if closed.
 *
 * @return pipe read file descriptor or -1
 */
[[nodiscard]] i32 tty_signal_fd(void);

/**
 * drain pending notification bytes from the non-blocking signal pipe.
 */
void tty_signal_drain(void);

/**
 * bind the terminal descriptor used by crash restoration and clear pending flags on open.
 *
 * passing a non-negative descriptor clears pending resize, suspend, and resume flags;
 * passing -1 detaches the active terminal descriptor.
 *
 * @param descriptor open terminal descriptor, or -1 to unbind
 */
void tty_signal_bind_fd(i32 descriptor);

/**
 * snapshot the terminal attributes to restore on close, suspend, or fatal signal.
 *
 * @param descriptor open terminal descriptor
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on tcgetattr failure
 */
[[nodiscard]] ExecStatus tty_signal_capture_termios(i32 descriptor);

/**
 * configure the given terminal descriptor into raw non-echo mode from saved attributes.
 *
 * @param descriptor open terminal descriptor
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on tcsetattr failure
 */
[[nodiscard]] ExecStatus tty_signal_apply_raw(i32 descriptor);

/**
 * replace the cached terminal exit and crash restore escape sequence.
 *
 * disarms crash restoration while updating the buffer to avoid exposing a partial sequence.
 *
 * @param bytes restore sequence byte slice, at most TTY_SIGNAL_RESTORE_CAP bytes
 */
void tty_signal_set_restore(ByteSlice bytes);

/**
 * write the cached restore sequence and reapply the saved terminal attributes.
 *
 * @param descriptor open terminal descriptor
 */
void tty_signal_restore_tty(i32 descriptor);

/**
 * record the path reported on stderr if the process terminates with SIGBUS.
 *
 * @param path file path byte slice, truncated internally to the diagnostic buffer size
 */
void tty_signal_set_sigbus(ByteSlice path);

/**
 * install notification and crash restoration signal handlers without arming crash restore.
 *
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on sigaction failure
 */
[[nodiscard]] ExecStatus tty_signal_install(void);

/**
 * disarm crash restoration and reset all installed signal handlers to default.
 */
void tty_signal_uninstall(void);

/**
 * arm terminal restoration inside the fatal crash signal handler.
 */
void tty_signal_arm_crash(void);

/**
 * disarm terminal restoration inside the fatal crash signal handler.
 */
void tty_signal_disarm_crash(void);

/**
 * reset SIGTSTP to the default action and suspend the current process.
 */
void tty_signal_raise_suspend(void);

/**
 * consume and clear the pending SIGWINCH notification flag.
 *
 * @return true when a resize signal was pending
 */
[[nodiscard]] bool tty_signal_take_winch(void);

/**
 * consume and clear the pending SIGTSTP notification flag.
 *
 * @return true when a suspend signal was pending
 */
[[nodiscard]] bool tty_signal_take_tstp(void);

/**
 * consume and clear the pending SIGCONT notification flag.
 *
 * @return true when a resume signal was pending
 */
[[nodiscard]] bool tty_signal_take_cont(void);
