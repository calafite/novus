/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-27
 */
#include "core/proc.h"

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

constexpr uint32_t PROC_TERM_GRACE_MS = 100;
constexpr int32_t PROC_FIRST_SAFE_FD = 3;

static ExecStatus status_from_errno(int32_t err) {
    switch (err) {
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

[[nodiscard]] ExecStatus poll_wait(
    PollEntry* entries,
    uint32_t count,
    int32_t timeout_ms,
    bool* out_expired
) {
    assert(entries != nullptr || count == 0);
    assert(out_expired != nullptr);
    assert(count <= PROC_POLL_MAX);
    struct pollfd pfds[PROC_POLL_MAX];
    for (uint32_t i = 0; i < count; i += 1U) {
        short events = 0;
        if ((entries[i].events & PROC_POLL_IN) != 0) {
            events |= POLLIN;
        }
        if ((entries[i].events & PROC_POLL_OUT) != 0) {
            events |= POLLOUT;
        }
        pfds[i] = (struct pollfd){ .fd = entries[i].fd, .events = events };
        entries[i].revents = 0;
    }
    *out_expired = false;
    int32_t ready = poll(pfds, (nfds_t)count, timeout_ms);
    if (ready < 0) {
        return errno == EINTR ? STATUS_OK : STATUS_ERR_IO;
    }
    *out_expired = ready == 0;
    for (uint32_t i = 0; i < count && ready > 0; i += 1U) {
        uint16_t revents = 0;
        if ((pfds[i].revents & POLLIN) != 0) {
            revents |= PROC_POLL_IN;
        }
        if ((pfds[i].revents & POLLOUT) != 0) {
            revents |= PROC_POLL_OUT;
        }
        if ((pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
            revents |= PROC_POLL_HUP;
        }
        entries[i].revents = revents;
    }
    return STATUS_OK;
}

static void close_fd(int32_t* fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static bool set_flags(int32_t fd, bool nonblocking) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        return false;
    }
    if (!nonblocking) {
        return true;
    }
    int32_t flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static bool lift_above_stdio(int32_t* fd) {
    if (*fd >= PROC_FIRST_SAFE_FD) {
        return true;
    }
    int32_t moved = fcntl(*fd, F_DUPFD_CLOEXEC, PROC_FIRST_SAFE_FD);
    if (moved < 0) {
        return false;
    }
    close(*fd);
    *fd = moved;
    return true;
}

static ExecStatus make_pipe(int32_t ends[2], bool parent_reads) {
    int32_t raw[2];
    if (pipe(raw) != 0) {
        return status_from_errno(errno);
    }
    ExecStatus st = STATUS_OK;
    if (!lift_above_stdio(&raw[0]) || !lift_above_stdio(&raw[1])) {
        st = status_from_errno(errno);
    } else if (!set_flags(raw[0], parent_reads) || !set_flags(raw[1], !parent_reads)) {
        st = STATUS_ERR_IO;
    }
    if (st != STATUS_OK) {
        close(raw[0]);
        close(raw[1]);
        return st;
    }
    ends[0] = raw[0];
    ends[1] = raw[1];
    return STATUS_OK;
}

static void ignore_sigpipe(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGPIPE, &sa, nullptr);
}

static int32_t run_spawn(const int32_t child_ends[3], char* argv[], int32_t* out_pid) {
    constexpr int32_t RESET_SIGNALS[] = {
        SIGPIPE, SIGINT,  SIGQUIT, SIGTERM, SIGHUP, SIGCHLD, SIGWINCH,
        SIGTSTP, SIGCONT, SIGABRT, SIGSEGV, SIGBUS, SIGFPE,
    };
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    int32_t err = posix_spawn_file_actions_init(&actions);
    if (err != 0) {
        return err;
    }
    err = posix_spawnattr_init(&attr);
    if (err != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return err;
    }
    sigset_t defaults;
    sigset_t mask;
    sigemptyset(&defaults);
    sigemptyset(&mask);
    for (uint32_t i = 0; i < sizeof(RESET_SIGNALS) / sizeof(RESET_SIGNALS[0]); i += 1U) {
        sigaddset(&defaults, RESET_SIGNALS[i]);
    }
    for (int32_t i = 0; err == 0 && i < 3; i += 1) {
        err = posix_spawn_file_actions_adddup2(&actions, child_ends[i], i);
    }
    if (err == 0) {
        err = posix_spawnattr_setsigdefault(&attr, &defaults);
    }
    if (err == 0) {
        err = posix_spawnattr_setsigmask(&attr, &mask);
    }
    if (err == 0) {
        err = posix_spawnattr_setpgroup(&attr, 0);
    }
    if (err == 0) {
        err = posix_spawnattr_setflags(
            &attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP
        );
    }
    if (err == 0) {
        pid_t pid = 0;
        err = posix_spawn(&pid, "/bin/sh", &actions, &attr, argv, environ);
        *out_pid = (int32_t)pid;
    }
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return err;
}

[[nodiscard]] ExecStatus proc_spawn(Proc* proc, ByteSlice command) {
    assert(proc != nullptr);
    assert(command.ptr != nullptr || command.len == 0);
    *proc = (Proc){ .pid = -1, .fds = { -1, -1, -1 } };
    ignore_sigpipe();

    int32_t pipes[PROC_STREAM_COUNT][2] = { { -1, -1 }, { -1, -1 }, { -1, -1 } };
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    ExecStatus st = STATUS_OK;
    for (uint32_t i = 0; st == STATUS_OK && i < PROC_STREAM_COUNT; i += 1U) {
        st = make_pipe(pipes[i], i != (uint32_t)PROC_STDIN);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&text, command.ptr, command.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&text, "", 1);
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }

    char sh_name[] = "sh";
    char sh_flag[] = "-c";
    char* argv[] = { sh_name, sh_flag, (char*)text.data, nullptr };
    int32_t child_ends[3] = { pipes[PROC_STDIN][0], pipes[PROC_STDOUT][1], pipes[PROC_STDERR][1] };
    int32_t pid = -1;
    int32_t err = run_spawn(child_ends, argv, &pid);
    if (err != 0) {
        st = status_from_errno(err);
        goto cleanup;
    }

    proc->pid = pid;
    proc->fds[PROC_STDIN] = pipes[PROC_STDIN][1];
    proc->fds[PROC_STDOUT] = pipes[PROC_STDOUT][0];
    proc->fds[PROC_STDERR] = pipes[PROC_STDERR][0];
    pipes[PROC_STDIN][1] = -1;
    pipes[PROC_STDOUT][0] = -1;
    pipes[PROC_STDERR][0] = -1;

cleanup:
    for (uint32_t i = 0; i < PROC_STREAM_COUNT; i += 1U) {
        close_fd(&pipes[i][0]);
        close_fd(&pipes[i][1]);
    }
    heap_buf_destroy(&text);
    return st;
}

ProcIo proc_read(Proc* proc, ProcStream stream, uint8_t* dst, uint64_t cap) {
    assert(proc != nullptr);
    assert(stream != PROC_STDIN);
    assert(cap > 0);
    int32_t fd = proc->fds[stream];
    if (fd < 0) {
        return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
    }
    for (;;) {
        ssize_t n = read(fd, dst, (size_t)cap);
        if (n > 0) {
            return (ProcIo){ .count = (uint64_t)n, .status = PROC_IO_OK };
        }
        if (n == 0) {
            return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
        }
        int32_t err = errno;
        if (err == EINTR) {
            continue;
        }
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return (ProcIo){ .count = 0, .status = PROC_IO_AGAIN };
        }
        return (ProcIo){ .count = 0, .status = PROC_IO_ERROR };
    }
}

ProcIo proc_write(Proc* proc, ByteSlice data) {
    assert(proc != nullptr);
    assert(data.len > 0);
    int32_t fd = proc->fds[PROC_STDIN];
    if (fd < 0) {
        return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
    }
    for (;;) {
        ssize_t n = write(fd, data.ptr, (size_t)data.len);
        if (n >= 0) {
            return (ProcIo){ .count = (uint64_t)n, .status = PROC_IO_OK };
        }
        int32_t err = errno;
        if (err == EINTR) {
            continue;
        }
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return (ProcIo){ .count = 0, .status = PROC_IO_AGAIN };
        }
        if (err == EPIPE) {
            return (ProcIo){ .count = 0, .status = PROC_IO_CLOSED };
        }
        return (ProcIo){ .count = 0, .status = PROC_IO_ERROR };
    }
}

void proc_close_stream(Proc* proc, ProcStream stream) {
    assert(proc != nullptr);
    close_fd(&proc->fds[stream]);
}

void proc_close_all(Proc* proc) {
    assert(proc != nullptr);
    for (uint32_t i = 0; i < PROC_STREAM_COUNT; i += 1U) {
        close_fd(&proc->fds[i]);
    }
}

static ProcExit decode_status(int32_t status) {
    if (WIFEXITED(status)) {
        uint8_t code = u8_from_u32((uint32_t)WEXITSTATUS(status));
        return (ProcExit){ .kind = PROC_EXIT_NORMAL, .value = code };
    }
    if (WIFSIGNALED(status)) {
        uint8_t sig = u8_from_u32((uint32_t)WTERMSIG(status));
        return (ProcExit){ .kind = PROC_EXIT_SIGNALED, .value = sig };
    }
    return (ProcExit){ .kind = PROC_EXIT_LOST, .value = 0 };
}

static bool reap(Proc* proc, int32_t options) {
    for (;;) {
        int32_t status = 0;
        pid_t got = waitpid((pid_t)proc->pid, &status, options);
        if (got == (pid_t)proc->pid) {
            proc->exit = decode_status(status);
            proc->reaped = true;
            return true;
        }
        if (got == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        proc->exit = (ProcExit){ .kind = PROC_EXIT_LOST, .value = 0 };
        proc->reaped = true;
        return true;
    }
}

bool proc_poll_exit(Proc* proc) {
    assert(proc != nullptr);
    if (proc->reaped) {
        return true;
    }
    assert(proc->pid > 0);
    return reap(proc, WNOHANG);
}

static void signal_group(const Proc* proc, int32_t sig) {
    if (proc->reaped || proc->pid <= 0) {
        return;
    }
    if (kill((pid_t)-proc->pid, sig) != 0) {
        (void)kill((pid_t)proc->pid, sig);
    }
}

void proc_signal_term(Proc* proc) {
    assert(proc != nullptr);
    signal_group(proc, SIGTERM);
}

void proc_kill_and_reap(Proc* proc) {
    assert(proc != nullptr);
    proc_close_all(proc);
    if (proc->reaped || proc->pid <= 0) {
        return;
    }
    signal_group(proc, SIGTERM);
    struct timespec tick = { .tv_sec = 0, .tv_nsec = 1000000L };
    for (uint32_t i = 0; i < PROC_TERM_GRACE_MS; i += 1U) {
        if (reap(proc, WNOHANG)) {
            return;
        }
        (void)nanosleep(&tick, nullptr);
    }
    signal_group(proc, SIGKILL);
    (void)reap(proc, 0);
}

uint32_t proc_online_cpus(void) {
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 1) {
        return 1;
    }
    if (online > (long)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)online;
}
