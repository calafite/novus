/*
 * author: Walter Linhares
 * created: 2026-11-10
 * modified: 2027-01-01
 */
#include "job.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/fs.h"
#include "core/types.h"
#include "grep.h"
#include "search.h"
#include "structural.h"
#include "workspace_internal.h"
#include "regex/regex.h"
#include "selection/selection.h"

#include <assert.h>

/**
 * builds a regex execution budget from the workspace byte cap and an optional
 * relative time budget.
 *
 * @param workspace workspace providing the per-slice byte limit, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns relative budget in nanoseconds, or maximum unsigned value
 * for no deadline.
 * @return populated execution budget for one job slice.
 */
[[nodiscard]] static RegexBudget slice_budget(
    const Workspace* workspace,
    u64 now_ns,
    u64 budget_ns
) {
    assert(workspace != nullptr);

    u64 deadline = 0;
    if (budget_ns != UINT64_MAX) {
        if (budget_ns > UINT64_MAX - now_ns) {
            deadline = UINT64_MAX;
        } else {
            deadline = now_ns + budget_ns;
        }
    }
    return (RegexBudget){
        .max_bytes = max_u64(workspace->timing.job_step_bytes, 1U),
        .deadline_ns = deadline,
    };
}

/**
 * dispatches a position remap request to the active background job implementation.
 *
 * @param workspace workspace owning the active job, must not be null.
 * @param map position mapping descriptor to apply, must not be null.
 * @return success on completion, or a job remap error.
 */
[[nodiscard]] static ExecStatus dispatch_remap(Workspace* workspace, const PosMap* map) {
    assert(workspace != nullptr);
    assert(map != nullptr);

    switch (workspace->job.kind) {
    case JOB_NONE:
        return STATUS_OK;
    case JOB_SEARCH:
        return search_job_remap(workspace, map);
    case JOB_STRUCTURAL:
        return structural_job_remap(workspace, map);
    }
    return STATUS_OK;
}

/**
 * reports whether a resumable background job is currently active in the
 * workspace.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true when a background job is running.
 */
[[nodiscard]] bool editor_has_jobs(const Workspace* workspace) {
    assert(workspace != nullptr);

    if (workspace->job.kind != JOB_NONE) {
        return true;
    }
    return grep_is_active(workspace);
}

/**
 * advances the active resumable background job for one time-bounded and
 * byte-bounded slice.
 *
 * @param workspace workspace owning the active job, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns slice time budget in nanoseconds, or maximum unsigned value
 * for no deadline.
 * @return success on slice completion or idle state, or a job execution error, which also
 * cancels the job.
 */
[[nodiscard]] ExecStatus editor_run_jobs(Workspace* workspace, u64 now_ns, u64 budget_ns) {
    assert(workspace != nullptr);

    if (grep_is_active(workspace)) {
        TRY(grep_step(workspace, now_ns, budget_ns));
    }
    const RegexBudget budget = slice_budget(workspace, now_ns, budget_ns);
    ExecStatus status = STATUS_OK;
    switch (workspace->job.kind) {
    case JOB_NONE:
        return STATUS_OK;
    case JOB_SEARCH:
        status = search_job_run(workspace, budget);
        break;
    case JOB_STRUCTURAL:
        status = structural_job_run(workspace, budget);
        break;
    }
    if (status != STATUS_OK) {
        job_cancel(workspace);
    }
    return status;
}

/**
 * runs the initial slice of a newly started job using the workspace immediate
 * time budget.
 *
 * @param workspace workspace owning the newly started job, must not be null.
 * @return success on completion, or a job execution error.
 */
[[nodiscard]] ExecStatus job_first_slice(Workspace* workspace) {
    assert(workspace != nullptr);

    const u64 budget_ns = workspace->timing.job_immediate_ns;
    u64 now_ns = 0;
    if (budget_ns != UINT64_MAX) {
        now_ns = fs_monotonic_ns();
    }
    return editor_run_jobs(workspace, now_ns, budget_ns);
}

/**
 * cancels any active background job in the workspace and releases its state.
 *
 * @param workspace workspace whose job should be cancelled, must not be null.
 */
void job_cancel(Workspace* workspace) {
    assert(workspace != nullptr);

    switch (workspace->job.kind) {
    case JOB_NONE:
        return;
    case JOB_SEARCH:
        search_job_release(&workspace->job.search);
        break;
    case JOB_STRUCTURAL:
        structural_job_release(&workspace->job.structural);
        break;
    }
    workspace->job.kind = JOB_NONE;
}

/**
 * cancels the active background job if it targets the given buffer.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param buffer buffer identifier being closed or invalidated.
 */
void job_cancel_buffer(Workspace* workspace, BufferId buffer) {
    assert(workspace != nullptr);

    if (workspace->job.kind != JOB_NONE && buffer_id_eq(workspace->job.buffer, buffer)) {
        job_cancel(workspace);
    }
}

/**
 * cancels the active background job if it targets the given view.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param view view identifier being closed or invalidated.
 */
void job_cancel_view(Workspace* workspace, ViewId view) {
    assert(workspace != nullptr);

    if (workspace->job.kind != JOB_NONE && view_id_eq(workspace->job.view, view)) {
        job_cancel(workspace);
    }
}

/**
 * maps a byte offset through either a direct change set or a sequence of undo
 * steps.
 *
 * @param map position mapping descriptor, must not be null.
 * @param offset byte offset before the mapped edits.
 * @param assoc bias direction when an insertion occurs exactly at the offset.
 * @return mapped byte offset after all edits in the descriptor.
 */
[[nodiscard]] u64 pos_map_apply(const PosMap* map, u64 offset, PosAssoc assoc) {
    assert(map != nullptr);

    if (map->changes != nullptr) {
        return change_map_pos(map->changes, offset, assoc);
    }
    assert(map->undo != nullptr);
    assert(map->step_count == 0 || map->steps != nullptr);
    UndoStepSlice step_slice = { .items = map->steps, .count = map->step_count };
    return undo_steps_map_pos(map->undo, step_slice, offset, assoc);
}

/**
 * maps every selection in a normalized selection set through a change set or
 * undo step chain.
 *
 * @param map position mapping descriptor, must not be null.
 * @param set normalized selection set to update in place, must not be null.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] ExecStatus pos_map_selections(const PosMap* map, SelectionSet* set) {
    assert(map != nullptr);
    assert(set != nullptr);

    if (map->changes != nullptr) {
        return sel_set_map(set, map->changes, SEL_MAP_FORWARD, ASSOC_BEFORE);
    }
    assert(map->undo != nullptr);
    assert(map->step_count == 0 || map->steps != nullptr);

    for (u64 index = 0; index < map->step_count; index += 1U) {
        const UndoNode* node = undo_tree_get_const(map->undo, map->steps[index].node_id);
        SelMapDir direction = SEL_MAP_FORWARD;
        if (map->steps[index].is_inverse) {
            direction = SEL_MAP_INVERSE;
        }
        const ExecStatus status =
            sel_set_map(set, undo_node_changes(node), direction, ASSOC_BEFORE);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * returns whole-percent completion of the active job, or zero when idle.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return completion percentage in the range zero to one hundred.
 */
[[nodiscard]] u32 job_progress_percent(const Workspace* workspace) {
    assert(workspace != nullptr);

    switch (workspace->job.kind) {
    case JOB_NONE:
        return 0;
    case JOB_SEARCH:
        return search_job_progress(workspace);
    case JOB_STRUCTURAL:
        return structural_job_progress(workspace);
    }
    return 0;
}

/**
 * remaps any active job targeting the modified buffer through a committed
 * change set.
 *
 * @param workspace workspace owning the job, must not be null.
 * @param buffer identifier of the edited buffer.
 * @param changes committed change set to map through, must not be null.
 * @return success on completion or when no matching job is active, or a remap error.
 */
[[nodiscard]] ExecStatus job_remap_changes(
    Workspace* workspace,
    BufferId buffer,
    const ChangeSet* changes
) {
    assert(workspace != nullptr);
    assert(changes != nullptr);

    if (workspace->job.kind == JOB_NONE || !buffer_id_eq(workspace->job.buffer, buffer)) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = changes,
        .undo = nullptr,
        .steps = nullptr,
        .step_count = 0,
    };
    return dispatch_remap(workspace, &map);
}

/**
 * remaps any active job targeting the modified buffer through a chain of undo
 * or redo steps.
 *
 * @param workspace workspace owning the job, must not be null.
 * @param buffer identifier of the edited buffer.
 * @param steps array of undo steps applied to the buffer, required when count
 * is nonzero.
 * @param count number of entries in the undo step array.
 * @return success on completion or when no matching job is active, or a remap error.
 */
[[nodiscard]] ExecStatus job_remap_steps(
    Workspace* workspace,
    BufferId buffer,
    const UndoStep* steps,
    u64 count
) {
    assert(workspace != nullptr);
    assert(count == 0 || steps != nullptr);

    if (workspace->job.kind == JOB_NONE || !buffer_id_eq(workspace->job.buffer, buffer)) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = nullptr,
        .undo = buffer_undo_tree(ws_buffer_const(workspace, buffer)->buf),
        .steps = steps,
        .step_count = count,
    };
    return dispatch_remap(workspace, &map);
}
