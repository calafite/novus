/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/types.h"
#include "workspace_internal.h"

#include <assert.h>

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static inline ExecStatus filter_ensure_buf(ByteBuffer** slot, Allocator allocator) {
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
[[nodiscard]] static inline FilterTarget* filter_target_at(FilterBatch* batch, u64 index) {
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
[[nodiscard]] static inline const FilterTarget* filter_target_const(
    const FilterBatch* batch,
    u64 index
) {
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
[[nodiscard]] static inline u64 filter_target_count(const FilterBatch* batch) {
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
[[nodiscard]] static inline bool filter_live_child(const FilterTarget* target) {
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
[[nodiscard]] static inline bool filter_outputs_done(const FilterTarget* target) {
    assert(target != nullptr);

    return process_stream_fd(target->proc, PROC_STDOUT) < 0
           && process_stream_fd(target->proc, PROC_STDERR) < 0;
}

/**
 * initializes a queued filter target for the given buffer byte span.
 *
 * @param target filter target storage to initialize, must not be null.
 * @param allocator allocator backing the target output page list.
 * @param start inclusive starting byte offset in the buffer.
 * @param end exclusive ending byte offset in the buffer.
 * @return execution status from creating the output page list.
 */
[[nodiscard]] ExecStatus filter_target_init(
    FilterTarget* target,
    Allocator allocator,
    u64 start,
    u64 end
);

/**
 * releases all targets, resets batch counters and state back to idle while
 * keeping reusable batch buffers, and notifies the formatter when a format
 * batch finishes.
 *
 * @param workspace active workspace, must not be null.
 */
void filter_reset_batch(Workspace* workspace);

/**
 * spawns child processes for queued targets up to the concurrency limit and
 * feeds initial input bytes, stopping cleanly when descriptor limits require
 * waiting for live children to finish.
 *
 * @param workspace active workspace, must not be null.
 * @return success on progress or handled failure, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus filter_start_queued(Workspace* workspace);

/**
 * reaps exited child processes whose stdout and stderr streams are closed,
 * cancelling the entire batch on the first non-zero or signaled exit.
 *
 * @param workspace active workspace, must not be null.
 * @param changed output flag set to true if any child exited, must not be null.
 * @return success after reaping available children.
 */
[[nodiscard]] ExecStatus filter_reap_done(Workspace* workspace, bool* changed);

/**
 * reports whether every target in the filter batch has reached a terminal
 * state and no live child processes remain.
 *
 * @param batch filter batch to inspect, must not be null.
 * @return true when all targets are done or dropped.
 */
[[nodiscard]] bool filter_all_settled(const FilterBatch* batch);

/**
 * drives state transitions on the active filter batch: reaping finished
 * processes, spawning queued processes, transitioning to ready when settled,
 * and applying edits when possible.
 *
 * @param workspace active workspace, must not be null.
 * @param changed output flag set to true if visible editor state changed, must not be null.
 * @return success on completion, or the first runtime error.
 */
[[nodiscard]] ExecStatus filter_advance(Workspace* workspace, bool* changed);
