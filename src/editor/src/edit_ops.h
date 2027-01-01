/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/change.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "selection/edit.h"
#include "selection/selection.h"

/**
 * opens a buffer undo edit group recording the focused view's current
 * selection set as the pre-edit state. every opened group must be closed by a
 * matching commit, and an empty edit group leaves no undo node.
 *
 * @param context active edit context, must not be null and must not already have an
 * open edit group.
 * @return success when the group is open, or an encoding or buffer error.
 */
[[nodiscard]] ExecStatus ed_group_begin(EditCtx* context);

/**
 * commits the active buffer undo edit group and records the focused view's
 * current selection set as the post-edit state. a commit that changes whether the
 * buffer is dirty is reported to hooks, which may close the buffer, so the context
 * then moves to the view that has the focus.
 *
 * @param context active edit context, must not be null and must have an open edit
 * group.
 * @return success on commit, or an encoding or buffer commit error.
 */
[[nodiscard]] ExecStatus ed_group_commit(EditCtx* context);

/**
 * sweeps an edit specification across the focused view's selection set inside
 * an open undo group and updates layout caches, scroll anchor, goal columns,
 * and sibling views.
 *
 * @param context active edit context, must not be null.
 * @param spec selection edit operation and landing policy.
 * @param texts array of replacement slices, required when text count is nonzero.
 * @param text_count number of slices in the replacement array.
 * @return success on completion, or a sweep or view remap error.
 */
[[nodiscard]] ExecStatus ed_sweep(
    EditCtx* context,
    SelEditSpec spec,
    const ByteSlice* texts,
    u64 text_count
);

/**
 * sweeps an edit specification across a caller-supplied selection set inside an
 * open undo group, leaving the resulting change set in the workspace scratch
 * area for subsequent finalization.
 *
 * @param context active edit context, must not be null and must have an open edit
 * group.
 * @param set selection set to sweep and update in place, must not be null.
 * @param spec selection edit operation and landing policy.
 * @param texts array of replacement slices, required when text count is nonzero.
 * @param text_count number of slices in the replacement array.
 * @return success on completion, or a sweep error.
 */
[[nodiscard]] ExecStatus ed_sweep_other(
    EditCtx* context,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    u64 text_count
);

/**
 * finalizes the workspace change set produced by an earlier sweep on an
 * auxiliary selection set, optionally mapping the focused view's selections
 * and always updating layout caches, scroll anchor, goal columns, and sibling
 * views.
 *
 * @param context active edit context, must not be null.
 * @param map_sel true to map the focused view's selection set through the
 * recorded changes.
 * @param point_assoc association direction for collapsed cursor positions when
 * mapping selections.
 * @return success on completion, or a selection or view remap error.
 */
[[nodiscard]] ExecStatus ed_changes_finish(EditCtx* context, bool map_sel, PosAssoc point_assoc);

/**
 * applies one or more undo or redo steps to the focused buffer, updating
 * selections, scroll anchor, layout caches, sibling views, and status messages.
 *
 * a dirty event is emitted after the last step, once the view is restored, since observers may
 * edit the buffer or replace it.
 *
 * @param context active edit context, must not be null and must not have an open
 * edit group.
 * @param redo true to redo forward changes, false to undo backward changes.
 * @param count number of history steps to apply.
 * @return success when all steps apply or history reaches either boundary, or
 * a buffer or remap error.
 */
[[nodiscard]] ExecStatus ed_history(EditCtx* context, bool redo, u32 count);

/**
 * resets per-cursor preferred display columns to match the current selection
 * count.
 *
 * @param context active edit context, must not be null.
 * @return success on resize, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ed_reset_goals(EditCtx* context);

/**
 * exchanges the focused view's selection set with a caller-owned selection set
 * so the caller assumes ownership of the replaced set.
 *
 * @param context active edit context, must not be null.
 * @param set selection set swapped with the view's active set, must not be null.
 */
void ed_swap_set(EditCtx* context, SelectionSet** set);
