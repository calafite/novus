/*
 * author: Walter Linhares
 * created: 2026-09-19
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/width.h"

typedef struct InputParser InputParser;
typedef struct TtySession TtySession;

constexpr u32 TTY_POLL_INPUT = 1U << 0;
constexpr u32 TTY_POLL_RESIZED = 1U << 1;
constexpr u32 TTY_POLL_RESUMED = 1U << 2;
constexpr u32 TTY_POLL_TIMEOUT = 1U << 3;
constexpr u32 TTY_POLL_EXTRA = 1U << 4;

/**
 * allocate an unopened terminal session backed by the given allocator.
 *
 * leaves out_tty set to null on error.
 *
 * @param allocator valid allocator owning the session handle
 * @param out_tty non-null output receiving the created session handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus tty_create(Allocator allocator, TtySession** out_tty);

/**
 * close a terminal session if open and release its handle.
 *
 * safely ignores a null session pointer.
 *
 * @param tty session handle to destroy, or null for a no-op
 */
void tty_destroy(TtySession* tty);

/**
 * report whether standard input and output are both attached to terminals.
 *
 * @return true when both stdin and stdout refer to interactive ttys
 */
[[nodiscard]] bool tty_is_stdio_interactive(void);

/**
 * record the path reported on stderr if the process terminates with SIGBUS.
 *
 * @param path file path byte slice, truncated internally to the diagnostic buffer size
 */
void tty_set_sigbus_path(ByteSlice path);

/**
 * open /dev/tty in raw non-blocking mode and arm signal and crash handlers.
 *
 * @param tty non-null session handle
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on device or handler failure
 */
[[nodiscard]] ExecStatus tty_open(TtySession* tty);

/**
 * restore terminal attributes, disarm handlers, and close the device descriptor.
 *
 * safe to call on an already closed session.
 *
 * @param tty non-null session handle
 */
void tty_close(TtySession* tty);

/**
 * report whether the terminal session is currently open.
 *
 * @param tty non-null session handle
 * @return true when open
 */
[[nodiscard]] bool tty_is_open(const TtySession* tty);

/**
 * return the last queried terminal height in rows.
 *
 * @param tty non-null session handle
 * @return terminal row count
 */
[[nodiscard]] u16 tty_rows(const TtySession* tty);

/**
 * return the last queried terminal width in columns.
 *
 * @param tty non-null session handle
 * @return terminal column count
 */
[[nodiscard]] u16 tty_cols(const TtySession* tty);

/**
 * return the negotiated Unicode display width mode.
 *
 * @param tty non-null session handle
 * @return active WidthMode
 */
[[nodiscard]] WidthMode tty_width_mode(const TtySession* tty);

/**
 * report whether kitty keyboard protocol enhancement was enabled.
 *
 * @param tty non-null session handle
 * @return true when enabled
 */
[[nodiscard]] bool tty_kitty_enabled(const TtySession* tty);

/**
 * report whether DEC mode 2027 grapheme clustering was enabled.
 *
 * @param tty non-null session handle
 * @return true when enabled
 */
[[nodiscard]] bool tty_grapheme_enabled(const TtySession* tty);

/**
 * report whether SGR mouse reporting is currently enabled.
 *
 * @param tty non-null session handle
 * @return true when enabled
 */
[[nodiscard]] bool tty_mouse_enabled(const TtySession* tty);

/**
 * report whether the session recently resumed from an inline suspend request.
 *
 * @param tty non-null session handle
 * @return true when a resume notification is pending collection
 */
[[nodiscard]] bool tty_is_resume_done(const TtySession* tty);

/**
 * write an entire byte slice to the open terminal descriptor, retrying partial writes.
 *
 * @param tty non-null open session handle
 * @param bytes byte slice to transmit
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on write failure
 */
[[nodiscard]] ExecStatus tty_write_all(TtySession* tty, ByteSlice bytes);

/**
 * drain currently available bytes from the terminal descriptor into the input parser.
 *
 * @param tty non-null open session handle
 * @param parser non-null input parser receiving read bytes
 * @return execution status; STATUS_OK on success, STATUS_ERR_IO on read error or EOF,
 * or parser push error
 */
[[nodiscard]] ExecStatus tty_read_input(TtySession* tty, InputParser* parser);

/**
 * enter the alternate screen and negotiate grapheme clustering, width mode, and kitty keys.
 *
 * @param tty non-null open session handle
 * @param parser non-null input parser used to consume capability replies
 * @return execution status; STATUS_OK on success or the first I/O or parser error
 */
[[nodiscard]] ExecStatus tty_negotiate(TtySession* tty, InputParser* parser);

/**
 * restore terminal state, suspend the process with SIGTSTP, and re-enter on resume.
 *
 * @param tty non-null open session handle
 * @return execution status; STATUS_OK on success or resume I/O error
 */
[[nodiscard]] ExecStatus tty_suspend(TtySession* tty);

/**
 * toggle SGR mouse reporting modes 1000, 1002, and 1006 and update the restore sequence.
 *
 * @param tty non-null open session handle
 * @param enabled true to enable mouse reporting, false to disable
 * @return execution status; STATUS_OK on success or STATUS_ERR_IO on write failure
 */
[[nodiscard]] ExecStatus tty_set_mouse(TtySession* tty, bool enabled);

/**
 * wait for terminal input, signals, or readiness on optional extra poll entries.
 *
 * fills revents on each extra entry and sets TTY_POLL_EXTRA when any extra entry is ready.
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
);
