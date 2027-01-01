/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-31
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
 * encodes the focused view's selection set into the workspace scratch buffer
 * and returns a slice over the encoded bytes.
 *
 * @param context active edit context, must not be null.
 * @param out_blob destination slice referencing the encoded bytes, must not be null.
 * @return success on encode, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus encode_view_selection(EditCtx* context, ByteSlice* out_blob) {
    assert(context != nullptr);
    assert(out_blob != nullptr);

    ByteBuffer* encoded = nullptr;
    ExecStatus status = byte_buffer_create(context->ws->allocator, 0U, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = sel_set_encode(context->view->sel, encoded);
    if (status == STATUS_OK) {
        status = ensure_buf(&context->ws->scratch_buf, context->ws->allocator);
    }
    if (status == STATUS_OK) {
        byte_buffer_clear(context->ws->scratch_buf);
        status = byte_buffer_append(context->ws->scratch_buf, byte_buffer_slice(encoded));
    }
    if (status == STATUS_OK) {
        *out_blob = byte_buffer_slice(context->ws->scratch_buf);
    }
    byte_buffer_destroy(encoded);
    return status;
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
    ExecStatus status = encode_view_selection(context, &encoded);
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
    ExecStatus status = encode_view_selection(context, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = buffer_commit_edit(context->buf, encoded, nullptr);
    if (status == STATUS_OK) {
        context->slot->group_open = false;
        if (ws_buffer_dirty(context->ws, context->view->buffer) != context->slot->group_dirty) {
            WsEvent dirty_evt = {
                .kind = WS_EVT_DIRTY_CHANGED,
                .buffer = context->view->buffer,
                .view = context->view_id,
                .path = slice_empty(),
            };
            ws_bus_emit(context->ws->bus, &dirty_evt);
            *context = editor_focus(context->ws);
        }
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
    ExecStatus status = STATUS_OK;
    if (map_sel) {
        status = sel_set_map(context->view->sel, changes, SEL_MAP_FORWARD, point_assoc);
        if (status != STATUS_OK) {
            return status;
        }
    }
    layout_cache_on_changes(context->view->cache, context->buf, changes);
    context->view->anchor.top_line_byte =
        change_map_pos(changes, context->view->anchor.top_line_byte, ASSOC_BEFORE);
    status = ed_reset_goals(context);
    if (status != STATUS_OK) {
        return status;
    }
    return ws_remap_views(context->ws, context->view->buffer, context->view_id, changes);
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
    if (status != STATUS_OK) {
        return status;
    }
    return ed_changes_finish(context, false, ASSOC_AFTER);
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
    if (ws_buffer_dirty(context->ws, context->view->buffer) != was_dirty) {
        WsEvent dirty_evt = {
            .kind = WS_EVT_DIRTY_CHANGED,
            .buffer = context->view->buffer,
            .view = context->view_id,
            .path = slice_empty(),
        };
        ws_bus_emit(context->ws->bus, &dirty_evt);
    }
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
