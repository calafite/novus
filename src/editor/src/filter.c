/*
 * author: Walter Linhares
 * created: 2026-11-19
 * modified: 2026-12-28
 */
#include "editor/filter.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "config/config.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/config_bridge.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/job.h"
#include "editor/msgbuf.h"
#include "editor/search.h"
#include "workspace_internal.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>

constexpr u64 FILTER_DRAIN_BYTES = 1ULL << 20;
constexpr u32 FILTER_TAG_STREAM_BITS = 2;
constexpr u32 FILTER_TAG_STREAM_MASK = (1U << FILTER_TAG_STREAM_BITS) - 1U;
constexpr u32 FILTER_ERR_READ_BYTES = 1024;

typedef enum : u8 {
    DRAIN_OK = 0,
    DRAIN_TOO_LARGE,
} DrainResult;

typedef struct {
    Allocator allocator;
    SelectionSet* edits;
    ByteBuffer* text;
    ByteBuffer* spans;
    ByteBuffer* slices;
    u64 kept;
    u64 primary;
} ApplyPlan;

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * returns a mutable pointer to the filter target at the given index.
 *
 * @param batch active filter batch, must not be null.
 * @param index zero-based target index within bounds.
 * @return mutable pointer to the indexed target.
 */
[[nodiscard]] static FilterTarget* target_at(FilterBatch* batch, u64 index) {
    assert(batch != nullptr);
    assert(index < byte_buffer_length(batch->targets) / static_cast(u64, sizeof(FilterTarget)));

    return &reinterpret_cast(
        FilterTarget*, reinterpret_cast(void*, byte_buffer_mutable_data(batch->targets))
    )[index];
}

/**
 * returns a read-only pointer to the filter target at the given index.
 *
 * @param batch filter batch to inspect, must not be null.
 * @param index zero-based target index within bounds.
 * @return read-only pointer to the indexed target.
 */
[[nodiscard]] static const FilterTarget* target_at_const(const FilterBatch* batch, u64 index) {
    assert(batch != nullptr);
    assert(index < byte_buffer_length(batch->targets) / static_cast(u64, sizeof(FilterTarget)));

    return &reinterpret_cast(
        const FilterTarget*, reinterpret_cast(const void*, byte_buffer_data(batch->targets))
    )[index];
}

/**
 * returns the number of targets stored in a filter batch.
 *
 * @param batch filter batch to inspect, must not be null.
 * @return count of targets in the batch.
 */
[[nodiscard]] static u64 target_count(const FilterBatch* batch) {
    assert(batch != nullptr);

    return byte_buffer_length(batch->targets) / static_cast(u64, sizeof(FilterTarget));
}

/**
 * reports whether a filter target owns a spawned child process that has not yet
 * been reaped.
 *
 * @param target filter target to inspect, must not be null.
 * @return true when a live child process exists.
 */
[[nodiscard]] static bool has_live_child(const FilterTarget* target) {
    assert(target != nullptr);

    return target->proc != nullptr && !process_is_reaped(target->proc);
}

/**
 * reports whether both standard output and standard error descriptors of a
 * target child process have reached end of stream and been closed.
 *
 * @param target filter target to inspect, must not be null.
 * @return true when both output streams are closed.
 */
[[nodiscard]] static bool outputs_closed(const FilterTarget* target) {
    assert(target != nullptr);

    return process_stream_fd(target->proc, PROC_STDOUT) < 0
           && process_stream_fd(target->proc, PROC_STDERR) < 0;
}

/**
 * initializes a queued filter target for the given buffer byte span.
 *
 * @param target filter target storage to initialize, must not be null.
 * @param start inclusive starting byte offset in the buffer.
 * @param end exclusive ending byte offset in the buffer.
 * @return execution status from creating the output page list.
 */
[[nodiscard]] static ExecStatus target_init(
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
static void reset_batch(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    const bool was_format = batch->kind == FILTER_FORMAT;
    const u32 format_buffer = batch->buffer.raw;
    const bool format_ok = batch->format_ok;
    const u64 count = target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        target_release(target_at(batch, index));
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
    const u64 count = target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        process_signal_term(target_at(batch, index)->proc);
    }
    reset_batch(workspace);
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
    *out_total = target_count(&workspace->filter);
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
                TRY(ensure_buf(&target->err, allocator));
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
[[nodiscard]] static ExecStatus start_queued(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    const u64 count = target_count(batch);
    const u32 limit = job_cap(workspace);
    while (batch->phase == FILTER_RUNNING) {
        if (batch->next >= count || batch->live >= limit) {
            return STATUS_OK;
        }
        FilterTarget* target = target_at(batch, batch->next);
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
[[nodiscard]] static ExecStatus reap_finished(Workspace* workspace, bool* changed) {
    assert(workspace != nullptr);
    assert(changed != nullptr);

    FilterBatch* batch = &workspace->filter;
    const u64 count = target_count(batch);
    for (u64 index = 0; index < count && batch->phase == FILTER_RUNNING; index += 1U) {
        FilterTarget* target = target_at(batch, index);
        const bool can_reap = has_live_child(target) && outputs_closed(target);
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
[[nodiscard]] static bool all_settled(const FilterBatch* batch) {
    assert(batch != nullptr);

    if (batch->live > 0) {
        return false;
    }
    const u64 count = target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        switch (target_at_const(batch, index)->state) {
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
 * copies each selection's bytes from the buffer into the contiguous batch input
 * snapshot and records per-target input slices.
 *
 * @param buffer source text buffer, must not be null.
 * @param set selection set describing spans to snapshot, must not be null.
 * @param input destination contiguous snapshot buffer, must not be null.
 * @param batch active filter batch owning target entries, must not be null.
 * @return success on completion, or an allocation or buffer read error.
 */
[[nodiscard]] static ExecStatus byte_range_snapshot(
    const Buffer* buffer,
    const SelectionSet* set,
    ByteBuffer* input,
    FilterBatch* batch
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    assert(input != nullptr);
    assert(batch != nullptr);

    const u64 count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    for (u64 index = 0; index < count; index += 1U) {
        FilterTarget* target = target_at(batch, index);
        const u64 length = sel_len(items[index]);
        const u64 offset = byte_buffer_length(input);
        target->input_off = offset;
        target->input_len = length;
        if (length == 0) {
            continue;
        }

        TRY(byte_buffer_resize(input, offset + length));
        TRY(buffer_read(
            buffer, sel_start(items[index]), length, byte_buffer_mutable_data(input) + offset
        ));
    }
    return STATUS_OK;
}

/**
 * maps a filter mode to the selection sweep edit operation used when applying
 * batch output to the buffer.
 *
 * @param kind filter mode of the batch.
 * @return selection edit kind corresponding to the filter mode.
 */
[[nodiscard]] static SelEditKind edit_kind_for(FilterKind kind) {
    switch (kind) {
    case FILTER_PIPE:
    case FILTER_FORMAT:
        return SEL_EDIT_REPLACE;
    case FILTER_INSERT_OUTPUT:
        return SEL_EDIT_INSERT_BEFORE;
    case FILTER_APPEND_OUTPUT:
        return SEL_EDIT_INSERT_AFTER;
    }
    return SEL_EDIT_REPLACE;
}

/**
 * initializes an empty edit application plan.
 *
 * @param plan plan storage to initialize, must not be null.
 */
static void plan_init(ApplyPlan* plan, Allocator allocator) {
    assert(plan != nullptr);

    *plan = (ApplyPlan){ .allocator = allocator };
}

/**
 * releases all selection and heap buffers owned by an edit application plan.
 *
 * @param plan plan storage to destroy, must not be null.
 */
static void plan_destroy(ApplyPlan* plan) {
    assert(plan != nullptr);

    sel_set_destroy(plan->edits);
    plan->edits = nullptr;
    byte_buffer_destroy(plan->text);
    plan->text = nullptr;
    byte_buffer_destroy(plan->spans);
    plan->spans = nullptr;
    byte_buffer_destroy(plan->slices);
    plan->slices = nullptr;
}

/**
 * reports whether a remapped target span overlaps or duplicates the preceding
 * kept target span in the same batch.
 *
 * @param target candidate target to test, must not be null.
 * @param previous last kept target before this one, or null for the first target.
 * @return true when the target overlaps the previous kept span.
 */
[[nodiscard]] static bool overlaps_previous(
    const FilterTarget* target,
    const FilterTarget* previous
) {
    assert(target != nullptr);

    if (previous == nullptr) {
        return false;
    }
    if (target->start < previous->end) {
        return true;
    }
    if (target->start != target->end) {
        return false;
    }
    if (previous->start != previous->end) {
        return false;
    }
    return target->start == previous->start;
}

/**
 * flattens one completed target's output pages into the plan text buffer and
 * appends its span and target selection to the plan.
 *
 * @param plan edit application plan to append into, must not be null.
 * @param target completed filter target to incorporate, must not be null.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus append_plan_target(ApplyPlan* plan, FilterTarget* target) {
    assert(plan != nullptr);
    assert(target != nullptr);

    TRY(ensure_buf(&plan->text, plan->allocator));
    const ByteSpan span = {
        .off = byte_buffer_length(plan->text),
        .len = page_list_length(target->out),
    };
    TRY(page_list_flatten(target->out, plan->text));
    TRY(ensure_buf(&plan->spans, plan->allocator));
    TRY(byte_buffer_append(
        plan->spans,
        slice_from_parts(reinterpret_cast(const u8*, &span), static_cast(u64, sizeof(span)))
    ));
    if (plan->edits == nullptr) {
        TRY(sel_set_create(plan->allocator, &plan->edits));
    }
    TRY(sel_set_push(plan->edits, sel_from_range(target->start, target->end, true)));
    page_list_clear(target->out);
    return STATUS_OK;
}

/**
 * populates the slice array inside a built plan to point into the contiguous
 * flattened output text buffer.
 *
 * @param plan populated edit application plan, must not be null.
 * @return success on allocation, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus materialize_plan_slices(ApplyPlan* plan) {
    assert(plan != nullptr);

    if (plan->kept == 0) {
        return STATUS_OK;
    }
    TRY(ensure_buf(&plan->slices, plan->allocator));
    TRY(byte_buffer_resize(plan->slices, plan->kept * static_cast(u64, sizeof(ByteSlice))));

    ByteSlice* slices = reinterpret_cast(
        ByteSlice*, reinterpret_cast(void*, byte_buffer_mutable_data(plan->slices))
    );
    const ByteSpan* spans = reinterpret_cast(
        const ByteSpan*, reinterpret_cast(const void*, byte_buffer_data(plan->spans))
    );
    for (u64 index = 0; index < plan->kept; index += 1U) {
        if (spans[index].len == 0) {
            slices[index] = slice_empty();
        } else {
            slices[index] =
                slice_from_parts(byte_buffer_data(plan->text) + spans[index].off, spans[index].len);
        }
    }
    return STATUS_OK;
}

/**
 * collects surviving non-overlapping batch targets into an ordered edit plan,
 * tracking dropped targets and mapping the primary selection index.
 *
 * @param batch completed filter batch, must not be null.
 * @param plan initialized output plan, must not be null.
 * @param out_dropped counter incremented for overlapping targets dropped here, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus plan_build(FilterBatch* batch, ApplyPlan* plan, u64* out_dropped) {
    assert(batch != nullptr);
    assert(plan != nullptr);
    assert(out_dropped != nullptr);

    const u64 count = target_count(batch);
    const FilterTarget* previous = nullptr;
    bool primary_set = false;
    for (u64 index = 0; index < count; index += 1U) {
        FilterTarget* target = target_at(batch, index);
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        if (overlaps_previous(target, previous)) {
            *out_dropped += 1U;
            continue;
        }
        previous = target;
        TRY(append_plan_target(plan, target));
        if (!primary_set && index >= batch->primary) {
            plan->primary = plan->kept;
            primary_set = true;
        }
        plan->kept += 1U;
    }
    if (!primary_set && plan->kept > 0) {
        plan->primary = plan->kept - 1U;
    }
    return materialize_plan_slices(plan);
}

/**
 * chooses the view through which a completed batch applies its edits, preferring
 * the issuing view when it still displays the target buffer.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer target buffer identifier.
 * @param preferred issuing view identifier, or null if closed.
 * @return matching view identifier, or null when no view shows the buffer.
 */
[[nodiscard]] static ViewId pick_view(
    const Workspace* workspace,
    BufferId buffer,
    ViewId preferred
) {
    assert(workspace != nullptr);

    const bool preferred_valid =
        !view_id_is_null(preferred)
        && buffer_id_eq(ws_view_const(workspace, preferred)->buffer, buffer);
    if (preferred_valid) {
        return preferred;
    }
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        if (buffer_id_eq(ws_view_const(workspace, id)->buffer, buffer)) {
            return id;
        }
    }
    return VIEW_NULL;
}

/**
 * formats and publishes a status message summarizing applied and dropped
 * filter targets.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter mode that produced the edits.
 * @param applied count of applied targets.
 * @param dropped count of dropped targets.
 */
static void publish_result(Workspace* workspace, FilterKind kind, u64 applied, u64 dropped) {
    assert(workspace != nullptr);

    MsgBuf message = { .len = 0 };
    switch (kind) {
    case FILTER_PIPE:
        msgbuf_append(&message, SLICE_LIT("filtered "));
        break;
    case FILTER_INSERT_OUTPUT:
        msgbuf_append(&message, SLICE_LIT("inserted output at "));
        break;
    case FILTER_APPEND_OUTPUT:
        msgbuf_append(&message, SLICE_LIT("appended output at "));
        break;
    case FILTER_FORMAT:
        msgbuf_append(&message, SLICE_LIT("formatted "));
        break;
    }
    msgbuf_append_u64(&message, applied);
    if (applied == 1U) {
        msgbuf_append(&message, SLICE_LIT(" selection"));
    } else {
        msgbuf_append(&message, SLICE_LIT(" selections"));
    }
    if (dropped > 0) {
        msgbuf_append(&message, SLICE_LIT(", "));
        msgbuf_append_u64(&message, dropped);
        if (dropped == 1U) {
            msgbuf_append(&message, SLICE_LIT(" target dropped"));
        } else {
            msgbuf_append(&message, SLICE_LIT(" targets dropped"));
        }
    }
    msgbuf_publish(workspace, &message);
}

/**
 * applies a prepared edit plan to the target buffer in one undo group, updating
 * the issuing view's selections when the issuing view is still active.
 *
 * @param workspace active workspace, must not be null.
 * @param plan prepared edit plan, must not be null.
 * @param view_id view displaying the target buffer.
 * @param is_issuer true when view_id is the view that launched the filter.
 * @return success on commit, or the first group, sweep, or mapping error.
 */
[[nodiscard]] static ExecStatus apply_plan(
    Workspace* workspace,
    ApplyPlan* plan,
    ViewId view_id,
    bool is_issuer
) {
    assert(workspace != nullptr);
    assert(plan != nullptr);

    const BufferId buffer = workspace->filter.buffer;
    BufferSlot* slot = ws_buffer(workspace, buffer);
    View* view = ws_view(workspace, view_id);
    EditCtx edit = {
        .ws = workspace,
        .view_id = view_id,
        .view = view,
        .slot = slot,
        .buf = slot->buf,
    };
    const SelEditSpec spec = { edit_kind_for(workspace->filter.kind), SEL_LAND_COVER };
    sel_set_set_primary(plan->edits, plan->primary);

    TRY(ed_group_begin(&edit));
    TRY(ed_sweep_other(
        &edit, plan->edits, spec,
        reinterpret_cast(
            const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(plan->slices))
        ),
        plan->kept
    ));
    if (is_issuer) {
        ed_swap_set(&edit, &plan->edits);
    }
    TRY(ed_changes_finish(&edit, !is_issuer, ASSOC_AFTER));
    return ed_group_commit(&edit);
}

/**
 * reports whether a byte is a UTF-8 continuation byte.
 *
 * @param byte byte value to classify.
 * @return true when the top two bits match a UTF-8 continuation byte.
 */
[[nodiscard]] static bool is_continuation(u8 byte) {
    return (byte & 0xC0U) == 0x80U;
}

/**
 * computes the longest matching prefix between two byte buffers aligned backward
 * to avoid splitting a multi-byte UTF-8 sequence.
 *
 * @param old_bytes original buffer bytes, must not be null when old_len is nonzero.
 * @param old_len byte length of old_bytes.
 * @param new_bytes formatted buffer bytes, must not be null when new_len is nonzero.
 * @param new_len byte length of new_bytes.
 * @return utf-8-aligned shared prefix length in bytes.
 */
[[nodiscard]] static u64 common_utf8_prefix(
    const u8* old_bytes,
    u64 old_len,
    const u8* new_bytes,
    u64 new_len
) {
    assert(old_len == 0 || old_bytes != nullptr);
    assert(new_len == 0 || new_bytes != nullptr);

    const u64 limit = min_u64(old_len, new_len);
    u64 prefix = 0;
    while (prefix < limit && old_bytes[prefix] == new_bytes[prefix]) {
        prefix += 1U;
    }
    while (prefix > 0 && prefix < old_len) {
        if (!is_continuation(old_bytes[prefix])) {
            break;
        }
        prefix -= 1U;
    }
    return prefix;
}

/**
 * computes the longest matching suffix after a shared prefix, aligned backward
 * from the end to avoid splitting a multi-byte UTF-8 sequence.
 *
 * @param old_bytes original buffer bytes, must not be null when old_len is nonzero.
 * @param old_len byte length of old_bytes.
 * @param new_bytes formatted buffer bytes, must not be null when new_len is nonzero.
 * @param new_len byte length of new_bytes.
 * @param prefix shared prefix byte length that suffix matching must not cross.
 * @return utf-8-aligned shared suffix length in bytes.
 */
[[nodiscard]] static u64 common_utf8_suffix(
    const u8* old_bytes,
    u64 old_len,
    const u8* new_bytes,
    u64 new_len,
    u64 prefix
) {
    assert(old_len == 0 || old_bytes != nullptr);
    assert(new_len == 0 || new_bytes != nullptr);

    const u64 limit = min_u64(old_len, new_len);
    u64 suffix = 0;
    while (suffix < limit - prefix) {
        if (old_bytes[old_len - 1U - suffix] != new_bytes[new_len - 1U - suffix]) {
            break;
        }
        suffix += 1U;
    }
    while (suffix > 0 && is_continuation(old_bytes[old_len - suffix])) {
        suffix -= 1U;
    }
    return suffix;
}

/**
 * applies formatted whole-buffer output as the minimal differing span if the
 * buffer remained unmodified while the formatter ran.
 *
 * @param workspace active workspace, must not be null.
 * @param view_id view displaying the formatted buffer.
 * @return success on completion or discard, or an allocation or edit error.
 */
[[nodiscard]] static ExecStatus apply_format(Workspace* workspace, ViewId view_id) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    if (batch->stale) {
        ws_set_message(workspace, "format discarded: the buffer changed meanwhile");
        return STATUS_OK;
    }

    ApplyPlan plan;
    plan_init(&plan, workspace->allocator);
    FilterTarget* target = target_at(batch, 0);
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &plan.text);
    if (status == STATUS_OK) {
        status = page_list_flatten(target->out, plan.text);
    }
    if (status != STATUS_OK) {
        plan_destroy(&plan);
        return status;
    }

    const u8* old_bytes = byte_buffer_data(batch->input);
    const u64 old_len = byte_buffer_length(batch->input);
    const u8* new_bytes = byte_buffer_data(plan.text);
    const u64 new_len = byte_buffer_length(plan.text);
    const u64 prefix = common_utf8_prefix(old_bytes, old_len, new_bytes, new_len);
    const u64 suffix = common_utf8_suffix(old_bytes, old_len, new_bytes, new_len, prefix);

    if (prefix == old_len && old_len == new_len) {
        batch->format_ok = true;
        ws_set_message(workspace, "already formatted");
        plan_destroy(&plan);
        return STATUS_OK;
    }

    const ByteSlice middle =
        slice_sub(slice_from_parts(new_bytes, new_len), prefix, new_len - suffix);
    status = sel_set_create(workspace->allocator, &plan.edits);
    if (status == STATUS_OK) {
        status = sel_set_push(plan.edits, sel_from_range(prefix, old_len - suffix, true));
    }
    if (status == STATUS_OK) {
        status = ensure_buf(&plan.slices, plan.allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            plan.slices,
            slice_from_parts(reinterpret_cast(const u8*, &middle), static_cast(u64, sizeof(middle)))
        );
    }
    plan.kept = 1;
    plan.primary = 0;
    if (status == STATUS_OK) {
        status = apply_plan(workspace, &plan, view_id, false);
    }
    if (status == STATUS_OK) {
        batch->format_ok = true;
        ws_set_message(workspace, "formatted");
    }
    plan_destroy(&plan);
    return status;
}

/**
 * applies a finished filter batch once no insert undo group is open on the
 * target buffer, then resets batch state back to idle.
 *
 * @param workspace active workspace with a ready batch, must not be null.
 * @return success on application or deferral, or the first allocation or edit error.
 */
[[nodiscard]] static ExecStatus try_apply(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    assert(batch->phase == FILTER_READY);
    if (ws_buffer(workspace, batch->buffer)->group_open) {
        return STATUS_OK;
    }

    const ViewId view_id = pick_view(workspace, batch->buffer, batch->view);
    if (view_id_is_null(view_id)) {
        filter_cancel(workspace);
        ws_set_message(workspace, "filter discarded: buffer is not shown");
        return STATUS_OK;
    }

    const bool is_issuer = view_id_eq(view_id, batch->view);
    const FilterKind kind = batch->kind;
    batch->phase = FILTER_IDLE;
    if (kind == FILTER_FORMAT) {
        const ExecStatus format_status = apply_format(workspace, view_id);
        reset_batch(workspace);
        return format_status;
    }

    u64 dropped = batch->dropped;
    ApplyPlan plan;
    plan_init(&plan, workspace->allocator);
    ExecStatus status = plan_build(batch, &plan, &dropped);
    if (status == STATUS_OK && plan.kept == 0) {
        ws_set_message(workspace, "filter: all targets dropped");
    } else if (status == STATUS_OK) {
        status = apply_plan(workspace, &plan, view_id, is_issuer);
        if (status == STATUS_OK) {
            publish_result(workspace, kind, plan.kept, dropped);
        }
    }
    plan_destroy(&plan);
    reset_batch(workspace);
    return status;
}

/**
 * drives state transitions on the active filter batch: reaping finished
 * processes, spawning queued processes, transitioning to ready when settled,
 * and applying edits when possible.
 *
 * @param workspace active workspace, must not be null.
 * @param changed output flag set to true if visible editor state changed, must not be null.
 * @return success on completion, or the first runtime error.
 */
[[nodiscard]] static ExecStatus advance(Workspace* workspace, bool* changed) {
    assert(workspace != nullptr);
    assert(changed != nullptr);

    FilterBatch* batch = &workspace->filter;
    if (batch->phase == FILTER_RUNNING) {
        ExecStatus status = reap_finished(workspace, changed);
        if (status != STATUS_OK || batch->phase != FILTER_RUNNING) {
            return status;
        }
        status = start_queued(workspace);
        if (status != STATUS_OK || batch->phase != FILTER_RUNNING) {
            return status;
        }
        if (batch->next >= target_count(batch) && all_settled(batch)) {
            batch->phase = FILTER_READY;
            *changed = true;
        }
    }
    if (batch->phase == FILTER_READY) {
        const ExecStatus status = try_apply(workspace);
        *changed = true;
        return status;
    }
    return STATUS_OK;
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
    if (index >= target_count(batch) || stream >= PROC_STREAM_COUNT) {
        return STATUS_OK;
    }

    FilterTarget* target = target_at(batch, index);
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
 * @return success on completion, or an allocation or edit application error.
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
        if (status != STATUS_OK || stop) {
            return status;
        }
    }
    return advance(workspace, out_changed);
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
    const u64 count = target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        const FilterTarget* target = target_at_const(batch, index);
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
        const u64 count = target_count(batch);
        for (u64 index = 0; index < count; index += 1U) {
            const FilterTarget* target = target_at_const(batch, index);
            if (has_live_child(target) && outputs_closed(target)) {
                return FILTER_REAP_POLL_MS;
            }
        }
        return -1;
    }
    }
    return -1;
}

/**
 * initializes filter target slots for every selection in a started batch.
 *
 * @param batch active filter batch owning target storage, must not be null.
 * @param allocator allocator used for each target output page list.
 * @param selections source selections defining target byte ranges, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus init_batch_targets(
    FilterBatch* batch,
    Allocator allocator,
    const SelectionSet* selections
) {
    const u64 count = sel_set_count(selections);
    const Selection* items = sel_set_items(selections);
    for (u64 index = 0; index < count; index += 1U) {
        const ExecStatus status = target_init(
            target_at(batch, index), allocator, sel_start(items[index]), sel_end(items[index])
        );
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * starts an asynchronous shell filter batch over the focused view's
 * selections. only one batch runs at a time; starting another while active
 * reports a status message instead.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter mode selecting pipe replacement or output insertion.
 * @param command shell command string executed per selection.
 * @return success on startup or status report, or an allocation error.
 */
[[nodiscard]] ExecStatus filter_start(Workspace* workspace, FilterKind kind, ByteSlice command) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    if (command.len == 0) {
        ws_set_message(workspace, "no command");
        return STATUS_OK;
    }
    if (batch->phase != FILTER_IDLE) {
        ws_set_message(workspace, "filter already running: Ctrl-c cancels it");
        return STATUS_OK;
    }

    View* view = ws_focused_view(workspace);
    const BufferSlot* slot = ws_focused_buffer(workspace);
    const u64 count = sel_set_count(view->sel);
    assert(count > 0);

    batch->kind = kind;
    batch->buffer = view->buffer;
    batch->view = workspace->focus;
    batch->primary = sel_set_primary_index(view->sel);
    ExecStatus status = ensure_buf(&batch->command, workspace->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_append(batch->command, command);
    }
    if (status == STATUS_OK) {
        status = ensure_buf(&batch->targets, workspace->allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_resize(batch->targets, count * static_cast(u64, sizeof(FilterTarget)));
    }
    if (status != STATUS_OK) {
        byte_buffer_clear(batch->targets);
        reset_batch(workspace);
        return status;
    }

    status = init_batch_targets(batch, workspace->allocator, view->sel);
    if (status != STATUS_OK) {
        reset_batch(workspace);
        return status;
    }
    if (kind == FILTER_PIPE) {
        status = ensure_buf(&batch->input, workspace->allocator);
        if (status == STATUS_OK) {
            status = byte_range_snapshot(slot->buf, view->sel, batch->input, batch);
        }
    }
    if (status != STATUS_OK) {
        reset_batch(workspace);
        return status;
    }

    batch->phase = FILTER_RUNNING;
    bool changed = false;
    status = advance(workspace, &changed);
    if (status != STATUS_OK) {
        filter_cancel(workspace);
    }
    return status;
}

/**
 * starts formatting the entire focused buffer through an external shell
 * command, replacing only the minimal changed byte span if the buffer stays
 * unmodified and the child exits cleanly.
 *
 * @param workspace active workspace, must not be null.
 * @param command shell command string executed on the buffer contents.
 * @param out_started output flag set to true if formatting started, must not be null.
 * @return success on completion, or an allocation or buffer read error.
 */
[[nodiscard]] ExecStatus filter_start_format(
    Workspace* workspace,
    ByteSlice command,
    bool* out_started
) {
    assert(workspace != nullptr);
    assert(out_started != nullptr);

    FilterBatch* batch = &workspace->filter;
    *out_started = false;
    if (command.len == 0 || batch->phase != FILTER_IDLE) {
        return STATUS_OK;
    }

    const BufferSlot* slot = ws_focused_buffer(workspace);
    const u64 total_bytes = buffer_total_bytes(slot->buf);
    if (total_bytes == 0 || slot->group_open) {
        return STATUS_OK;
    }

    batch->kind = FILTER_FORMAT;
    batch->buffer = ws_focused_view_const(workspace)->buffer;
    batch->view = workspace->focus;
    ExecStatus status = ensure_buf(&batch->command, workspace->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_append(batch->command, command);
    }
    if (status == STATUS_OK) {
        status = ensure_buf(&batch->targets, workspace->allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_resize(batch->targets, static_cast(u64, sizeof(FilterTarget)));
    }
    if (status == STATUS_OK) {
        status = target_init(target_at(batch, 0), workspace->allocator, 0, total_bytes);
    }
    if (status == STATUS_OK) {
        status = ensure_buf(&batch->input, workspace->allocator);
    }
    if (status == STATUS_OK) {
        target_at(batch, 0)->input_len = total_bytes;
        status = byte_buffer_resize(batch->input, total_bytes);
    }
    if (status == STATUS_OK) {
        status = buffer_read(slot->buf, 0, total_bytes, byte_buffer_mutable_data(batch->input));
    }
    if (status != STATUS_OK) {
        byte_buffer_clear(batch->targets);
        batch->kind = FILTER_PIPE;
        reset_batch(workspace);
        return status;
    }

    batch->phase = FILTER_RUNNING;
    *out_started = true;
    bool changed = false;
    status = advance(workspace, &changed);
    if (status != STATUS_OK) {
        filter_cancel(workspace);
    }
    return status;
}

/**
 * opens a shell filter prompt for piping, inserting, or appending command
 * output across the focused view's selections, unless a filter batch is
 * already active.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter prompt variant determining the edit mode.
 * @return success on completion, or a prompt open error.
 */
[[nodiscard]] ExecStatus filter_prompt_open(Workspace* workspace, PromptKind kind) {
    assert(workspace != nullptr);
    assert(prompt_kind_is_filter(kind));

    if (workspace->filter.phase != FILTER_IDLE) {
        ws_set_message(workspace, "filter already running: Ctrl-c cancels it");
        return STATUS_OK;
    }
    return ex_prompt_open(workspace, kind);
}

/**
 * maps a filter prompt kind to its corresponding filter batch execution mode.
 *
 * @param kind prompt kind from the command line.
 * @return filter mode matching the prompt kind.
 */
[[nodiscard]] static FilterKind kind_for_prompt(PromptKind kind) {
    switch (kind) {
    case PROMPT_INSERT_OUTPUT:
        return FILTER_INSERT_OUTPUT;
    case PROMPT_APPEND_OUTPUT:
        return FILTER_APPEND_OUTPUT;
    case PROMPT_PIPE:
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return FILTER_PIPE;
    }
    return FILTER_PIPE;
}

/**
 * starts a filter batch from the active prompt text and closes the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @return success on batch start or message report, or an allocation error.
 */
[[nodiscard]] ExecStatus filter_prompt_confirm(Workspace* workspace) {
    assert(workspace != nullptr);
    assert(prompt_kind_is_filter(workspace->prompt.kind));

    const FilterKind kind = kind_for_prompt(workspace->prompt.kind);
    const ByteSlice command = byte_buffer_slice(workspace->prompt.text);
    const ExecStatus status = filter_start(workspace, kind, command);
    ex_prompt_close(workspace);
    return status;
}

/**
 * terminates and discards a single filter target whose buffer span collapsed
 * during an intervening edit.
 *
 * @param batch active filter batch, must not be null.
 * @param target filter target to drop, must not be null.
 */
static void drop_target(FilterBatch* batch, FilterTarget* target) {
    assert(batch != nullptr);
    assert(target != nullptr);

    if (has_live_child(target)) {
        process_signal_term(target->proc);
    }
    process_close_all(target->proc);
    page_list_clear(target->out);
    byte_buffer_clear(target->err);
    if (target->state == FILTER_TARGET_DONE) {
        batch->finished -= 1U;
    }
    target->state = FILTER_TARGET_DROPPED;
    batch->dropped += 1U;
}

/**
 * remaps all active target byte spans in the filter batch across a position
 * map, aligning boundaries to UTF-8 codepoints and dropping collapsed spans.
 *
 * @param workspace active workspace, must not be null.
 * @param map position mapping describing recent buffer edits, must not be null.
 * @return success after remapping active targets.
 */
[[nodiscard]] static ExecStatus remap_with(Workspace* workspace, const PosMap* map) {
    assert(workspace != nullptr);
    assert(map != nullptr);

    FilterBatch* batch = &workspace->filter;
    batch->stale = true;
    const Buffer* buffer = ws_buffer_const(workspace, batch->buffer)->buf;
    const u64 total = buffer_total_bytes(buffer);
    const u64 count = target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        FilterTarget* target = target_at(batch, index);
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        const bool was_empty = target->start == target->end;
        u64 start = 0;
        u64 end = 0;
        if (was_empty) {
            start = pos_map_apply(map, target->start, ASSOC_BEFORE);
            end = start;
        } else {
            start = pos_map_apply(map, target->start, ASSOC_AFTER);
            end = pos_map_apply(map, target->end, ASSOC_BEFORE);
        }
        start = search_snap_cp(buffer, min_u64(start, total));
        end = search_snap_cp(buffer, min_u64(end, total));
        if (!was_empty && start >= end) {
            drop_target(batch, target);
            continue;
        }
        target->start = start;
        if (was_empty) {
            target->end = start;
        } else {
            target->end = end;
        }
    }
    return STATUS_OK;
}

/**
 * remaps pending filter target byte spans through a committed buffer change
 * set, dropping non-empty targets whose spans collapse.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer buffer identifier that received the changes.
 * @param changes committed change set to map across, must not be null.
 * @return success after remapping or skipping an unrelated batch.
 */
[[nodiscard]] ExecStatus filter_remap_changes(
    Workspace* workspace,
    BufferId buffer,
    const ChangeSet* changes
) {
    assert(workspace != nullptr);
    assert(changes != nullptr);

    const bool active_for_buffer =
        workspace->filter.phase != FILTER_IDLE && buffer_id_eq(workspace->filter.buffer, buffer);
    if (!active_for_buffer) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = changes,
        .undo = nullptr,
        .steps = nullptr,
        .step_count = 0,
    };
    return remap_with(workspace, &map);
}

/**
 * remaps pending filter target byte spans through a sequence of undo or redo
 * steps, dropping non-empty targets whose spans collapse.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer buffer identifier that received the undo steps.
 * @param steps undo steps applied to the buffer, must not be null when count is nonzero.
 * @param count number of entries in the steps array.
 * @return success after remapping or skipping an unrelated batch.
 */
[[nodiscard]] ExecStatus filter_remap_steps(
    Workspace* workspace,
    BufferId buffer,
    const UndoStep* steps,
    u64 count
) {
    assert(workspace != nullptr);
    assert(count == 0 || steps != nullptr);

    const bool active_for_buffer =
        workspace->filter.phase != FILTER_IDLE && buffer_id_eq(workspace->filter.buffer, buffer);
    if (!active_for_buffer) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = nullptr,
        .undo = buffer_undo_tree(ws_buffer_const(workspace, buffer)->buf),
        .steps = steps,
        .step_count = count,
    };
    return remap_with(workspace, &map);
}
