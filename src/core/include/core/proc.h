/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u16 PROC_POLL_IN = 1U << 0;
constexpr u16 PROC_POLL_OUT = 1U << 1;
constexpr u16 PROC_POLL_HUP = 1U << 2;

constexpr u32 PROC_POLL_MAX = 512;
constexpr u32 PROC_TERM_GRACE_MS = 100;

/**
 * tag is opaque to the poller; owners use it to route a ready descriptor back to its state.
 */
typedef struct {
    i32 fd;
    u16 events;
    u16 revents;
    u32 tag;
} PollEntry;

typedef enum : u8 {
    PROC_STDIN = 0,
    PROC_STDOUT,
    PROC_STDERR,
} ProcStream;

constexpr u32 PROC_STREAM_COUNT = 3;

typedef enum : u8 {
    PROC_EXIT_NORMAL = 0,
    PROC_EXIT_SIGNALED,
    PROC_EXIT_LOST,
} ProcExitKind;

/**
 * value is the exit code for PROC_EXIT_NORMAL and the signal number for PROC_EXIT_SIGNALED.
 */
typedef struct {
    ProcExitKind kind;
    u8 value;
} ProcExit;

typedef enum : u8 {
    PROC_IO_OK = 0,
    PROC_IO_AGAIN,
    PROC_IO_CLOSED,
    PROC_IO_ERROR,
} ProcIoStatus;

/**
 * PROC_IO_CLOSED is EOF on a read and a vanished reader (EPIPE) on a write.
 */
typedef struct {
    u64 count;
    ProcIoStatus status;
} ProcIo;

typedef struct ChildProcess ChildProcess;

/**
 * wait up to timeout_ms for readiness on the given poll entries.
 *
 * sets out_expired when the timeout elapsed with no ready descriptors. an interrupted wait leaves
 * every revents field zero and out_expired false. PROC_POLL_HUP also reports errors and invalid
 * descriptors.
 *
 * @param entries poll entry array, may be null only when count is zero
 * @param count number of entries to monitor, at most PROC_POLL_MAX
 * @param timeout_ms maximum wait duration in milliseconds, or negative to wait indefinitely
 * @param out_expired non-null output flag indicating timeout expiration
 * @return execution status; STATUS_OK on completion or interrupt, or STATUS_ERR_IO on poll failure
 */
[[nodiscard]] ExecStatus poll_wait(
    PollEntry* entries,
    u32 count,
    i32 timeout_ms,
    bool* out_expired
);

/**
 * spawn a child running a shell command in its own process group with non-blocking pipes.
 *
 * resets child signal dispositions and mask, and configures SIGPIPE to be ignored in the parent
 * so writing after the child closes stdin yields PROC_IO_CLOSED. leaves out_process set to null on
 * failure.
 *
 * @param allocator valid allocator owning the returned ChildProcess handle
 * @param command shell command string executed through the system shell
 * @param out_process non-null output receiving the spawned process handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_BUSY on descriptor or process exhaustion, STATUS_ERR_OVERFLOW if command exceeds
 * allocation bounds, STATUS_ERR_OOM on allocation failure, or STATUS_ERR_IO on spawn failure
 */
[[nodiscard]] ExecStatus process_spawn(
    Allocator allocator,
    ByteSlice command,
    ChildProcess** out_process
);

/**
 * spawn a child executing program directly from argv without invoking a shell.
 *
 * resolves program via PATH when it contains no slash, resets child signal dispositions and mask,
 * places the child in its own process group, and opens non-blocking parent pipes. leaves
 * out_process set to null on failure.
 *
 * @param allocator valid allocator owning the returned ChildProcess handle
 * @param program executable name or path to launch
 * @param argv null-terminated argument vector
 * @param out_process non-null output receiving the spawned process handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_BUSY on descriptor or process exhaustion, STATUS_ERR_OOM on allocation failure, or
 * STATUS_ERR_IO on spawn failure
 */
[[nodiscard]] ExecStatus process_spawn_argv(
    Allocator allocator,
    const char* program,
    const char* const* argv,
    ChildProcess** out_process
);

/**
 * read available bytes from a child stdout or stderr pipe without blocking.
 *
 * returns PROC_IO_CLOSED when process is null, the stream is closed, or EOF is reached.
 *
 * @param process target child process handle, or null
 * @param stream readable stream selector, must not be PROC_STDIN
 * @param dest destination buffer receiving up to capacity bytes
 * @param capacity maximum number of bytes to read, must be nonzero
 * @return transfer count and status classifying completion, retry, closure, or IO error
 */
[[nodiscard]] ProcIo process_read(ChildProcess* process, ProcStream stream, u8* dest, u64 capacity);

/**
 * write bytes to a child stdin pipe without blocking.
 *
 * returns PROC_IO_CLOSED when process is null, stdin is closed, or the child stopped reading.
 *
 * @param process target child process handle, or null
 * @param data non-empty byte slice to write to stdin
 * @return transfer count and status classifying completion, retry, closure, or IO error
 */
[[nodiscard]] ProcIo process_write(ChildProcess* process, ByteSlice data);

/**
 * close a single pipe stream owned by process.
 *
 * safely ignores a null process handle or an already closed stream.
 *
 * @param process target child process handle, or null
 * @param stream stream selector to close
 */
void process_close_stream(ChildProcess* process, ProcStream stream);

/**
 * close every open pipe stream owned by process without signaling or reaping the child.
 *
 * safely ignores a null process handle.
 *
 * @param process target child process handle, or null
 */
void process_close_all(ChildProcess* process);

/**
 * reap the child without blocking if it has exited.
 *
 * returns true when process is null or once its exit status is known.
 *
 * @param process target child process handle, or null
 * @return true if the child has been reaped or process is null, false while still running
 */
[[nodiscard]] bool process_poll_exit(ChildProcess* process);

/**
 * send SIGTERM to the child process group without waiting.
 *
 * safely ignores a null handle or an already reaped child.
 *
 * @param process target child process handle, or null
 */
void process_signal_term(ChildProcess* process);

/**
 * close all streams, terminate the process group, and reap the child.
 *
 * escalates to SIGKILL after grace_ms milliseconds if the child has not exited. safely ignores a
 * null handle or an already reaped child.
 *
 * @param process target child process handle, or null
 * @param grace_ms milliseconds to wait after SIGTERM before escalating to SIGKILL
 */
void process_terminate(ChildProcess* process, u32 grace_ms);

/**
 * terminate an unreaped child if needed, close all streams, and release the process handle.
 *
 * safely ignores a null process pointer.
 *
 * @param process handle to destroy, or null for a no-op
 */
void process_destroy(ChildProcess* process);

/**
 * return the file descriptor for a child stream, or -1 if null or closed.
 *
 * @param process target child process handle, or null
 * @param stream stream selector to inspect
 * @return open descriptor number, or -1 when unavailable
 */
[[nodiscard]] i32 process_stream_fd(const ChildProcess* process, ProcStream stream);

/**
 * report whether the child has been reaped or the handle is null.
 *
 * @param process target child process handle, or null
 * @return true when no live unreaped child remains, false otherwise
 */
[[nodiscard]] bool process_is_reaped(const ChildProcess* process);

/**
 * return the recorded exit status of a reaped child.
 *
 * returns PROC_EXIT_LOST with value zero when process is null or not yet reaped.
 *
 * @param process target child process handle, or null
 * @return decoded exit kind and code or signal value
 */
[[nodiscard]] ProcExit process_exit_status(const ChildProcess* process);

/**
 * return the child PID, or -1 when process is null.
 *
 * @param process target child process handle, or null
 * @return operating system PID, or -1 when unavailable
 */
[[nodiscard]] i32 process_pid(const ChildProcess* process);

/**
 * return the number of online logical CPUs, clamped to at least one.
 *
 * @return count of online processors
 */
[[nodiscard]] u32 proc_online_cpus(void);
