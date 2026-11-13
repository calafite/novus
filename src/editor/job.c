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

bool editor_has_jobs(const Workspace* ws) {
    assert(ws != nullptr);
    return ws->job.kind != JOB_NONE;
}

static RegexBudget slice_budget(const Workspace* ws, uint64_t now_ns, uint64_t budget_ns) {
    uint64_t deadline = 0;
    if (budget_ns != UINT64_MAX) {
        deadline = budget_ns > UINT64_MAX - now_ns ? UINT64_MAX : now_ns + budget_ns;
    }
    return (RegexBudget){
        .max_bytes = max_u64(ws->job_step_bytes, 1U),
        .deadline_ns = deadline,
    };
}

[[nodiscard]] ExecStatus editor_run_jobs(Workspace* ws, uint64_t now_ns, uint64_t budget_ns) {
    assert(ws != nullptr);
    RegexBudget budget = slice_budget(ws, now_ns, budget_ns);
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

[[nodiscard]] ExecStatus job_run_first_slice(Workspace* ws) {
    assert(ws != nullptr);
    uint64_t budget_ns = ws->job_immediate_ns;
    uint64_t now_ns = budget_ns == UINT64_MAX ? 0 : fs_monotonic_ns();
    return editor_run_jobs(ws, now_ns, budget_ns);
}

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

void job_cancel_buffer(Workspace* ws, BufferId buffer) {
    assert(ws != nullptr);
    if (ws->job.kind != JOB_NONE && buffer_id_eq(ws->job.buffer, buffer)) {
        job_cancel(ws);
    }
}

void job_cancel_view(Workspace* ws, ViewId view) {
    assert(ws != nullptr);
    if (ws->job.kind != JOB_NONE && view_id_eq(ws->job.view, view)) {
        job_cancel(ws);
    }
}

uint64_t pos_map_apply(const PosMap* map, uint64_t pos, PosAssoc assoc) {
    assert(map != nullptr);
    if (map->changes != nullptr) {
        return change_map_pos(map->changes, pos, assoc);
    }
    return undo_steps_map_pos(map->undo, map->steps, map->step_count, pos, assoc);
}

[[nodiscard]] ExecStatus pos_map_selections(const PosMap* map, SelectionSet* set) {
    assert(map != nullptr);
    assert(set != nullptr);
    if (map->changes != nullptr) {
        return sel_set_map(set, map->changes, SEL_MAP_FORWARD, ASSOC_BEFORE);
    }
    for (uint64_t i = 0; i < map->step_count; i += 1U) {
        const UndoNode* node = undo_tree_get_const(map->undo, map->steps[i].node_id);
        SelMapDir dir = map->steps[i].is_inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD;
        ExecStatus st = sel_set_map(set, &node->changes, dir, ASSOC_BEFORE);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

uint32_t job_progress_percent(const Workspace* ws) {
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

[[nodiscard]] ExecStatus job_remap_changes(
    Workspace* ws,
    BufferId buffer,
    const ChangeSet* changes
) {
    assert(ws != nullptr);
    if (ws->job.kind == JOB_NONE || !buffer_id_eq(ws->job.buffer, buffer)) {
        return STATUS_OK;
    }
    PosMap map = { .changes = changes, .undo = nullptr, .steps = nullptr, .step_count = 0 };
    switch (ws->job.kind) {
    case JOB_NONE:
        return STATUS_OK;
    case JOB_SEARCH:
        return search_job_remap(ws, &map);
    case JOB_STRUCTURAL:
        return structural_job_remap(ws, &map);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus job_remap_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
) {
    assert(ws != nullptr);
    if (ws->job.kind == JOB_NONE || !buffer_id_eq(ws->job.buffer, buffer)) {
        return STATUS_OK;
    }
    PosMap map = {
        .changes = nullptr,
        .undo = &ws_buffer_const(ws, buffer)->buf.undo,
        .steps = steps,
        .step_count = count,
    };
    switch (ws->job.kind) {
    case JOB_NONE:
        return STATUS_OK;
    case JOB_SEARCH:
        return search_job_remap(ws, &map);
    case JOB_STRUCTURAL:
        return structural_job_remap(ws, &map);
    }
    return STATUS_OK;
}
