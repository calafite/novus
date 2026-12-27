/*
 * author: Walter Linhares
 * created: 2026-11-10
 * modified: 2026-12-27
 */
#include "editor/job.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/types.h"
#include "editor/search.h"
#include "editor/structural.h"
#include "editor/workspace.h"
#include "regex/regex.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

/**
 * builds a regex execution budget from the workspace byte cap and an optional
 * relative time budget.
 *
 * @param ws workspace providing the per-slice byte limit, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns relative budget in nanoseconds, or maximum unsigned value
 * for no deadline.
 * @return populated execution budget for one job slice.
 */
[[nodiscard]] static RegexBudget slice_budget(
    const Workspace* ws,
    uint64_t now_ns,
    uint64_t budget_ns
) {
    assert(ws != nullptr);

    uint64_t deadline = 0;
    if (budget_ns != UINT64_MAX) {
        deadline = budget_ns > UINT64_MAX - now_ns ? UINT64_MAX : now_ns + budget_ns;
    }
    return (RegexBudget){
        .max_bytes = max_u64(ws->job_step_bytes, 1U),
        .deadline_ns = deadline,
    };
}

/**
 * dispatches a position remap request to the active background job implementation.
 *
 * @param ws workspace owning the active job, must not be null.
 * @param map position mapping descriptor to apply, must not be null.
 * @return success on completion, or a job remap error.
 */
[[nodiscard]] static ExecStatus dispatch_remap(Workspace* ws, const PosMap* map) {
    assert(ws != nullptr);
    assert(map != nullptr);

    switch (ws->job.kind) {
    case JOB_NONE:
        return STATUS_OK;
    case JOB_SEARCH:
        return search_job_remap(ws, map);
    case JOB_STRUCTURAL:
        return structural_job_remap(ws, map);
    }
    return STATUS_OK;
}

/**
 * reports whether a resumable background job is currently active in the
 * workspace.
 *
 * @param ws workspace to inspect, must not be null.
 * @return true when a background job is running.
 */
[[nodiscard]] bool editor_has_jobs(const Workspace* ws) {
    assert(ws != nullptr);

    return ws->job.kind != JOB_NONE;
}

/**
 * advances the active resumable background job for one time-bounded and
 * byte-bounded slice.
 *
 * @param ws workspace owning the active job, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns slice time budget in nanoseconds, or maximum unsigned value
 * for no deadline.
 * @return success on slice completion or idle state, or a job execution error.
 */
[[nodiscard]] ExecStatus editor_run_jobs(Workspace* ws, uint64_t now_ns, uint64_t budget_ns) {
    assert(ws != nullptr);

    const RegexBudget budget = slice_budget(ws, now_ns, budget_ns);
    switch (ws->job.kind) {
    case JOB_NONE:
        return STATUS_OK;
    case JOB_SEARCH:
        return search_job_run(ws, budget);
    case JOB_STRUCTURAL:
        return structural_job_run(ws, budget);
    }
    return STATUS_OK;
}

/**
 * runs the initial slice of a newly started job using the workspace immediate
 * time budget.
 *
 * @param ws workspace owning the newly started job, must not be null.
 * @return success on completion, or a job execution error.
 */
[[nodiscard]] ExecStatus job_run_first_slice(Workspace* ws) {
    assert(ws != nullptr);

    const uint64_t budget_ns = ws->job_immediate_ns;
    const uint64_t now_ns = budget_ns == UINT64_MAX ? 0 : fs_monotonic_ns();
    return editor_run_jobs(ws, now_ns, budget_ns);
}

/**
 * cancels any active background job in the workspace and releases its state.
 *
 * @param ws workspace whose job should be cancelled, must not be null.
 */
void job_cancel(Workspace* ws) {
    assert(ws != nullptr);

    switch (ws->job.kind) {
    case JOB_NONE:
        return;
    case JOB_SEARCH:
        search_job_release(&ws->job.search);
        break;
    case JOB_STRUCTURAL:
        structural_job_release(&ws->job.structural);
        break;
    }
    ws->job.kind = JOB_NONE;
}

/**
 * cancels the active background job if it targets the given buffer.
 *
 * @param ws workspace to inspect, must not be null.
 * @param buffer buffer identifier being closed or invalidated.
 */
void job_cancel_buffer(Workspace* ws, BufferId buffer) {
    assert(ws != nullptr);

    if (ws->job.kind != JOB_NONE && buffer_id_eq(ws->job.buffer, buffer)) {
        job_cancel(ws);
    }
}

/**
 * cancels the active background job if it targets the given view.
 *
 * @param ws workspace to inspect, must not be null.
 * @param view view identifier being closed or invalidated.
 */
void job_cancel_view(Workspace* ws, ViewId view) {
    assert(ws != nullptr);

    if (ws->job.kind != JOB_NONE && view_id_eq(ws->job.view, view)) {
        job_cancel(ws);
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
[[nodiscard]] uint64_t pos_map_apply(const PosMap* map, uint64_t offset, PosAssoc assoc) {
    assert(map != nullptr);

    if (map->changes != nullptr) {
        return change_map_pos(map->changes, offset, assoc);
    }
    assert(map->undo != nullptr);
    assert(map->step_count == 0 || map->steps != nullptr);
    return undo_steps_map_pos(map->undo, map->steps, map->step_count, offset, assoc);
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

    for (uint64_t index = 0; index < map->step_count; index += 1U) {
        const UndoNode* node = undo_tree_get_const(map->undo, map->steps[index].node_id);
        const SelMapDir direction =
            map->steps[index].is_inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD;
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
 * @param ws workspace to inspect, must not be null.
 * @return completion percentage in the range zero to one hundred.
 */
[[nodiscard]] uint32_t job_progress_percent(const Workspace* ws) {
    assert(ws != nullptr);

    switch (ws->job.kind) {
    case JOB_NONE:
        return 0;
    case JOB_SEARCH:
        return search_job_progress_percent(ws);
    case JOB_STRUCTURAL:
        return structural_job_progress_percent(ws);
    }
    return 0;
}

/**
 * remaps any active job targeting the modified buffer through a committed
 * change set.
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
) {
    assert(ws != nullptr);
    assert(changes != nullptr);

    if (ws->job.kind == JOB_NONE || !buffer_id_eq(ws->job.buffer, buffer)) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = changes,
        .undo = nullptr,
        .steps = nullptr,
        .step_count = 0,
    };
    return dispatch_remap(ws, &map);
}

/**
 * remaps any active job targeting the modified buffer through a chain of undo
 * or redo steps.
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
) {
    assert(ws != nullptr);
    assert(count == 0 || steps != nullptr);

    if (ws->job.kind == JOB_NONE || !buffer_id_eq(ws->job.buffer, buffer)) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = nullptr,
        .undo = buffer_undo_tree(ws_buffer_const(ws, buffer)->buf),
        .steps = steps,
        .step_count = count,
    };
    return dispatch_remap(ws, &map);
}
