/*
 * author: Walter Linhares
 * created: 2026-09-19
 * modified: 2026-12-27
 */
#pragma once

#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/width.h"

#include <stdint.h>

typedef struct InputParser InputParser;

constexpr uint32_t TTY_POLL_INPUT = 1U << 0;
constexpr uint32_t TTY_POLL_RESIZED = 1U << 1;
constexpr uint32_t TTY_POLL_RESUMED = 1U << 2;
constexpr uint32_t TTY_POLL_TIMEOUT = 1U << 3;
constexpr uint32_t TTY_POLL_EXTRA = 1U << 4;

typedef struct {
    int32_t tty_fd;
    bool is_open;
    bool kitty_enabled;
    bool grapheme_mode_enabled;
    bool mouse_enabled;
    bool resume_done;
    WidthMode width_mode;
    uint16_t rows;
    uint16_t cols;
} TtySession;

bool tty_is_stdio_interactive(void);
void tty_set_sigbus_path(ByteSlice path);
[[nodiscard]] ExecStatus tty_open(TtySession* tty);
void tty_close(TtySession* tty);
[[nodiscard]] ExecStatus tty_write_all(TtySession* tty, ByteSlice bytes);
[[nodiscard]] ExecStatus tty_read_input(TtySession* tty, InputParser* parser);
[[nodiscard]] ExecStatus tty_negotiate(TtySession* tty, InputParser* parser);
[[nodiscard]] ExecStatus tty_suspend(TtySession* tty);

/*
 * Switches SGR mouse reporting (modes 1000, 1002 and 1006) on or off. While on, the restore
 * sequence used on exit, suspension and crashes turns it off again and a resume turns it back on.
 */
[[nodiscard]] ExecStatus tty_set_mouse(TtySession* tty, bool enabled);

/*
 * Waits for terminal input, signals or any extra entry. Extra entries are polled alongside the
 * terminal and get their revents filled; TTY_POLL_EXTRA is set when any of them is ready.
 */
[[nodiscard]] ExecStatus tty_poll(
    TtySession* tty,
    PollEntry* extra,
    uint32_t extra_count,
    int32_t timeout_ms,
    uint32_t* out_flags
);
