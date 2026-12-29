/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-28
 */
#include "core/proc.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

static constexpr i32 PROC_FIRST_SAFE_FD = 3;

struct ChildProcess {
    Allocator allocator;
    i32 process_id;
    i32 descriptors[PROC_STREAM_COUNT];
    bool reaped;
    ProcExit exit_status;
};

/**
 * translate a POSIX errno value into the corresponding core execution status.
 *
 * @param error_code POSIX errno value captured from a failed system call
 * @return mapped status; STATUS_ERR_BUSY for transient exhaustion, STATUS_ERR_OOM for memory
 * failure, or STATUS_ERR_IO otherwise
 */
static ExecStatus status_from_errno(i32 error_code) {
    switch (error_code) {
    case EMFILE:
    case ENFILE:
    case EAGAIN:
        return STATUS_ERR_BUSY;
    case ENOMEM:
        return STATUS_ERR_OOM;
    default:
        return STATUS_ERR_IO;
    }
}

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
) {
    assert(entries != nullptr || count == 0);
    assert(out_expired != nullptr);
    assert(count <= PROC_POLL_MAX);
    struct pollfd poll_fds[PROC_POLL_MAX];
    for (u32 index = 0; index < count; index += 1U) {
        short events = 0;
        if ((entries[index].events & PROC_POLL_IN) != 0) {
            events |= POLLIN;
        }
        if ((entries[index].events & PROC_POLL_OUT) != 0) {
            events |= POLLOUT;
        }
        poll_fds[index] = (struct pollfd){ .fd = entries[index].fd, .events = events };
        entries[index].revents = 0;
    }
    *out_expired = false;
    i32 ready = poll(poll_fds, static_cast(nfds_t, count), timeout_ms);
    if (ready < 0) {
        if (errno == EINTR) {
            return STATUS_OK;
        }
        return STATUS_ERR_IO;
    }
    *out_expired = ready == 0;
    for (u32 index = 0; index < count && ready > 0; index += 1U) {
        u16 revents = 0;
        if ((poll_fds[index].revents & POLLIN) != 0) {
            revents |= PROC_POLL_IN;
        }
        if ((poll_fds[index].revents & POLLOUT) != 0) {
            revents |= PROC_POLL_OUT;
        }
        if ((poll_fds[index].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
            revents |= PROC_POLL_HUP;
        }
        entries[index].revents = revents;
    }
    return STATUS_OK;
}

/**
 * close a file descriptor when nonnegative and reset it to -1.
 *
 * @param descriptor non-null pointer to the descriptor slot
 */
static void close_descriptor(i32* descriptor) {
    if (*descriptor >= 0) {
        close(*descriptor);
        *descriptor = -1;
    }
}

/**
 * mark a descriptor close-on-exec and optionally enable non-blocking mode.
 *
 * @param descriptor open descriptor number to configure
 * @param nonblocking true to enable O_NONBLOCK on the descriptor
 * @return true when all flag updates succeeded, false on fcntl failure
 */
static bool set_flags(i32 descriptor, bool nonblocking) {
    if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) {
        return false;
    }
    if (!nonblocking) {
        return true;
    }
    i32 flags = fcntl(descriptor, F_GETFL, 0);
    return flags >= 0 && fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0;
}

/**
 * relocate a descriptor at or above the standard stream numbers so dup2 in the child cannot
 * clobber an uncopied pipe end.
 *
 * @param descriptor non-null pointer to the open descriptor slot
 * @return true on success, false if duplicating the descriptor failed
 */
static bool lift_above_stdio(i32* descriptor) {
    if (*descriptor >= PROC_FIRST_SAFE_FD) {
        return true;
    }
    i32 moved = fcntl(*descriptor, F_DUPFD_CLOEXEC, PROC_FIRST_SAFE_FD);
    if (moved < 0) {
        return false;
    }
    close(*descriptor);
    *descriptor = moved;
    return true;
}

/**
 * create a pipe pair lifted above standard descriptors with non-blocking enabled on the parent
 * end.
 *
 * @param ends output array receiving read end at index zero and write end at index one
 * @param parent_reads true when the parent retains the read end
 * @return execution status; STATUS_OK on success, STATUS_ERR_BUSY on resource limits,
 * STATUS_ERR_OOM on memory failure, or STATUS_ERR_IO otherwise
 */
static ExecStatus make_pipe(i32 ends[2], bool parent_reads) {
    i32 raw[2];
    if (pipe(raw) != 0) {
        return status_from_errno(errno);
    }
    ExecStatus status = STATUS_OK;
    if (!lift_above_stdio(&raw[0]) || !lift_above_stdio(&raw[1])) {
        status = status_from_errno(errno);
    } else if (!set_flags(raw[0], parent_reads) || !set_flags(raw[1], !parent_reads)) {
        status = STATUS_ERR_IO;
    }
    if (status != STATUS_OK) {
        close(raw[0]);
        close(raw[1]);
        return status;
    }
    ends[0] = raw[0];
    ends[1] = raw[1];
    return STATUS_OK;
}

/**
 * ignore SIGPIPE in the parent process so writes to a closed child pipe return EPIPE instead of
 * killing the editor.
 */
static void ignore_sigpipe(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);
    static_cast(void, sigaction(SIGPIPE, &action, nullptr));
}

typedef struct {
    const char* program;
    char* const* argv;
    bool use_path;
} SpawnSpec;

/**
 * spawn the child process in its own process group with reset signals and redirected stdio.
 *
 * @param child_ends three open pipe descriptors mapped to stdin, stdout, and stderr
 * @param spec executable path, argument vector, and PATH lookup flag
 * @param out_id non-null output receiving the spawned child PID
 * @return zero on success, or a POSIX error code returned by posix_spawn helpers
 */
static i32 run_spawn(const i32 child_ends[3], const SpawnSpec* spec, i32* out_id) {
    constexpr i32 RESET_SIGNALS[] = {
        SIGPIPE, SIGINT,  SIGQUIT, SIGTERM, SIGHUP, SIGCHLD, SIGWINCH,
        SIGTSTP, SIGCONT, SIGABRT, SIGSEGV, SIGBUS, SIGFPE,
    };
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    i32 error_code = posix_spawn_file_actions_init(&actions);
    if (error_code != 0) {
        return error_code;
    }
    error_code = posix_spawnattr_init(&attributes);
    if (error_code != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return error_code;
    }
    sigset_t defaults;
    sigset_t mask;
    sigemptyset(&defaults);
    sigemptyset(&mask);
    for (u32 index = 0; index < sizeof(RESET_SIGNALS) / sizeof(RESET_SIGNALS[0]); index += 1U) {
        sigaddset(&defaults, RESET_SIGNALS[index]);
    }
    for (i32 index = 0; error_code == 0 && index < 3; index += 1) {
        error_code = posix_spawn_file_actions_adddup2(&actions, child_ends[index], index);
    }
    if (error_code == 0) {
        error_code = posix_spawnattr_setsigdefault(&attributes, &defaults);
    }
    if (error_code == 0) {
        error_code = posix_spawnattr_setsigmask(&attributes, &mask);
    }
    if (error_code == 0) {
        error_code = posix_spawnattr_setpgroup(&attributes, 0);
    }
    if (error_code == 0) {
        error_code = posix_spawnattr_setflags(
            &attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP
        );
    }
    if (error_code == 0) {
        pid_t spawned_id = 0;
        if (spec->use_path) {
            error_code = posix_spawnp(
                &spawned_id, spec->program, &actions, &attributes, spec->argv, environ
            );
        } else {
            error_code =
                posix_spawn(&spawned_id, spec->program, &actions, &attributes, spec->argv, environ);
        }
        *out_id = static_cast(i32, spawned_id);
    }
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);
    return error_code;
}

/**
 * allocate and initialize a ChildProcess record with invalid PID and closed stream slots.
 *
 * @param allocator valid allocator owning the handle
 * @param out_process non-null output receiving the initialized handle
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM
 */
static ExecStatus alloc_process_shell(Allocator allocator, ChildProcess** out_process) {
    void* raw_process = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(ChildProcess)), static_cast(u64, alignof(ChildProcess)),
        &raw_process
    );
    if (status != STATUS_OK) {
        return status;
    }
    ChildProcess* process = static_cast(ChildProcess*, raw_process);
    *process = (ChildProcess){
        .allocator = allocator,
        .process_id = -1,
        .descriptors = { -1, -1, -1 },
    };
    *out_process = process;
    return STATUS_OK;
}

/**
 * copy a command slice into a null-terminated buffer owned by allocator.
 *
 * @param allocator valid allocator owning the copy
 * @param command command bytes to duplicate
 * @param out_copy non-null output receiving the null-terminated copy
 * @param out_size non-null output receiving the allocated byte length
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM
 */
static ExecStatus copy_command_cstr(
    Allocator allocator,
    ByteSlice command,
    void** out_copy,
    u64* out_size
) {
    u64 text_size = command.len + 1U;
    ExecStatus status = allocator_alloc(allocator, text_size, 1U, out_copy);
    if (status != STATUS_OK) {
        return status;
    }
    if (command.len > 0) {
        core_memcpy(*out_copy, command.ptr, command.len);
    }
    static_cast(u8*, *out_copy)[command.len] = '\0';
    *out_size = text_size;
    return STATUS_OK;
}

/**
 * release temporary pipe descriptors and command buffer allocated during spawn setup.
 *
 * @param allocator allocator owning command_copy
 * @param pipes pipe descriptor matrix to close if still open
 * @param command_copy temporary command buffer, or null
 * @param text_size allocated byte size of command_copy
 */
static void cleanup_spawn_resources(
    Allocator allocator,
    i32 pipes[PROC_STREAM_COUNT][2],
    void* command_copy,
    u64 text_size
) {
    for (u32 index = 0; index < PROC_STREAM_COUNT; index += 1U) {
        close_descriptor(&pipes[index][0]);
        close_descriptor(&pipes[index][1]);
    }
    allocator_free(allocator, command_copy, text_size);
}

/**
 * spawn the process described by spec connected to pipes and transfer parent descriptors.
 *
 * @param process non-null initialized process handle receiving the PID and parent pipe ends
 * @param pipes three initialized pipe pairs
 * @param spec executable path, argument vector, and PATH lookup flag
 * @return execution status; STATUS_OK on success or mapped spawn error
 */
static ExecStatus launch_spawn(
    ChildProcess* process,
    i32 pipes[PROC_STREAM_COUNT][2],
    const SpawnSpec* spec
) {
    i32 child_ends[3] = { pipes[PROC_STDIN][0], pipes[PROC_STDOUT][1], pipes[PROC_STDERR][1] };
    i32 spawned_id = -1;
    i32 error_code = run_spawn(child_ends, spec, &spawned_id);
    if (error_code != 0) {
        return status_from_errno(error_code);
    }
    process->process_id = spawned_id;
    process->descriptors[PROC_STDIN] = pipes[PROC_STDIN][1];
    process->descriptors[PROC_STDOUT] = pipes[PROC_STDOUT][0];
    process->descriptors[PROC_STDERR] = pipes[PROC_STDERR][0];
    pipes[PROC_STDIN][1] = -1;
    pipes[PROC_STDOUT][0] = -1;
    pipes[PROC_STDERR][0] = -1;
    return STATUS_OK;
}

/**
 * spawn the shell process connected to pipes and transfer the parent descriptors into process.
 *
 * @param process non-null initialized process handle receiving the PID and parent pipe ends
 * @param pipes three initialized pipe pairs
 * @param command_cstr null-terminated shell command string
 * @return execution status; STATUS_OK on success or mapped spawn error
 */
static ExecStatus launch_child_pipes(
    ChildProcess* process,
    i32 pipes[PROC_STREAM_COUNT][2],
    char* command_cstr
) {
    char shell_name[] = "sh";
    char shell_flag[] = "-c";
    char* argv[] = { shell_name, shell_flag, command_cstr, nullptr };
    SpawnSpec spec = { .program = "/bin/sh", .argv = argv, .use_path = false };
    return launch_spawn(process, pipes, &spec);
}

/**
 * spawn a child executing program directly from argv without invoking a shell.
 *
 * @param allocator valid allocator owning the returned ChildProcess handle
 * @param program executable name or path to launch
 * @param argv null-terminated argument vector
 * @param out_process non-null output receiving the spawned process handle
 * @return execution status; STATUS_OK on success, or an invalid, busy, OOM, or IO error
 */
[[nodiscard]] ExecStatus process_spawn_argv(
    Allocator allocator,
    const char* program,
    const char* const* argv,
    ChildProcess** out_process
) {
    if (out_process == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_process = nullptr;
    if (!allocator_is_valid(allocator) || program == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (argv == nullptr || program[0] == '\0') {
        return STATUS_ERR_INVALID;
    }
    if (argv[0] == nullptr) {
        return STATUS_ERR_INVALID;
    }
    ignore_sigpipe();

    ChildProcess* process = nullptr;
    ExecStatus status = alloc_process_shell(allocator, &process);
    if (status != STATUS_OK) {
        return status;
    }
    i32 pipes[PROC_STREAM_COUNT][2] = { { -1, -1 }, { -1, -1 }, { -1, -1 } };
    for (u32 index = 0; status == STATUS_OK && index < PROC_STREAM_COUNT; index += 1U) {
        status = make_pipe(pipes[index], index != static_cast(u32, PROC_STDIN));
    }
    if (status == STATUS_OK) {
        SpawnSpec spec = {
            .program = program,
            .argv = const_cast(char* const*, argv),
            .use_path = true,
        };
        status = launch_spawn(process, pipes, &spec);
    }
    cleanup_spawn_resources(allocator, pipes, nullptr, 0U);
    if (status != STATUS_OK) {
        allocator_free(allocator, process, static_cast(u64, sizeof(ChildProcess)));
        return status;
    }
    *out_process = process;
    return STATUS_OK;
}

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
) {
    if (out_process == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_process = nullptr;
    bool null_cmd = command.ptr == nullptr && command.len > 0;
    if (!allocator_is_valid(allocator) || null_cmd) {
        return STATUS_ERR_INVALID;
    }
    if (command.len >= UINT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    ignore_sigpipe();

    ChildProcess* process = nullptr;
    ExecStatus status = alloc_process_shell(allocator, &process);
    if (status != STATUS_OK) {
        return status;
    }
    i32 pipes[PROC_STREAM_COUNT][2] = { { -1, -1 }, { -1, -1 }, { -1, -1 } };
    void* command_copy = nullptr;
    u64 text_size = 0;
    for (u32 index = 0; status == STATUS_OK && index < PROC_STREAM_COUNT; index += 1U) {
        status = make_pipe(pipes[index], index != static_cast(u32, PROC_STDIN));
    }
    if (status == STATUS_OK) {
        status = copy_command_cstr(allocator, command, &command_copy, &text_size);
    }
    if (status == STATUS_OK) {
        status = launch_child_pipes(process, pipes, static_cast(char*, command_copy));
    }
    cleanup_spawn_resources(allocator, pipes, command_copy, text_size);
    if (status != STATUS_OK) {
        allocator_free(allocator, process, static_cast(u64, sizeof(ChildProcess)));
        return status;
    }
    *out_process = process;
    return STATUS_OK;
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
[[nodiscard]] ProcIo process_read(
    ChildProcess* process,
    ProcStream stream,
    u8* dest,
    u64 capacity
) {
    assert(stream != PROC_STDIN);
    assert(static_cast(u32, stream) < PROC_STREAM_COUNT);
    assert(capacity > 0);
    if (process == nullptr) {
        return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
    }
    i32 descriptor = process->descriptors[stream];
    if (descriptor < 0) {
        return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
    }
    for (;;) {
        ssize_t got = read(descriptor, dest, static_cast(usize, capacity));
        if (got > 0) {
            return (ProcIo){ .count = static_cast(u64, got), .status = PROC_IO_OK };
        }
        if (got == 0) {
            return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
        }
        i32 error_code = errno;
        if (error_code == EINTR) {
            continue;
        }
        if (is_would_block(error_code)) {
            return (ProcIo){ .count = 0, .status = PROC_IO_AGAIN };
        }
        return (ProcIo){ .count = 0, .status = PROC_IO_ERROR };
    }
}

/**
 * write bytes to a child stdin pipe without blocking.
 *
 * returns PROC_IO_CLOSED when process is null, stdin is closed, or the child stopped reading.
 *
 * @param process target child process handle, or null
 * @param data non-empty byte slice to write to stdin
 * @return transfer count and status classifying completion, retry, closure, or IO error
 */
[[nodiscard]] ProcIo process_write(ChildProcess* process, ByteSlice data) {
    assert(data.len > 0);
    if (process == nullptr) {
        return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
    }
    i32 descriptor = process->descriptors[PROC_STDIN];
    if (descriptor < 0) {
        return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
    }
    for (;;) {
        ssize_t written = write(descriptor, data.ptr, static_cast(usize, data.len));
        if (written >= 0) {
            return (ProcIo){ .count = static_cast(u64, written), .status = PROC_IO_OK };
        }
        i32 error_code = errno;
        if (error_code == EINTR) {
            continue;
        }
        if (is_would_block(error_code)) {
            return (ProcIo){ .count = 0, .status = PROC_IO_AGAIN };
        }
        if (error_code == EPIPE) {
            return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
        }
        return (ProcIo){ .count = 0, .status = PROC_IO_ERROR };
    }
}

/**
 * close a single pipe stream owned by process.
 *
 * safely ignores a null process handle or an already closed stream.
 *
 * @param process target child process handle, or null
 * @param stream stream selector to close
 */
void process_close_stream(ChildProcess* process, ProcStream stream) {
    if (process == nullptr || static_cast(u32, stream) >= PROC_STREAM_COUNT) {
        return;
    }
    close_descriptor(&process->descriptors[stream]);
}

/**
 * close every open pipe stream owned by process without signaling or reaping the child.
 *
 * safely ignores a null process handle.
 *
 * @param process target child process handle, or null
 */
void process_close_all(ChildProcess* process) {
    if (process == nullptr) {
        return;
    }
    for (u32 index = 0; index < PROC_STREAM_COUNT; index += 1U) {
        close_descriptor(&process->descriptors[index]);
    }
}

/**
 * decode a waitpid status word into a ProcExit value.
 *
 * @param wait_status raw status word returned by waitpid
 * @return decoded exit kind and exit code or terminating signal number
 */
static ProcExit decode_status(i32 wait_status) {
    if (WIFEXITED(wait_status)) {
        u8 code = u8_from_u32(static_cast(u32, WEXITSTATUS(wait_status)));
        return (ProcExit){ .kind = PROC_EXIT_NORMAL, .value = code };
    }
    if (WIFSIGNALED(wait_status)) {
        u8 signal_number = u8_from_u32(static_cast(u32, WTERMSIG(wait_status)));
        return (ProcExit){ .kind = PROC_EXIT_SIGNALED, .value = signal_number };
    }
    return (ProcExit){ .kind = PROC_EXIT_LOST, .value = 0 };
}

/**
 * call waitpid for the child process with the given wait options, retrying on EINTR.
 *
 * @param process non-null child process handle with a positive PID
 * @param options waitpid option bitmask such as WNOHANG or zero
 * @return true once the child is reaped or its status is lost, false when still running
 */
static bool reap_child(ChildProcess* process, i32 options) {
    for (;;) {
        i32 wait_status = 0;
        pid_t waited = waitpid(static_cast(pid_t, process->process_id), &wait_status, options);
        if (waited == static_cast(pid_t, process->process_id)) {
            process->exit_status = decode_status(wait_status);
            process->reaped = true;
            return true;
        }
        if (waited == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        process->exit_status = (ProcExit){ .kind = PROC_EXIT_LOST, .value = 0 };
        process->reaped = true;
        return true;
    }
}

/**
 * reap the child without blocking if it has exited.
 *
 * returns true when process is null or once its exit status is known.
 *
 * @param process target child process handle, or null
 * @return true if the child has been reaped or process is null, false while still running
 */
[[nodiscard]] bool process_poll_exit(ChildProcess* process) {
    if (process == nullptr || process->reaped) {
        return true;
    }
    assert(process->process_id > 0);
    return reap_child(process, WNOHANG);
}

/**
 * deliver a signal to the child process group, falling back to the leader PID when group
 * signaling fails.
 *
 * @param process target child process handle
 * @param signal_number POSIX signal number to deliver
 */
static void signal_group(const ChildProcess* process, i32 signal_number) {
    if (process->reaped || process->process_id <= 0) {
        return;
    }
    if (kill(static_cast(pid_t, -process->process_id), signal_number) != 0) {
        static_cast(void, kill(static_cast(pid_t, process->process_id), signal_number));
    }
}

/**
 * send SIGTERM to the child process group without waiting.
 *
 * safely ignores a null handle or an already reaped child.
 *
 * @param process target child process handle, or null
 */
void process_signal_term(ChildProcess* process) {
    if (process == nullptr) {
        return;
    }
    signal_group(process, SIGTERM);
}

/**
 * close all streams, terminate the process group, and reap the child.
 *
 * escalates to SIGKILL after grace_ms milliseconds if the child has not exited. safely ignores a
 * null handle or an already reaped child.
 *
 * @param process target child process handle, or null
 * @param grace_ms milliseconds to wait after SIGTERM before escalating to SIGKILL
 */
void process_terminate(ChildProcess* process, u32 grace_ms) {
    if (process == nullptr) {
        return;
    }
    process_close_all(process);
    if (process->reaped || process->process_id <= 0) {
        return;
    }
    signal_group(process, SIGTERM);
    struct timespec tick = { .tv_sec = 0, .tv_nsec = 1000000L };
    for (u32 index = 0; index < grace_ms; index += 1U) {
        if (reap_child(process, WNOHANG)) {
            return;
        }
        static_cast(void, nanosleep(&tick, nullptr));
    }
    signal_group(process, SIGKILL);
    static_cast(void, reap_child(process, 0));
}

/**
 * terminate an unreaped child if needed, close all streams, and release the process handle.
 *
 * safely ignores a null process pointer.
 *
 * @param process handle to destroy, or null for a no-op
 */
void process_destroy(ChildProcess* process) {
    if (process == nullptr) {
        return;
    }
    process_terminate(process, PROC_TERM_GRACE_MS);
    Allocator allocator = process->allocator;
    allocator_free(allocator, process, static_cast(u64, sizeof(ChildProcess)));
}

/**
 * return the file descriptor for a child stream, or -1 if null or closed.
 *
 * @param process target child process handle, or null
 * @param stream stream selector to inspect
 * @return open descriptor number, or -1 when unavailable
 */
[[nodiscard]] i32 process_stream_fd(const ChildProcess* process, ProcStream stream) {
    if (process == nullptr || static_cast(u32, stream) >= PROC_STREAM_COUNT) {
        return -1;
    }
    return process->descriptors[stream];
}

/**
 * report whether the child has been reaped or the handle is null.
 *
 * @param process target child process handle, or null
 * @return true when no live unreaped child remains, false otherwise
 */
[[nodiscard]] bool process_is_reaped(const ChildProcess* process) {
    return process == nullptr || process->reaped;
}

/**
 * return the recorded exit status of a reaped child.
 *
 * returns PROC_EXIT_LOST with value zero when process is null or not yet reaped.
 *
 * @param process target child process handle, or null
 * @return decoded exit kind and code or signal value
 */
[[nodiscard]] ProcExit process_exit_status(const ChildProcess* process) {
    if (process == nullptr || !process->reaped) {
        return (ProcExit){ .kind = PROC_EXIT_LOST, .value = 0 };
    }
    return process->exit_status;
}

/**
 * return the child PID, or -1 when process is null.
 *
 * @param process target child process handle, or null
 * @return operating system PID, or -1 when unavailable
 */
[[nodiscard]] i32 process_pid(const ChildProcess* process) {
    if (process == nullptr) {
        return -1;
    }
    return process->process_id;
}

/**
 * return the number of online logical CPUs, clamped to at least one.
 *
 * @return count of online processors
 */
[[nodiscard]] u32 proc_online_cpus(void) {
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 1) {
        return 1;
    }
    if (online > static_cast(long, UINT32_MAX)) {
        return UINT32_MAX;
    }
    return static_cast(u32, online);
}
