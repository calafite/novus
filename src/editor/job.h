/*
 * author: Walter Linhares
 * created: 2026-11-10
 * modified: 2026-12-10
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "selection/selection.h"

#include <stdint.h>

/**
 * position mapping expressed either as a committed change set or a chain of
 * undo steps in an undo tree.
 */
typedef struct {
    const ChangeSet* changes;
    const UndoTree* undo;
    const UndoStep* steps;
    uint64_t step_count;
} PosMap;

/**
 * reports whether a resumable background job is currently active in the
 * workspace.
 *
 * @param ws workspace to inspect, must not be null.
 * @return true when a background job is running.
 */
[[nodiscard]] bool editor_has_jobs(const Workspace* ws);

/**
 * advances the active resumable background job for one time-bounded and
 * byte-bounded slice. job state persists in the workspace across slices, and
 * completing a job applies its result before returning.
 *
 * @param ws workspace owning the active job, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns slice time budget in nanoseconds, or maximum unsigned value
 * for no deadline.
 * @return success on slice completion or idle state, or a job execution error.
 */
[[nodiscard]] ExecStatus editor_run_jobs(Workspace* ws, uint64_t now_ns, uint64_t budget_ns);

/**
 * cancels any active background job in the workspace and releases its state.
 *
 * @param ws workspace whose job should be cancelled, must not be null.
 */
void job_cancel(Workspace* ws);

/**
 * cancels the active background job if it targets the given buffer.
 *
 * @param ws workspace to inspect, must not be null.
 * @param buffer buffer identifier being closed or invalidated.
 */
void job_cancel_buffer(Workspace* ws, BufferId buffer);

/**
 * cancels the active background job if it targets the given view.
 *
 * @param ws workspace to inspect, must not be null.
 * @param view view identifier being closed or invalidated.
 */
void job_cancel_view(Workspace* ws, ViewId view);

/**
 * maps a byte offset through either a direct change set or a sequence of undo
 * steps.
 *
 * @param map position mapping descriptor, must not be null.
 * @param offset byte offset before the mapped edits.
 * @param assoc bias direction when an insertion occurs exactly at the offset.
 * @return mapped byte offset after all edits in the descriptor.
 */
[[nodiscard]] uint64_t pos_map_apply(const PosMap* map, uint64_t offset, PosAssoc assoc);

/**
 * maps every selection in a normalized selection set through a change set or
 * undo step chain using before-association semantics.
 *
 * @param map position mapping descriptor, must not be null.
 * @param set normalized selection set to update in place, must not be null.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] ExecStatus pos_map_selections(const PosMap* map, SelectionSet* set);

/**
 * returns whole-percent completion of the active job, or zero when idle.
 *
 * @param ws workspace to inspect, must not be null.
 * @return completion percentage in the range zero to one hundred.
 */
[[nodiscard]] uint32_t job_progress_percent(const Workspace* ws);

/**
 * remaps any active job targeting the modified buffer through a committed
 * change set so held positions stay current and the current step restarts from
 * its mapped position.
 *
 * @param ws workspace owning the job, must not be null.
 * @param buffer identifier of the edited buffer.
 * @param changes committed change set to map through, must not be null.
 * @return success on completion or when no matching job is active, or a remap error.
 */
[[nodiscard]] ExecStatus job_remap_changes(
    Workspace* ws,
    BufferId buffer,
    const ChangeSet* changes
);

/**
 * remaps any active job targeting the modified buffer through a chain of undo
 * or redo steps so held positions stay current.
 *
 * @param ws workspace owning the job, must not be null.
 * @param buffer identifier of the edited buffer.
 * @param steps array of undo steps applied to the buffer, required when count
 * is nonzero.
 * @param count number of entries in the undo step array.
 * @return success on completion or when no matching job is active, or a remap error.
 */
[[nodiscard]] ExecStatus job_remap_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
);

/**
 * runs the initial slice of a newly started job using the workspace immediate
 * time budget.
 *
 * @param ws workspace owning the newly started job, must not be null.
 * @return success on completion, or a job execution error.
 */
[[nodiscard]] ExecStatus job_run_first_slice(Workspace* ws);
