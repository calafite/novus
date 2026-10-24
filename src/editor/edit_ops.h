#pragma once

#include "buffer/change.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <stdint.h>

/*
 * Opens a buffer edit group whose pre selection blob is the current set. Every group that was
 * opened must be committed with ed_group_commit, which stores the current set as the post blob.
 * A group that changed no bytes leaves no undo node behind.
 */
[[nodiscard]] ExecStatus ed_group_begin(EditCtx* ed);
[[nodiscard]] ExecStatus ed_group_commit(EditCtx* ed);

/* Sweeps ed->view->sel inside the open group and remaps layout, scroll anchor and goal columns. */
[[nodiscard]] ExecStatus ed_sweep(
    EditCtx* ed,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
);

/*
 * Sweeps another set inside the open group, leaving the sweep's change set in ed->ws->changes.
 * ed_changes_finish then optionally maps ed->view->sel through it and remaps layout, scroll anchor
 * and goal columns.
 */
[[nodiscard]] ExecStatus ed_sweep_other(
    EditCtx* ed,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
);
[[nodiscard]] ExecStatus ed_changes_finish(EditCtx* ed, bool map_sel, PosAssoc point_assoc);

/*
 * Undo or redo count times, restoring the selection set stored in the traversed node. Reports
 * through the status message when there is nothing left to undo or redo.
 */
[[nodiscard]] ExecStatus ed_history(EditCtx* ed, bool redo, uint32_t count);

[[nodiscard]] ExecStatus ed_reset_goals(EditCtx* ed);

/* Swaps ed->view->sel with set; the caller owns (and destroys) what ends up in set. */
void ed_swap_set(EditCtx* ed, SelectionSet* set);
