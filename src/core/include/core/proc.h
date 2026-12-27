/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint16_t PROC_POLL_IN = 1U << 0;
constexpr uint16_t PROC_POLL_OUT = 1U << 1;
constexpr uint16_t PROC_POLL_HUP = 1U << 2;

constexpr uint32_t PROC_POLL_MAX = 512;

/* tag is opaque to the poller; owners use it to route a ready descriptor back to its state. */
typedef struct {
    int32_t fd;
    uint16_t events;
    uint16_t revents;
    uint32_t tag;
} PollEntry;

/*
 * Waits up to timeout_ms (-1 forever) for the entries and fills revents. out_expired is set
 * when the timeout elapsed with nothing ready; an interrupted wait leaves every revents zero
 * and out_expired false. PROC_POLL_HUP also reports errors and invalid descriptors.
 */
[[nodiscard]] ExecStatus poll_wait(
    PollEntry* entries,
    uint32_t count,
    int32_t timeout_ms,
    bool* out_expired
);

typedef enum : uint8_t {
    PROC_STDIN = 0,
    PROC_STDOUT,
    PROC_STDERR,
} ProcStream;

constexpr uint32_t PROC_STREAM_COUNT = 3;

typedef enum : uint8_t {
    PROC_EXIT_NORMAL = 0,
    PROC_EXIT_SIGNALED,
    PROC_EXIT_LOST,
} ProcExitKind;

/* value is the exit code for PROC_EXIT_NORMAL and the signal number for PROC_EXIT_SIGNALED. */
typedef struct {
    ProcExitKind kind;
    uint8_t value;
} ProcExit;

typedef enum : uint8_t {
    PROC_IO_OK = 0,
    PROC_IO_AGAIN,
    PROC_IO_CLOSED,
    PROC_IO_ERROR,
} ProcIoStatus;

/* PROC_IO_CLOSED is end of file on a read and a vanished reader (EPIPE) on a write. */
typedef struct {
    uint64_t count;
    ProcIoStatus status;
} ProcIo;

/*
 * A child running `/bin/sh -c command` in its own process group with non-blocking pipes for all
 * three standard streams, so it never touches the terminal. fds[s] is -1 once the stream is
 * closed. A zeroed Proc is not valid; proc_spawn initializes it.
 */
typedef struct {
    int32_t pid;
    int32_t fds[PROC_STREAM_COUNT];
    bool reaped;
    ProcExit exit;
} Proc;

/*
 * Starts the child with default signal dispositions and an empty signal mask. SIGPIPE is set to
 * be ignored in this process, so writing to a child that closed its stdin yields
 * PROC_IO_CLOSED. Descriptor or process exhaustion yields STATUS_ERR_BUSY and may be retried
 * once another child has exited; other failures are STATUS_ERR_IO.
 */
[[nodiscard]] ExecStatus proc_spawn(Proc* proc, ByteSlice command);

ProcIo proc_read(Proc* proc, ProcStream stream, uint8_t* dst, uint64_t cap);
ProcIo proc_write(Proc* proc, ByteSlice data);
void proc_close_stream(Proc* proc, ProcStream stream);

/* Reaps the child if it has exited, without blocking. True once the exit status is known. */
bool proc_poll_exit(Proc* proc);

/* Asks the child's whole process group to terminate; no effect once reaped. */
void proc_signal_term(Proc* proc);

/*
 * Terminates the process group, escalating to a kill after a short grace period, reaps the
 * child and closes its streams. Safe on an already reaped child.
 */
void proc_kill_and_reap(Proc* proc);

/* Closes every open stream; the child is neither signalled nor reaped. */
void proc_close_all(Proc* proc);

/* Number of processors currently online, at least one. */
uint32_t proc_online_cpus(void);
