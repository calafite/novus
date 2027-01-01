/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2027-01-01
 */
#include "edit_ops.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "workspace_internal.h"
#include "ws_bus.h"
#include "selection/edit.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/layout.h"

#include <assert.h>

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * encodes a selection set into the workspace scratch buffer.
 *
 * @param context active edit context, must not be null.
 * @param set selection set to encode, must not be null.
 * @param out_blob destination slice borrowing the scratch buffer, must not be null.
 * @return success on encode, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus encode_set(
    EditCtx* context,
    const SelectionSet* set,
    ByteSlice* out_blob
) {
    assert(context != nullptr);
    assert(set != nullptr);
    assert(out_blob != nullptr);

    TRY(ensure_buf(&context->ws->scratch_buf, context->ws->allocator));
    byte_buffer_clear(context->ws->scratch_buf);
    TRY(sel_set_encode(set, context->ws->scratch_buf));
    *out_blob = byte_buffer_slice(context->ws->scratch_buf);
    return STATUS_OK;
}

/**
 * maps the focused view's selection set sequentially through an array of undo
 * or redo steps.
 *
 * @param context active edit context, must not be null.
 * @param steps array of undo steps applied to the buffer, required when count
 * is nonzero.
 * @param count number of entries in the undo step array.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus map_through_steps(
    EditCtx* context,
    const UndoStep* steps,
    u64 count
) {
    assert(context != nullptr);
    assert(count == 0 || steps != nullptr);

    for (u64 index = 0; index < count; index += 1U) {
        const UndoNode* node =
            undo_tree_get_const(buffer_undo_tree(context->buf), steps[index].node_id);
        SelMapDir direction = SEL_MAP_FORWARD;
        if (steps[index].is_inverse) {
            direction = SEL_MAP_INVERSE;
        }
        const ExecStatus status =
            sel_set_map(context->view->sel, undo_node_changes(node), direction, ASSOC_BEFORE);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * restores the saved selection snapshot from the final step of an undo or redo
 * transition when a valid non-empty snapshot is present.
 *
 * @param context active edit context, must not be null.
 * @param last final step in the applied history transition, must not be null.
 * @return success on restore or when no snapshot applies, or a selection clamp error.
 */
[[nodiscard]] static ExecStatus restore_step_selection(EditCtx* context, const UndoStep* last) {
    assert(context != nullptr);
    assert(last != nullptr);

    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(context->buf), last->node_id);
    ByteSlice blob = undo_node_post_selection(node);
    if (last->is_inverse) {
        blob = undo_node_pre_selection(node);
    }
    SelectionSet* restored = nullptr;
    ExecStatus status = sel_set_create(context->ws->allocator, &restored);
    if (status != STATUS_OK) {
        return status;
    }
    const bool decoded = sel_set_decode(restored, blob) == STATUS_OK && sel_set_count(restored) > 0;
    if (decoded) {
        status = sel_set_clamp(restored, buffer_total_bytes(context->buf));
        if (status == STATUS_OK) {
            ed_swap_set(context, &restored);
        }
    }
    sel_set_destroy(restored);
    return status;
}

/**
 * propagates a completed undo or redo transition to the focused view's
 * selections, scroll anchor, layout cache, sibling views, and goal columns.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or a selection or view remap error.
 */
[[nodiscard]] static ExecStatus restore_after_step(EditCtx* context) {
    assert(context != nullptr);

    const UndoStep* steps = reinterpret_cast(
        const UndoStep*, byte_buffer_data(session_undo_steps(context->ws->session))
    );
    const u64 count = byte_buffer_length(session_undo_steps(context->ws->session))
                      / static_cast(u64, sizeof(UndoStep));
    ExecStatus status = map_through_steps(context, steps, count);
    if (status != STATUS_OK) {
        return status;
    }

    UndoStepSlice step_slice = { .items = steps, .count = count };
    context->view->anchor.top_line_byte = undo_steps_map_pos(
        buffer_undo_tree(context->buf), step_slice, context->view->anchor.top_line_byte,
        ASSOC_BEFORE
    );
    layout_cache_invalidate_all(context->view->cache);

    status = ws_remap_steps(context->ws, context->view->buffer, context->view_id, steps, count);
    if (status != STATUS_OK) {
        return status;
    }
    if (count > 0) {
        status = restore_step_selection(context, &steps[count - 1U]);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return ed_reset_goals(context);
}

/**
 * resets per-cursor preferred display columns to match the current selection
 * count.
 *
 * @param context active edit context, must not be null.
 * @return success on resize, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ed_reset_goals(EditCtx* context) {
    assert(context != nullptr);

    return goal_cols_reset(&context->view->goals, sel_set_count(context->view->sel));
}

/**
 * opens a buffer undo edit group recording the focused view's current
 * selection set as the pre-edit state.
 *
 * @param context active edit context, must not be null and must not already have an
 * open edit group.
 * @return success when the group is open, or an encoding or buffer error.
 */
[[nodiscard]] ExecStatus ed_group_begin(EditCtx* context) {
    assert(context != nullptr);
    assert(!context->slot->group_open);

    ByteSlice encoded = { 0 };
    ExecStatus status = encode_set(context, context->view->sel, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    const bool was_dirty = ws_buffer_dirty(context->ws, context->view->buffer);
    status = buffer_begin_edit(context->buf, encoded);
    if (status == STATUS_OK) {
        context->slot->group_dirty = was_dirty;
        context->slot->group_open = true;
    }
    return status;
}

/**
 * reports a buffer whose unsaved state differs from before an edit. hooks may close the buffer, so
 * the context then moves to the view that has the focus.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param was_dirty unsaved state before the edit.
 */
void ed_report_dirty(EditCtx* context, bool was_dirty) {
    assert(context != nullptr);

    if (ws_buffer_dirty(context->ws, context->view->buffer) == was_dirty) {
        return;
    }
    WsEvent dirty_evt = {
        .kind = WS_EVT_DIRTY_CHANGED,
        .buffer = context->view->buffer,
        .view = context->view_id,
        .path = slice_empty(),
    };
    ws_bus_emit(context->ws->bus, &dirty_evt);
    *context = editor_focus(context->ws);
}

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
[[nodiscard]] ExecStatus ed_group_commit(EditCtx* context) {
    assert(context != nullptr);
    assert(context->slot->group_open);

    ByteSlice encoded = { 0 };
    ExecStatus status = encode_set(context, context->view->sel, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = buffer_commit_edit(context->buf, encoded, nullptr);
    if (status == STATUS_OK) {
        context->slot->group_open = false;
        ed_report_dirty(context, context->slot->group_dirty);
    }
    return status;
}

/**
 * sweeps an edit specification across a caller-supplied selection set inside an
 * open undo group.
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
) {
    assert(context != nullptr);
    assert(set != nullptr);
    assert(context->slot->group_open);
    assert(text_count == 0 || texts != nullptr);

    return sel_edit_sweep(
        context->buf, set, spec, (SelEditTexts){ texts, text_count },
        session_changes(context->ws->session)
    );
}

/**
 * updates the layout cache, scroll anchor, goal columns, and sibling views after changes whose
 * effect on the focused view's selections is already in place.
 *
 * @param context active edit context, must not be null.
 * @param changes forward changes applied to the buffer, must not be null.
 * @return success on completion, or the first goal column or view remap error.
 */
[[nodiscard]] ExecStatus ed_changes_settle(EditCtx* context, const ChangeSet* changes) {
    assert(context != nullptr);
    assert(changes != nullptr);

    layout_cache_on_changes(context->view->cache, context->buf, changes);
    context->view->anchor.top_line_byte =
        change_map_pos(changes, context->view->anchor.top_line_byte, ASSOC_BEFORE);
    const ExecStatus goals = ed_reset_goals(context);
    TRY(ws_remap_views(context->ws, context->view->buffer, context->view_id, changes));
    return goals;
}

/**
 * finalizes the workspace change set produced by an earlier sweep on an
 * auxiliary selection set.
 *
 * @param context active edit context, must not be null.
 * @param map_sel true to map the focused view's selection set through the
 * recorded changes.
 * @param point_assoc association direction for collapsed cursor positions when
 * mapping selections.
 * @return success on completion, or a selection or view remap error.
 */
[[nodiscard]] ExecStatus ed_changes_finish(EditCtx* context, bool map_sel, PosAssoc point_assoc) {
    assert(context != nullptr);

    const ChangeSet* changes = session_changes(context->ws->session);
    if (map_sel) {
        TRY(sel_set_map(context->view->sel, changes, SEL_MAP_FORWARD, point_assoc));
    }
    return ed_changes_settle(context, changes);
}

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
[[nodiscard]] ExecStatus ed_sweep_land(
    EditCtx* context,
    SelectionSet** cursors,
    ExecStatus status
) {
    assert(context != nullptr);
    assert(cursors != nullptr);

    const bool landed = status == STATUS_OK;
    if (landed) {
        ed_swap_set(context, cursors);
    }
    const ExecStatus finished = ed_changes_finish(context, !landed, ASSOC_AFTER);
    if (!landed) {
        return status;
    }
    return finished;
}

/**
 * sweeps an edit specification across the focused view's selection set inside
 * an open undo group and finalizes view and layout state.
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
) {
    assert(context != nullptr);

    const ExecStatus status = ed_sweep_other(context, context->view->sel, spec, texts, text_count);
    const ExecStatus finished = ed_changes_finish(context, false, ASSOC_AFTER);
    if (status != STATUS_OK) {
        return status;
    }
    return finished;
}

/**
 * sweeps a batch inside an open buffer transaction and computes the selections it lands on.
 *
 * @param context active edit context, must not be null.
 * @param batch edits to apply, must not be null.
 * @param landed copy of the selections the view takes afterwards, updated in place.
 * @return success on completion, or a sweep, mapping, or adjustment error.
 */
[[nodiscard]] static ExecStatus sweep_landed(
    EditCtx* context,
    const EdBatch* batch,
    SelectionSet* landed
) {
    ChangeSet* changes = session_changes(context->ws->session);
    SelectionSet* swept = landed;
    if (batch->keeps_view) {
        swept = batch->set;
    }
    const SelEditTexts texts = { batch->texts, batch->text_count };
    TRY(sel_edit_sweep(context->buf, swept, batch->spec, texts, changes));
    if (batch->keeps_view) {
        TRY(sel_set_map(landed, changes, SEL_MAP_FORWARD, batch->assoc));
    }
    if (batch->adjust != nullptr) {
        return batch->adjust(context->buf, landed);
    }
    return STATUS_OK;
}

/**
 * opens a buffer transaction and sweeps a batch into it without touching the view. nothing stays
 * open or allocated on failure.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param batch edits to apply, must not be null.
 * @param out_group destination transaction, must not be null.
 * @param out_landed destination for the caller-owned landed selections, must not be null.
 * @return success when the transaction is open, or an allocation or sweep error.
 */
[[nodiscard]] static ExecStatus sweep_batch(
    EditCtx* context,
    const EdBatch* batch,
    BufferEdit* out_group,
    SelectionSet** out_landed
) {
    assert(!context->slot->group_open);
    assert(!batch->keeps_view || batch->set != nullptr);

    const SelectionSet* source = context->view->sel;
    if (!batch->keeps_view && batch->set != nullptr) {
        source = batch->set;
    }
    SelectionSet* landed = nullptr;
    TRY(sel_set_clone(context->ws->allocator, source, &landed));
    ByteSlice encoded = { 0 };
    ExecStatus status = encode_set(context, context->view->sel, &encoded);
    if (status == STATUS_OK) {
        status = buffer_edit_begin(context->buf, encoded, out_group);
    }
    if (status == STATUS_OK) {
        status = sweep_landed(context, batch, landed);
    }
    if (status != STATUS_OK) {
        buffer_edit_abort(out_group);
        sel_set_destroy(landed);
        return status;
    }
    *out_landed = landed;
    return STATUS_OK;
}

/**
 * installs the landed selections of a batch and updates everything that follows the text.
 *
 * @param context active edit context, must not be null.
 * @param landed selections for the view, released or exchanged by this call.
 * @return success on completion, or a view remap error.
 */
[[nodiscard]] static ExecStatus install_landed(EditCtx* context, SelectionSet* landed) {
    ed_swap_set(context, &landed);
    sel_set_destroy(landed);
    return ed_changes_settle(context, session_changes(context->ws->session));
}

/**
 * runs one editing command as a complete undo group like ed_batch_apply, but leaves reporting a
 * changed dirty state to the caller.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param batch edits to apply, must not be null; its set is consumed by the sweep when it
 * keeps the view.
 * @return success on commit, or an allocation, sweep, commit, or view remap error.
 */
[[nodiscard]] ExecStatus ed_batch_commit(EditCtx* context, const EdBatch* batch) {
    assert(context != nullptr);
    assert(batch != nullptr);

    BufferEdit group = { 0 };
    SelectionSet* landed = nullptr;
    TRY(sweep_batch(context, batch, &group, &landed));
    ByteSlice encoded = { 0 };
    ExecStatus status = encode_set(context, landed, &encoded);
    if (status == STATUS_OK) {
        status = buffer_edit_commit(&group, encoded, nullptr);
    }
    if (status != STATUS_OK) {
        buffer_edit_abort(&group);
        sel_set_destroy(landed);
        return status;
    }
    return install_landed(context, landed);
}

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
[[nodiscard]] ExecStatus ed_batch_apply(EditCtx* context, const EdBatch* batch) {
    assert(context != nullptr);
    assert(batch != nullptr);

    const bool was_dirty = ws_buffer_dirty(context->ws, context->view->buffer);
    const ExecStatus status = ed_batch_commit(context, batch);
    ed_report_dirty(context, was_dirty);
    return status;
}

/**
 * sweeps a batch into a new edit group and enters insert mode with the group left open. a batch
 * that cannot be applied leaves the text and the selections as they were, with no group open.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param batch edits to apply, must not be null; its set is consumed by the sweep when it
 * keeps the view.
 * @return success on completion, or an allocation, sweep, or view remap error.
 */
[[nodiscard]] ExecStatus ed_batch_open(EditCtx* context, const EdBatch* batch) {
    assert(context != nullptr);
    assert(batch != nullptr);

    const bool was_dirty = ws_buffer_dirty(context->ws, context->view->buffer);
    BufferEdit group = { 0 };
    SelectionSet* landed = nullptr;
    TRY(sweep_batch(context, batch, &group, &landed));
    context->slot->group_dirty = was_dirty;
    context->slot->group_open = true;
    context->ws->modal.mode = MODE_INSERT;
    return install_landed(context, landed);
}

/**
 * applies one or more undo or redo steps to the focused buffer, updating
 * views and publishing a status message.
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
[[nodiscard]] ExecStatus ed_history(EditCtx* context, bool redo, u32 count) {
    assert(context != nullptr);
    assert(!context->slot->group_open);

    const char* boundary_msg = "already at oldest change";
    const char* done_msg = "undo";
    if (redo) {
        boundary_msg = "already at newest change";
        done_msg = "redo";
    }
    const bool was_dirty = ws_buffer_dirty(context->ws, context->view->buffer);
    for (u32 index = 0; index < count; index += 1U) {
        ExecStatus status = STATUS_OK;
        if (redo) {
            status = buffer_redo(context->buf, session_undo_steps(context->ws->session));
        } else {
            status = buffer_undo(context->buf, session_undo_steps(context->ws->session));
        }
        if (status == STATUS_ERR_NOT_FOUND) {
            done_msg = boundary_msg;
            break;
        }
        if (status != STATUS_OK) {
            return status;
        }
        status = restore_after_step(context);
        if (status != STATUS_OK) {
            return status;
        }
    }
    ws_set_message(context->ws, done_msg);
    ed_report_dirty(context, was_dirty);
    return STATUS_OK;
}

/**
 * exchanges the focused view's selection set with a caller-owned selection set.
 *
 * @param context active edit context, must not be null.
 * @param set selection set swapped with the view's active set, must not be null.
 */
void ed_swap_set(EditCtx* context, SelectionSet** set) {
    assert(context != nullptr);
    assert(set != nullptr);

    SelectionSet* previous = context->view->sel;
    context->view->sel = *set;
    *set = previous;
}
