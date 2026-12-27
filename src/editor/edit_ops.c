/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
 */
#include "editor/edit_ops.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/workspace.h"
#include "selection/edit.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/layout.h"

#include <assert.h>
#include <stdint.h>

/**
 * encodes the focused view's selection set into the workspace scratch buffer
 * and returns a slice over the encoded bytes.
 *
 * @param ed active edit context, must not be null.
 * @param out_blob destination slice referencing the encoded bytes, must not be null.
 * @return success on encode, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus encode_view_selection(EditCtx* ed, ByteSlice* out_blob) {
    assert(ed != nullptr);
    assert(out_blob != nullptr);

    ByteBuffer* encoded = nullptr;
    ExecStatus status = byte_buffer_create(allocator_heap(), 0U, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = sel_set_encode(ed->view->sel, encoded);
    if (status == STATUS_OK) {
        HeapBuf* blob = &ed->ws->scratch_buf;
        blob->len = 0;
        const ByteSlice bytes = byte_buffer_slice(encoded);
        status = heap_buf_append(blob, bytes.ptr, bytes.len);
        if (status == STATUS_OK) {
            *out_blob = slice_from_parts(blob->data, blob->len);
        }
    }
    byte_buffer_destroy(encoded);
    return status;
}

/**
 * maps the focused view's selection set sequentially through an array of undo
 * or redo steps.
 *
 * @param ed active edit context, must not be null.
 * @param steps array of undo steps applied to the buffer, required when count
 * is nonzero.
 * @param count number of entries in the undo step array.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus map_through_steps(
    EditCtx* ed,
    const UndoStep* steps,
    uint64_t count
) {
    assert(ed != nullptr);
    assert(count == 0 || steps != nullptr);

    for (uint64_t index = 0; index < count; index += 1U) {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(ed->buf), steps[index].node_id);
        const SelMapDir direction = steps[index].is_inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD;
        const ExecStatus status =
            sel_set_map(ed->view->sel, undo_node_changes(node), direction, ASSOC_BEFORE);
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
 * @param ed active edit context, must not be null.
 * @param last final step in the applied history transition, must not be null.
 * @return success on restore or when no snapshot applies, or a selection clamp error.
 */
[[nodiscard]] static ExecStatus restore_step_selection(EditCtx* ed, const UndoStep* last) {
    assert(ed != nullptr);
    assert(last != nullptr);

    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(ed->buf), last->node_id);
    const ByteSlice blob =
        last->is_inverse ? undo_node_pre_selection(node) : undo_node_post_selection(node);
    SelectionSet* restored = nullptr;
    ExecStatus status = sel_set_create(allocator_heap(), &restored);
    if (status != STATUS_OK) {
        return status;
    }
    const bool decoded = sel_set_decode(restored, blob) == STATUS_OK && sel_set_count(restored) > 0;
    if (decoded) {
        status = sel_set_clamp(restored, buffer_total_bytes(ed->buf));
        if (status == STATUS_OK) {
            ed_swap_set(ed, &restored);
        }
    }
    sel_set_destroy(restored);
    return status;
}

/**
 * propagates a completed undo or redo transition to the focused view's
 * selections, scroll anchor, layout cache, sibling views, and goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection or view remap error.
 */
[[nodiscard]] static ExecStatus restore_after_step(EditCtx* ed) {
    assert(ed != nullptr);

    const UndoStep* steps = (const UndoStep*)ed->ws->undo_steps.data;
    const uint64_t count = ed->ws->undo_steps.len / (uint64_t)sizeof(UndoStep);
    ExecStatus status = map_through_steps(ed, steps, count);
    if (status != STATUS_OK) {
        return status;
    }

    ed->view->anchor.top_line_byte = undo_steps_map_pos(
        buffer_undo_tree(ed->buf), steps, count, ed->view->anchor.top_line_byte, ASSOC_BEFORE
    );
    layout_cache_invalidate_all(&ed->view->cache);

    status = ws_remap_views_steps(ed->ws, ed->view->buffer, ed->view_id, steps, count);
    if (status != STATUS_OK) {
        return status;
    }
    if (count > 0) {
        status = restore_step_selection(ed, &steps[count - 1U]);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return ed_reset_goals(ed);
}

/**
 * resets per-cursor preferred display columns to match the current selection
 * count.
 *
 * @param ed active edit context, must not be null.
 * @return success on resize, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ed_reset_goals(EditCtx* ed) {
    assert(ed != nullptr);

    return goal_cols_reset(&ed->view->goals, sel_set_count(ed->view->sel));
}

/**
 * opens a buffer undo edit group recording the focused view's current
 * selection set as the pre-edit state.
 *
 * @param ed active edit context, must not be null and must not already have an
 * open edit group.
 * @return success when the group is open, or an encoding or buffer error.
 */
[[nodiscard]] ExecStatus ed_group_begin(EditCtx* ed) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);

    ByteSlice encoded = { 0 };
    ExecStatus status = encode_view_selection(ed, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = buffer_begin_edit(ed->buf, encoded);
    if (status == STATUS_OK) {
        ed->slot->group_open = true;
    }
    return status;
}

/**
 * commits the active buffer undo edit group and records the focused view's
 * current selection set as the post-edit state.
 *
 * @param ed active edit context, must not be null and must have an open edit
 * group.
 * @return success on commit, or an encoding or buffer commit error.
 */
[[nodiscard]] ExecStatus ed_group_commit(EditCtx* ed) {
    assert(ed != nullptr);
    assert(ed->slot->group_open);

    ByteSlice encoded = { 0 };
    ExecStatus status = encode_view_selection(ed, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = buffer_commit_edit(ed->buf, encoded, nullptr);
    if (status == STATUS_OK) {
        ed->slot->group_open = false;
    }
    return status;
}

/**
 * sweeps an edit specification across a caller-supplied selection set inside an
 * open undo group.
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
) {
    assert(ed != nullptr);
    assert(set != nullptr);
    assert(ed->slot->group_open);
    assert(text_count == 0 || texts != nullptr);

    return sel_edit_sweep(ed->buf, set, spec, (SelEditTexts){ texts, text_count }, ed->ws->changes);
}

/**
 * finalizes the workspace change set produced by an earlier sweep on an
 * auxiliary selection set.
 *
 * @param ed active edit context, must not be null.
 * @param map_sel true to map the focused view's selection set through the
 * recorded changes.
 * @param point_assoc association direction for collapsed cursor positions when
 * mapping selections.
 * @return success on completion, or a selection or view remap error.
 */
[[nodiscard]] ExecStatus ed_changes_finish(EditCtx* ed, bool map_sel, PosAssoc point_assoc) {
    assert(ed != nullptr);

    const ChangeSet* changes = ed->ws->changes;
    ExecStatus status = STATUS_OK;
    if (map_sel) {
        status = sel_set_map(ed->view->sel, changes, SEL_MAP_FORWARD, point_assoc);
        if (status != STATUS_OK) {
            return status;
        }
    }
    layout_cache_on_changes(&ed->view->cache, ed->buf, changes);
    ed->view->anchor.top_line_byte =
        change_map_pos(changes, ed->view->anchor.top_line_byte, ASSOC_BEFORE);
    status = ed_reset_goals(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ws_remap_views(ed->ws, ed->view->buffer, ed->view_id, changes);
}

/**
 * sweeps an edit specification across the focused view's selection set inside
 * an open undo group and finalizes view and layout state.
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
) {
    assert(ed != nullptr);

    const ExecStatus status = ed_sweep_other(ed, ed->view->sel, spec, texts, text_count);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_changes_finish(ed, false, ASSOC_AFTER);
}

/**
 * applies one or more undo or redo steps to the focused buffer, updating
 * views and publishing a status message.
 *
 * @param ed active edit context, must not be null and must not have an open
 * edit group.
 * @param redo true to redo forward changes, false to undo backward changes.
 * @param count number of history steps to apply.
 * @return success when all steps apply or history reaches either boundary, or
 * a buffer or remap error.
 */
[[nodiscard]] ExecStatus ed_history(EditCtx* ed, bool redo, uint32_t count) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);

    for (uint32_t index = 0; index < count; index += 1U) {
        ExecStatus status = redo ? buffer_redo(ed->buf, &ed->ws->undo_steps)
                                 : buffer_undo(ed->buf, &ed->ws->undo_steps);
        if (status == STATUS_ERR_NOT_FOUND) {
            ws_set_message(ed->ws, redo ? "already at newest change" : "already at oldest change");
            return STATUS_OK;
        }
        if (status != STATUS_OK) {
            return status;
        }
        status = restore_after_step(ed);
        if (status != STATUS_OK) {
            return status;
        }
    }
    ws_set_message(ed->ws, redo ? "redo" : "undo");
    return STATUS_OK;
}

/**
 * exchanges the focused view's selection set with a caller-owned selection set.
 *
 * @param ed active edit context, must not be null.
 * @param set selection set swapped with the view's active set, must not be null.
 */
void ed_swap_set(EditCtx* ed, SelectionSet** set) {
    assert(ed != nullptr);
    assert(set != nullptr);

    SelectionSet* previous = ed->view->sel;
    ed->view->sel = *set;
    *set = previous;
}
