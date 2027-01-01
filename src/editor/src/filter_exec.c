/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#include "filter.h"
#include "filter_internal.h"

#include "config/config.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "config_bridge.h"
#include "msgbuf.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u64 FILTER_DRAIN_BYTES = 1ULL << 20;
static constexpr u32 FILTER_TAG_STREAM_BITS = 2;
static constexpr u32 FILTER_TAG_STREAM_MASK = (1U << FILTER_TAG_STREAM_BITS) - 1U;
static constexpr u32 FILTER_ERR_READ_BYTES = 1024;

typedef enum : u8 {
    DRAIN_OK = 0,
    DRAIN_TOO_LARGE,
} DrainResult;

/**
 * initializes a queued filter target for the given buffer byte span.
 *
 * @param target filter target storage to initialize, must not be null.
 * @param start inclusive starting byte offset in the buffer.
 * @param end exclusive ending byte offset in the buffer.
 * @return execution status from creating the output page list.
 */
[[nodiscard]] ExecStatus filter_target_init(
    FilterTarget* target,
    Allocator allocator,
    u64 start,
    u64 end
) {
    assert(target != nullptr);

    *target = (FilterTarget){
        .start = start,
        .end = end,
        .proc = nullptr,
        .out = nullptr,
        .state = FILTER_TARGET_QUEUED,
    };
    target->err = nullptr;
    return page_list_create(allocator, &target->out);
}

/**
 * kills and reaps any running child process and destroys output storage owned
 * by a filter target.
 *
 * @param target filter target to release, must not be null.
 */
static void target_release(FilterTarget* target) {
    assert(target != nullptr);

    process_destroy(target->proc);
    target->proc = nullptr;
    page_list_destroy(target->out);
    target->out = nullptr;
    byte_buffer_destroy(target->err);
    target->err = nullptr;
}

/**
 * releases all targets, resets batch counters and state back to idle while
 * keeping reusable batch buffers, and notifies the formatter when a format
 * batch finishes.
 *
 * @param workspace active workspace, must not be null.
 */
void filter_reset_batch(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    const bool was_format = batch->kind == FILTER_FORMAT;
    const u32 format_buffer = batch->buffer.raw;
    const bool format_ok = batch->format_ok;
    const u64 count = filter_target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        target_release(filter_target_at(batch, index));
    }

    byte_buffer_clear(batch->targets);
    byte_buffer_clear(batch->input);
    byte_buffer_clear(batch->command);
    batch->phase = FILTER_IDLE;
    batch->buffer = BUFFER_NULL;
    batch->view = VIEW_NULL;
    batch->next = 0;
    batch->live = 0;
    batch->finished = 0;
    batch->dropped = 0;
    batch->out_bytes = 0;
    batch->primary = 0;
    batch->stale = false;
    batch->format_ok = false;
    batch->kind = FILTER_PIPE;
    if (was_format) {
        config_format_done(config_bridge_port(workspace), format_buffer, format_ok);
    }
}

/**
 * signals, reaps, and discards every child process and buffer owned by the
 * active filter batch.
 *
 * @param workspace active workspace, must not be null.
 */
void filter_cancel(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    const u64 count = filter_target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        process_signal_term(filter_target_at(batch, index)->proc);
    }
    filter_reset_batch(workspace);
}

/**
 * cancels the active filter batch if it targets the given buffer.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer buffer identifier being closed or reset.
 */
void filter_cancel_buffer(Workspace* workspace, BufferId buffer) {
    assert(workspace != nullptr);

    const bool matches =
        workspace->filter.phase != FILTER_IDLE && buffer_id_eq(workspace->filter.buffer, buffer);
    if (matches) {
        filter_cancel(workspace);
    }
}

/**
 * clears the stored issuing view reference on the active filter batch when
 * that view closes.
 *
 * @param workspace active workspace, must not be null.
 * @param view view identifier being closed.
 */
void filter_view_gone(Workspace* workspace, ViewId view) {
    assert(workspace != nullptr);

    const bool matches =
        workspace->filter.phase != FILTER_IDLE && view_id_eq(workspace->filter.view, view);
    if (matches) {
        workspace->filter.view = VIEW_NULL;
    }
}

/**
 * cancels any active filter batch and releases persistent batch storage.
 *
 * @param workspace active workspace, must not be null.
 */
void filter_destroy(Workspace* workspace) {
    assert(workspace != nullptr);

    filter_cancel(workspace);
    byte_buffer_destroy(workspace->filter.targets);
    workspace->filter.targets = nullptr;
    byte_buffer_destroy(workspace->filter.input);
    workspace->filter.input = nullptr;
    byte_buffer_destroy(workspace->filter.command);
    workspace->filter.command = nullptr;
}

/**
 * reports whether an asynchronous filter batch is currently active or waiting
 * to apply its results.
 *
 * @param workspace active workspace, must not be null.
 * @return true when the filter batch is not idle.
 */
[[nodiscard]] bool editor_has_filter(const Workspace* workspace) {
    assert(workspace != nullptr);

    return workspace->filter.phase != FILTER_IDLE;
}

/**
 * reports the count of settled targets and total targets in the active filter
 * batch for status line display.
 *
 * @param workspace active workspace, must not be null.
 * @param out_done output count of finished and dropped targets, must not be null.
 * @param out_total output total target count in the batch, must not be null.
 */
void filter_progress(const Workspace* workspace, u64* out_done, u64* out_total) {
    assert(workspace != nullptr);
    assert(out_done != nullptr);
    assert(out_total != nullptr);

    *out_done = workspace->filter.finished + workspace->filter.dropped;
    *out_total = filter_target_count(&workspace->filter);
}

/**
 * reports whether a byte is leading whitespace or line-break padding skipped
 * when extracting the first diagnostic line from stderr.
 *
 * @param byte byte value to classify.
 * @return true for newline, carriage return, space, or horizontal tab.
 */
[[nodiscard]] static bool is_leading_whitespace(u8 byte) {
    switch (byte) {
    case '\n':
    case '\r':
    case ' ':
    case '\t':
        return true;
    default:
        return false;
    }
}

/**
 * extracts the first non-empty line from captured stderr bytes, sanitizing
 * control bytes to spaces and appending it after a colon separator.
 *
 * @param message status message builder to append into, must not be null.
 * @param stderr_buf captured stderr bytes from a failing child, must not be null.
 */
static void first_line_into(MsgBuf* message, const ByteBuffer* stderr_buf) {
    assert(message != nullptr);

    const ByteSlice bytes = byte_buffer_slice(stderr_buf);
    u64 offset = 0;
    while (offset < bytes.len && is_leading_whitespace(bytes.ptr[offset])) {
        offset += 1U;
    }

    u8 line[EDITOR_MESSAGE_CAP];
    u64 length = 0;
    while (offset < bytes.len && length < sizeof(line)) {
        const u8 byte = bytes.ptr[offset];
        if (byte == '\n') {
            break;
        }
        const bool is_control = byte < 0x20U || byte == 0x7FU;
        if (is_control) {
            line[length] = static_cast(u8, ' ');
        } else {
            line[length] = byte;
        }
        length += 1U;
        offset += 1U;
    }
    while (length > 0 && line[length - 1U] == ' ') {
        length -= 1U;
    }
    if (length > 0) {
        msgbuf_append(message, SLICE_LIT(": "));
        msgbuf_append(message, slice_from_parts(line, length));
    }
}

/**
 * cancels the active batch and publishes an error message describing the
 * failing child's exit code or signal along with its first stderr line.
 *
 * @param workspace active workspace, must not be null.
 * @param target failing filter target, must not be null.
 */
static void fail_with_exit(Workspace* workspace, const FilterTarget* target) {
    assert(workspace != nullptr);
    assert(target != nullptr);

    MsgBuf message = { .len = 0 };
    const ProcExit exit_info = process_exit_status(target->proc);
    switch (exit_info.kind) {
    case PROC_EXIT_NORMAL:
        msgbuf_append(&message, SLICE_LIT("filter failed (exit "));
        msgbuf_append_u64(&message, exit_info.value);
        msgbuf_append(&message, SLICE_LIT(")"));
        break;
    case PROC_EXIT_SIGNALED:
        msgbuf_append(&message, SLICE_LIT("filter killed by signal "));
        msgbuf_append_u64(&message, exit_info.value);
        break;
    case PROC_EXIT_LOST:
        msgbuf_append(&message, SLICE_LIT("filter status lost"));
        break;
    }
    first_line_into(&message, target->err);
    filter_cancel(workspace);
    msgbuf_publish(workspace, &message);
}

/**
 * cancels the active filter batch and publishes a static status message.
 *
 * @param workspace active workspace, must not be null.
 * @param text status message text to display, must not be null.
 */
static void fail_with_text(Workspace* workspace, const char* text) {
    assert(workspace != nullptr);
    assert(text != nullptr);

    filter_cancel(workspace);
    ws_set_message(workspace, text);
}

/**
 * writes remaining snapshot input bytes to a child process standard input pipe,
 * closing the pipe once all input bytes have been sent or on write failure.
 *
 * @param batch active filter batch holding the input snapshot, must not be null.
 * @param target running filter target receiving input, must not be null.
 * @return success after feeding available bytes or closing the pipe.
 */
[[nodiscard]] static ExecStatus feed_stdin(const FilterBatch* batch, FilterTarget* target) {
    assert(batch != nullptr);
    assert(target != nullptr);

    while (process_stream_fd(target->proc, PROC_STDIN) >= 0) {
        const u64 remaining = target->input_len - target->input_sent;
        if (remaining == 0) {
            process_close_stream(target->proc, PROC_STDIN);
            return STATUS_OK;
        }
        const u8* from = byte_buffer_data(batch->input) + target->input_off + target->input_sent;
        const ProcIo io = process_write(target->proc, slice_from_parts(from, remaining));
        switch (io.status) {
        case PROC_IO_OK:
            target->input_sent += io.count;
            break;
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            process_close_stream(target->proc, PROC_STDIN);
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * reads available standard output bytes from a running child into paged target
 * storage up to the per-call drain budget while enforcing the global batch cap.
 *
 * @param batch active filter batch tracking total output bytes, must not be null.
 * @param target running filter target producing output, must not be null.
 * @param result output status distinguishing normal draining from cap overflow, must not be null.
 * @return success on drain or stream close, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus drain_stdout(
    FilterBatch* batch,
    FilterTarget* target,
    DrainResult* result
) {
    assert(batch != nullptr);
    assert(target != nullptr);
    assert(result != nullptr);

    u64 budget = FILTER_DRAIN_BYTES;
    *result = DRAIN_OK;
    while (budget > 0) {
        MutByteSlice room = { 0 };
        TRY(page_list_tail(target->out, &room));
        const ProcIo io = process_read(target->proc, PROC_STDOUT, room.ptr, room.len);
        switch (io.status) {
        case PROC_IO_OK:
            page_list_commit(target->out, io.count);
            batch->out_bytes += io.count;
            budget -= min_u64(budget, io.count);
            if (batch->out_bytes > FILTER_OUTPUT_CAP) {
                *result = DRAIN_TOO_LARGE;
                return STATUS_OK;
            }
            break;
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            process_close_stream(target->proc, PROC_STDOUT);
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * drains available standard error bytes from a child process, retaining up to
 * the per-target stderr cap for failure diagnostics.
 *
 * @param target running filter target producing stderr, must not be null.
 * @return success on drain or stream close, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus drain_stderr(FilterTarget* target, Allocator allocator) {
    assert(target != nullptr);

    u8 chunk[FILTER_ERR_READ_BYTES];
    while (true) {
        const ProcIo io = process_read(target->proc, PROC_STDERR, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK: {
            const u64 err_len = byte_buffer_length(target->err);
            const u64 room = FILTER_STDERR_CAP - min_u64(err_len, FILTER_STDERR_CAP);
            const u64 take = min_u64(io.count, room);
            if (take > 0) {
                TRY(filter_ensure_buf(&target->err, allocator));
                TRY(byte_buffer_append(target->err, slice_from_parts(chunk, take)));
            }
            break;
        }
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            process_close_stream(target->proc, PROC_STDERR);
            return STATUS_OK;
        }
    }
}

/**
 * returns the configured concurrency limit clamped between one and the
 * compiled maximum job cap.
 *
 * @param workspace active workspace, must not be null.
 * @return maximum simultaneous child processes allowed for a filter batch.
 */
[[nodiscard]] static u32 job_cap(const Workspace* workspace) {
    assert(workspace != nullptr);

    return max_u32(min_u32(workspace->options.filter_jobs, FILTER_JOBS_MAX), 1U);
}

/**
 * spawns child processes for queued targets up to the concurrency limit and
 * feeds initial input bytes, stopping cleanly when descriptor limits require
 * waiting for live children to finish.
 *
 * @param workspace active workspace, must not be null.
 * @return success on progress or handled failure, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus filter_start_queued(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    const u64 count = filter_target_count(batch);
    const u32 limit = job_cap(workspace);
    while (batch->phase == FILTER_RUNNING) {
        if (batch->next >= count || batch->live >= limit) {
            return STATUS_OK;
        }
        FilterTarget* target = filter_target_at(batch, batch->next);
        if (target->state == FILTER_TARGET_DROPPED) {
            batch->next += 1U;
            continue;
        }
        const ByteSlice command = byte_buffer_slice(batch->command);
        const ExecStatus spawn_status = process_spawn(workspace->allocator, command, &target->proc);
        if (spawn_status == STATUS_ERR_BUSY) {
            if (batch->live > 0) {
                return STATUS_OK;
            }
            fail_with_text(workspace, "filter: too many open files");
            return STATUS_OK;
        }
        if (spawn_status == STATUS_ERR_OOM) {
            filter_cancel(workspace);
            return STATUS_ERR_OOM;
        }
        if (spawn_status != STATUS_OK) {
            fail_with_text(workspace, "cannot start filter");
            return STATUS_OK;
        }

        target->state = FILTER_TARGET_RUNNING;
        batch->live += 1U;
        batch->next += 1U;
        TRY(feed_stdin(batch, target));
    }
    return STATUS_OK;
}

/**
 * reaps exited child processes whose stdout and stderr streams are closed,
 * cancelling the entire batch on the first non-zero or signaled exit.
 *
 * @param workspace active workspace, must not be null.
 * @param changed output flag set to true if any child exited, must not be null.
 * @return success after reaping available children.
 */
[[nodiscard]] ExecStatus filter_reap_done(Workspace* workspace, bool* changed) {
    assert(workspace != nullptr);
    assert(changed != nullptr);

    FilterBatch* batch = &workspace->filter;
    const u64 count = filter_target_count(batch);
    for (u64 index = 0; index < count && batch->phase == FILTER_RUNNING; index += 1U) {
        FilterTarget* target = filter_target_at(batch, index);
        const bool can_reap = filter_live_child(target) && filter_outputs_done(target);
        if (!can_reap || !process_poll_exit(target->proc)) {
            continue;
        }
        process_close_all(target->proc);
        batch->live -= 1U;
        *changed = true;
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }

        const ProcExit exit_info = process_exit_status(target->proc);
        const bool exited_zero = exit_info.kind == PROC_EXIT_NORMAL && exit_info.value == 0;
        if (!exited_zero) {
            fail_with_exit(workspace, target);
            return STATUS_OK;
        }
        target->state = FILTER_TARGET_DONE;
        batch->finished += 1U;
    }
    return STATUS_OK;
}

/**
 * reports whether every target in the filter batch has reached a terminal
 * state and no live child processes remain.
 *
 * @param batch filter batch to inspect, must not be null.
 * @return true when all targets are done or dropped.
 */
[[nodiscard]] bool filter_all_settled(const FilterBatch* batch) {
    assert(batch != nullptr);

    if (batch->live > 0) {
        return false;
    }
    const u64 count = filter_target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        switch (filter_target_const(batch, index)->state) {
        case FILTER_TARGET_QUEUED:
        case FILTER_TARGET_RUNNING:
            return false;
        case FILTER_TARGET_DONE:
        case FILTER_TARGET_DROPPED:
            break;
        }
    }
    return true;
}
/**
 * routes a single ready poll entry back to its target stream, ignoring stale
 * descriptors from prior batches or already-closed streams.
 *
 * @param workspace active workspace, must not be null.
 * @param batch active filter batch, must not be null.
 * @param entry poll entry returned by the event loop.
 * @param out_changed output flag set when batch failure updates visible state, must not be null.
 * @param stop output flag set when output limits aborted the batch, must not be null.
 * @return success on stream service, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus service_ready_entry(
    Workspace* workspace,
    FilterBatch* batch,
    PollEntry entry,
    bool* out_changed,
    bool* stop
) {
    assert(workspace != nullptr);
    assert(batch != nullptr);
    assert(out_changed != nullptr);
    assert(stop != nullptr);

    *stop = false;
    if (entry.revents == 0) {
        return STATUS_OK;
    }
    const u32 index = entry.tag >> FILTER_TAG_STREAM_BITS;
    const u32 stream = entry.tag & FILTER_TAG_STREAM_MASK;
    if (index >= filter_target_count(batch) || stream >= PROC_STREAM_COUNT) {
        return STATUS_OK;
    }

    FilterTarget* target = filter_target_at(batch, index);
    const ProcStream proc_stream = static_cast(ProcStream, stream);
    const bool valid_target = target->state == FILTER_TARGET_RUNNING
                              && process_stream_fd(target->proc, proc_stream) == entry.fd;
    if (!valid_target) {
        return STATUS_OK;
    }

    ExecStatus status = STATUS_OK;
    DrainResult drained = DRAIN_OK;
    switch (proc_stream) {
    case PROC_STDIN:
        status = feed_stdin(batch, target);
        break;
    case PROC_STDOUT:
        status = drain_stdout(batch, target, &drained);
        break;
    case PROC_STDERR:
        status = drain_stderr(target, workspace->allocator);
        break;
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (drained == DRAIN_TOO_LARGE) {
        fail_with_text(workspace, "filter output too large");
        *out_changed = true;
        *stop = true;
    }
    return STATUS_OK;
}

/**
 * services ready child descriptors, reaps exited processes, spawns queued
 * targets, and applies completed batch edits when no insert group is open.
 *
 * @param workspace active workspace, must not be null.
 * @param ready array of poll entries from the event loop, must not be null when count is nonzero.
 * @param count number of entries in the ready array.
 * @param out_changed output flag set to true when visible state changed, must not be null.
 * @return success on completion, or an allocation or edit application error, which also cancels
 * the batch.
 */
[[nodiscard]] ExecStatus editor_handle_poll(
    Workspace* workspace,
    const PollEntry* ready,
    u32 count,
    bool* out_changed
) {
    assert(workspace != nullptr);
    assert(count == 0 || ready != nullptr);
    assert(out_changed != nullptr);

    FilterBatch* batch = &workspace->filter;
    *out_changed = false;
    for (u32 index = 0; index < count && batch->phase == FILTER_RUNNING; index += 1U) {
        bool stop = false;
        const ExecStatus status =
            service_ready_entry(workspace, batch, ready[index], out_changed, &stop);
        if (status != STATUS_OK) {
            filter_cancel(workspace);
        }
        if (status != STATUS_OK || stop) {
            return status;
        }
    }
    const ExecStatus status = filter_advance(workspace, out_changed);
    if (status != STATUS_OK && batch->phase != FILTER_IDLE) {
        filter_cancel(workspace);
    }
    return status;
}

/**
 * populates poll descriptors for active filter child streams up to the given
 * capacity, tagging each entry with its target index and stream kind.
 *
 * @param workspace active workspace, must not be null.
 * @param out destination poll entry array, must not be null when capacity is nonzero.
 * @param capacity maximum number of entries to write.
 * @return number of poll descriptors written.
 */
[[nodiscard]] u32 editor_poll_fds(const Workspace* workspace, PollEntry* out, u32 capacity) {
    assert(workspace != nullptr);
    assert(capacity == 0 || out != nullptr);

    const FilterBatch* batch = &workspace->filter;
    if (batch->phase != FILTER_RUNNING) {
        return 0;
    }

    u32 written = 0;
    const u64 count = filter_target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        const FilterTarget* target = filter_target_const(batch, index);
        if (target->state != FILTER_TARGET_RUNNING) {
            continue;
        }
        for (u32 stream = 0; stream < PROC_STREAM_COUNT; stream += 1U) {
            const ProcStream proc_stream = static_cast(ProcStream, stream);
            const i32 stream_fd = process_stream_fd(target->proc, proc_stream);
            if (stream_fd < 0) {
                continue;
            }
            if (written >= capacity) {
                return written;
            }
            assert(index < (UINT32_MAX >> FILTER_TAG_STREAM_BITS));
            u16 events = PROC_POLL_IN;
            if (proc_stream == PROC_STDIN) {
                events = PROC_POLL_OUT;
            }
            out[written] = (PollEntry){
                .fd = stream_fd,
                .events = events,
                .revents = 0,
                .tag = (narrow_u32(index) << FILTER_TAG_STREAM_BITS) | stream,
            };
            written += 1U;
        }
    }
    return written;
}

/**
 * returns the maximum poll sleep timeout in milliseconds required by the
 * active filter batch.
 *
 * @param workspace active workspace, must not be null.
 * @return timeout in milliseconds, zero when ready to apply, or negative one.
 */
[[nodiscard]] i32 editor_poll_timeout_ms(const Workspace* workspace) {
    assert(workspace != nullptr);

    const FilterBatch* batch = &workspace->filter;
    switch (batch->phase) {
    case FILTER_IDLE:
        return -1;
    case FILTER_READY:
        if (ws_buffer_const(workspace, batch->buffer)->group_open) {
            return -1;
        }
        return 0;
    case FILTER_RUNNING: {
        const u64 count = filter_target_count(batch);
        for (u64 index = 0; index < count; index += 1U) {
            const FilterTarget* target = filter_target_const(batch, index);
            if (filter_live_child(target) && filter_outputs_done(target)) {
                return FILTER_REAP_POLL_MS;
            }
        }
        return -1;
    }
    }
    return -1;
}
