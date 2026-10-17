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
[[nodiscard]] ExecStatus ed_group_begin(Editor* ed);
[[nodiscard]] ExecStatus ed_group_commit(Editor* ed);

/* Sweeps ed->sel inside the open group and remaps layout, scroll anchor and goal columns. */
[[nodiscard]] ExecStatus ed_sweep(
    Editor* ed,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
);

/*
 * Sweeps another set inside the open group, leaving the sweep's change set in ed->changes.
 * ed_changes_finish then optionally maps ed->sel through it and remaps layout, scroll anchor
 * and goal columns.
 */
[[nodiscard]] ExecStatus ed_sweep_other(
    Editor* ed,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
);
[[nodiscard]] ExecStatus ed_changes_finish(Editor* ed, bool map_sel, PosAssoc point_assoc);

/*
 * Undo or redo count times, restoring the selection set stored in the traversed node. Reports
 * through the status message when there is nothing left to undo or redo.
 */
[[nodiscard]] ExecStatus ed_history(Editor* ed, bool redo, uint32_t count);

[[nodiscard]] ExecStatus ed_reset_goals(Editor* ed);

/* Swaps ed->sel with set; the caller owns (and destroys) what ends up in set. */
void ed_swap_set(Editor* ed, SelectionSet* set);
