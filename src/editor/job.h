#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "selection/selection.h"

#include <stdint.h>

/*
 * Long-running operations are resumable step functions whose state lives in ws->job, never in
 * the frame arena. The host calls editor_run_jobs once per loop iteration while editor_has_jobs
 * holds; ws->job_step_bytes additionally caps the bytes one slice may scan. A job that finishes
 * within a slice applies its result inside that call. Starting an operation cancels the active
 * one.
 */
bool editor_has_jobs(const Workspace* ws);
[[nodiscard]] ExecStatus editor_run_jobs(Workspace* ws, uint64_t now_ns, uint64_t budget_ns);

void job_cancel(Workspace* ws);
void job_cancel_buffer(Workspace* ws, BufferId buffer);
void job_cancel_view(Workspace* ws, ViewId view);

/* A committed change set, or a chain of undo steps, as one position mapping. */
typedef struct {
    const ChangeSet* changes;
    const UndoTree* undo;
    const UndoStep* steps;
    uint64_t step_count;
} PosMap;

uint64_t pos_map_apply(const PosMap* map, uint64_t pos, PosAssoc assoc);

/* Maps a normalized selection set through the same changes with the semantics of sel_set_map. */
[[nodiscard]] ExecStatus pos_map_selections(const PosMap* map, SelectionSet* set);

/* Progress of the active job in whole percent, 0 when there is none. */
uint32_t job_progress_percent(const Workspace* ws);

/*
 * Every change set committed to a buffer must reach the jobs targeting it, so no position they
 * hold goes stale. A remapped job restarts its current step from the mapped start.
 */
[[nodiscard]] ExecStatus job_remap_changes(
    Workspace* ws,
    BufferId buffer,
    const ChangeSet* changes
);
[[nodiscard]] ExecStatus job_remap_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
);

/* Runs the first slice of a freshly started job with the immediate time budget. */
[[nodiscard]] ExecStatus job_run_first_slice(Workspace* ws);
