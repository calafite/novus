/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/change.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <stdint.h>

/**
 * opens a buffer undo edit group recording the focused view's current
 * selection set as the pre-edit state. every opened group must be closed by a
 * matching commit, and an empty edit group leaves no undo node.
 *
 * @param ed active edit context, must not be null and must not already have an
 * open edit group.
 * @return success when the group is open, or an encoding or buffer error.
 */
[[nodiscard]] ExecStatus ed_group_begin(EditCtx* ed);

/**
 * commits the active buffer undo edit group and records the focused view's
 * current selection set as the post-edit state.
 *
 * @param ed active edit context, must not be null and must have an open edit
 * group.
 * @return success on commit, or an encoding or buffer commit error.
 */
[[nodiscard]] ExecStatus ed_group_commit(EditCtx* ed);

/**
 * sweeps an edit specification across the focused view's selection set inside
 * an open undo group and updates layout caches, scroll anchor, goal columns,
 * and sibling views.
 *
 * @param ed active edit context, must not be null.
 * @param spec selection edit operation and landing policy.
 * @param texts array of replacement slices, required when text count is nonzero.
 * @param text_count number of slices in the replacement array.
 * @return success on completion, or a sweep or view remap error.
 */
[[nodiscard]] ExecStatus ed_sweep(
    EditCtx* ed,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
);

/**
 * sweeps an edit specification across a caller-supplied selection set inside an
 * open undo group, leaving the resulting change set in the workspace scratch
 * area for subsequent finalization.
 *
 * @param ed active edit context, must not be null and must have an open edit
 * group.
 * @param set selection set to sweep and update in place, must not be null.
 * @param spec selection edit operation and landing policy.
 * @param texts array of replacement slices, required when text count is nonzero.
 * @param text_count number of slices in the replacement array.
 * @return success on completion, or a sweep error.
 */
[[nodiscard]] ExecStatus ed_sweep_other(
    EditCtx* ed,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
);

/**
 * finalizes the workspace change set produced by an earlier sweep on an
 * auxiliary selection set, optionally mapping the focused view's selections
 * and always updating layout caches, scroll anchor, goal columns, and sibling
 * views.
 *
 * @param ed active edit context, must not be null.
 * @param map_sel true to map the focused view's selection set through the
 * recorded changes.
 * @param point_assoc association direction for collapsed cursor positions when
 * mapping selections.
 * @return success on completion, or a selection or view remap error.
 */
[[nodiscard]] ExecStatus ed_changes_finish(EditCtx* ed, bool map_sel, PosAssoc point_assoc);

/**
 * applies one or more undo or redo steps to the focused buffer, updating
 * selections, scroll anchor, layout caches, sibling views, and status messages.
 *
 * @param ed active edit context, must not be null and must not have an open
 * edit group.
 * @param redo true to redo forward changes, false to undo backward changes.
 * @param count number of history steps to apply.
 * @return success when all steps apply or history reaches either boundary, or
 * a buffer or remap error.
 */
[[nodiscard]] ExecStatus ed_history(EditCtx* ed, bool redo, uint32_t count);

/**
 * resets per-cursor preferred display columns to match the current selection
 * count.
 *
 * @param ed active edit context, must not be null.
 * @return success on resize, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ed_reset_goals(EditCtx* ed);

/**
 * exchanges the focused view's selection set with a caller-owned selection set
 * so the caller assumes ownership of the replaced set.
 *
 * @param ed active edit context, must not be null.
 * @param set selection set swapped with the view's active set, must not be null.
 */
void ed_swap_set(EditCtx* ed, SelectionSet** set);
