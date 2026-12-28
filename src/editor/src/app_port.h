/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/app.h"
#include "term/input.h"
#include "term/tty.h"
#include "text/width.h"

/**
 * terminal lifecycle, sizing, and diagnostic callbacks owned by the host.
 */
typedef struct {
    ExecStatus (*open)(void* context, Allocator allocator);
    void (*close)(void* context);
    bool (*is_interactive)(void* context);
    void (*set_sigbus)(void* context, ByteSlice path);
    ExecStatus (*negotiate)(void* context, InputParser* parser);
    u16 (*rows)(void* context);
    u16 (*cols)(void* context);
    WidthMode (*width_mode)(void* context);
    ExecStatus (*set_mouse)(void* context, bool enabled);
} AppHostTermPort;

/**
 * terminal I/O and readiness polling callbacks owned by the host.
 */
typedef struct {
    ExecStatus (*write_all)(void* context, ByteSlice bytes);
    ExecStatus (*read_input)(void* context, InputParser* parser);
    ExecStatus (*poll)(
        void* context,
        PollEntry* extra,
        u32 extra_count,
        i32 timeout_ms,
        u32* out_flags
    );
} AppHostIoPort;

/**
 * monotonic clock callback owned by the host.
 */
typedef struct {
    u64 (*now_ns)(void* context);
} AppHostClockPort;

/**
 * host environment seam decoupling the editor event loop from POSIX TTY,
 * monotonic clock, and ambient heap allocator calls.
 */
typedef struct {
    void* context;
    Allocator allocator;
    AppHostTermPort term;
    AppHostIoPort io;
    AppHostClockPort clock;
} AppHostPort;

/**
 * return true when every callback in the terminal sub-port is populated.
 *
 * @param port terminal sub-port to inspect.
 * @return true when all terminal callbacks are non-null.
 */
[[nodiscard]] static inline bool app_host_term_valid(AppHostTermPort port) {
    if (port.open == nullptr || port.close == nullptr) {
        return false;
    }
    if (port.is_interactive == nullptr || port.set_sigbus == nullptr) {
        return false;
    }
    if (port.negotiate == nullptr || port.rows == nullptr) {
        return false;
    }
    if (port.cols == nullptr || port.width_mode == nullptr) {
        return false;
    }
    return port.set_mouse != nullptr;
}

/**
 * return true when every callback in the I/O sub-port is populated.
 *
 * @param port input/output sub-port to inspect.
 * @return true when all I/O callbacks are non-null.
 */
[[nodiscard]] static inline bool app_host_io_valid(AppHostIoPort port) {
    if (port.write_all == nullptr || port.read_input == nullptr) {
        return false;
    }
    return port.poll != nullptr;
}

/**
 * return true when the clock callback is populated.
 *
 * @param port clock sub-port to inspect.
 * @return true when now_ns is non-null.
 */
[[nodiscard]] static inline bool app_host_clock_valid(AppHostClockPort port) {
    return port.now_ns != nullptr;
}

/**
 * return true when the host port carries a valid allocator and all required callbacks.
 *
 * @param port host port pointer to inspect, may be null.
 * @return true when port is non-null and fully populated.
 */
[[nodiscard]] static inline bool app_host_valid(const AppHostPort* port) {
    if (port == nullptr || !allocator_is_valid(port->allocator)) {
        return false;
    }
    if (!app_host_term_valid(port->term) || !app_host_io_valid(port->io)) {
        return false;
    }
    return app_host_clock_valid(port->clock);
}

/**
 * initialize and run the editor loop exclusively through the supplied host port.
 *
 * guarantees deterministic reverse teardown on normal quit and on every startup
 * or runtime failure without consulting ambient heap, clock, or TTY globals.
 *
 * @param config startup configuration and initial file paths, must not be null.
 * @param host fully populated host environment port, must not be null.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run_with_host(const AppConfig* config, const AppHostPort* host);
