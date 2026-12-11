/*
 * author: Walter Linhares
 * created: 2026-11-19
 * modified: 2026-12-10
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

constexpr uint32_t FILTER_JOBS_MAX = 128;
constexpr uint32_t FILTER_STDERR_CAP = 4096;
constexpr uint64_t FILTER_OUTPUT_CAP = 512ULL * 1024ULL * 1024ULL;
constexpr int32_t FILTER_REAP_POLL_MS = 5;

static_assert(3U * FILTER_JOBS_MAX <= PROC_POLL_MAX - 2U);

/**
 * opens a shell filter prompt for piping, inserting, or appending command
 * output across the focused view's selections, unless a filter batch is
 * already active.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter prompt variant determining the edit mode.
 * @return success on completion, or a prompt open error.
 */
[[nodiscard]] ExecStatus filter_prompt_open(Workspace* workspace, PromptKind kind);

/**
 * starts a filter batch from the active prompt text and closes the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @return success on batch start or message report, or an allocation error.
 */
[[nodiscard]] ExecStatus filter_prompt_confirm(Workspace* workspace);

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
[[nodiscard]] ExecStatus filter_start(Workspace* workspace, FilterKind kind, ByteSlice command);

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
);

/**
 * signals, reaps, and discards every child process and buffer owned by the
 * active filter batch.
 *
 * @param workspace active workspace, must not be null.
 */
void filter_cancel(Workspace* workspace);

/**
 * cancels the active filter batch if it targets the given buffer.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer buffer identifier being closed or reset.
 */
void filter_cancel_buffer(Workspace* workspace, BufferId buffer);

/**
 * clears the stored issuing view reference on the active filter batch when
 * that view closes.
 *
 * @param workspace active workspace, must not be null.
 * @param view view identifier being closed.
 */
void filter_view_gone(Workspace* workspace, ViewId view);

/**
 * cancels any active filter batch and releases persistent batch storage.
 *
 * @param workspace active workspace, must not be null.
 */
void filter_destroy(Workspace* workspace);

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
);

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
    uint64_t count
);

/**
 * reports the count of settled targets and total targets in the active filter
 * batch for status line display.
 *
 * @param workspace active workspace, must not be null.
 * @param out_done output count of finished and dropped targets, must not be null.
 * @param out_total output total target count in the batch, must not be null.
 */
void filter_progress(const Workspace* workspace, uint64_t* out_done, uint64_t* out_total);

/**
 * reports whether an asynchronous filter batch is currently active or waiting
 * to apply its results.
 *
 * @param workspace active workspace, must not be null.
 * @return true when the filter batch is not idle.
 */
[[nodiscard]] bool editor_has_filter(const Workspace* workspace);

/**
 * populates poll descriptors for active filter child streams up to the given
 * capacity, tagging each entry with its target index and stream kind.
 *
 * @param workspace active workspace, must not be null.
 * @param out destination poll entry array, must not be null when capacity is nonzero.
 * @param cap maximum number of entries to write.
 * @return number of poll descriptors written.
 */
[[nodiscard]] uint32_t editor_poll_fds(const Workspace* workspace, PollEntry* out, uint32_t cap);

/**
 * returns the maximum poll sleep timeout in milliseconds required by the
 * active filter batch.
 *
 * @param workspace active workspace, must not be null.
 * @return timeout in milliseconds, zero when ready to apply, or negative one.
 */
[[nodiscard]] int32_t editor_poll_timeout_ms(const Workspace* workspace);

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
    uint32_t count,
    bool* out_changed
);
