/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2027-01-01
 */
#pragma once

#include "buffer/change.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "selection/edit.h"
#include "selection/selection.h"

/**
 * adjusts the landed selections of a batch against the edited text.
 */
typedef ExecStatus (*EdAdjustFn)(const Buffer* buffer, SelectionSet* set);

/**
 * edits of one command. the sweep runs over set, or over a copy of the view's selections when set
 * is null. the view then takes the swept selections, or with keeps_view its own selections mapped
 * through the changes with the given association. adjust may be null.
 */
typedef struct {
    SelectionSet* set;
    SelEditSpec spec;
    const ByteSlice* texts;
    u64 text_count;
    bool keeps_view;
    PosAssoc assoc;
    EdAdjustFn adjust;
} EdBatch;

/**
 * runs one editing command as a complete undo group like ed_batch_apply, but leaves reporting a
 * changed dirty state to the caller.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param batch edits to apply, must not be null; its set is consumed by the sweep when it
 * keeps the view.
 * @return success on commit, or an allocation, sweep, commit, or view remap error.
 */
[[nodiscard]] ExecStatus ed_batch_commit(EditCtx* context, const EdBatch* batch);

/**
 * runs one editing command as a complete undo group: sweeps the batch, commits it, and only then
 * moves the views. a batch that cannot be committed leaves the text, the selections, and the undo
 * history as they were. a commit that changes whether the buffer is dirty is reported to hooks,
 * which may close the buffer, so the context then moves to the view that has the focus.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param batch edits to apply, must not be null; its set is consumed by the sweep when it
 * keeps the view.
 * @return success on commit, or an allocation, sweep, commit, or view remap error.
 */
[[nodiscard]] ExecStatus ed_batch_apply(EditCtx* context, const EdBatch* batch);

/**
 * sweeps a batch into a new edit group and enters insert mode with the group left open. a batch
 * that cannot be applied leaves the text and the selections as they were, with no group open.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param batch edits to apply, must not be null; its set is consumed by the sweep when it
 * keeps the view.
 * @return success on completion, or an allocation, sweep, or view remap error.
 */
[[nodiscard]] ExecStatus ed_batch_open(EditCtx* context, const EdBatch* batch);

/**
 * reports a buffer whose unsaved state differs from before an edit. hooks may close the buffer, so
 * the context then moves to the view that has the focus.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param was_dirty unsaved state before the edit.
 */
void ed_report_dirty(EditCtx* context, bool was_dirty);

/**
 * updates the layout cache, scroll anchor, goal columns, and sibling views after changes whose
 * effect on the focused view's selections is already in place.
 *
 * @param context active edit context, must not be null.
 * @param changes forward changes applied to the buffer, must not be null.
 * @return success on completion, or the first goal column or view remap error.
 */
[[nodiscard]] ExecStatus ed_changes_settle(EditCtx* context, const ChangeSet* changes);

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
 * finishes a sweep over an auxiliary set by giving the focused view its new cursors. when the sweep
 * or the work on the cursors failed, the old cursors follow the edits that were made instead, so
 * they never point into the wrong text.
 *
 * @param context active edit context with an open edit group, must not be null.
 * @param cursors replacement cursors, exchanged with those of the view on success.
 * @param status outcome of the sweep and of computing the cursors.
 * @return the given failure, or a view remap error.
 */
[[nodiscard]] ExecStatus ed_sweep_land(EditCtx* context, SelectionSet** cursors, ExecStatus status);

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
