#include "editor/edit_ops.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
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

[[nodiscard]] ExecStatus ed_reset_goals(EditCtx* ed) {
    return goal_cols_reset(&ed->view->goals, sel_set_count(&ed->view->sel));
}

[[nodiscard]] ExecStatus ed_group_begin(EditCtx* ed) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);
    HeapBuf* blob = &ed->ws->scratch_buf;
    blob->len = 0;
    ExecStatus st = sel_set_encode(&ed->view->sel, blob);
    if (st == STATUS_OK) {
        st = buffer_begin_edit(ed->buf, slice_from_parts(blob->data, blob->len));
    }
    if (st == STATUS_OK) {
        ed->slot->group_open = true;
    }
    return st;
}

[[nodiscard]] ExecStatus ed_group_commit(EditCtx* ed) {
    assert(ed != nullptr);
    assert(ed->slot->group_open);
    HeapBuf* blob = &ed->ws->scratch_buf;
    blob->len = 0;
    ExecStatus st = sel_set_encode(&ed->view->sel, blob);
    if (st == STATUS_OK) {
        st = buffer_commit_edit(ed->buf, slice_from_parts(blob->data, blob->len), nullptr);
    }
    if (st == STATUS_OK) {
        ed->slot->group_open = false;
    }
    return st;
}

[[nodiscard]] ExecStatus ed_sweep_other(
    EditCtx* ed,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
) {
    assert(ed->slot->group_open);
    return sel_edit_sweep(ed->buf, set, spec, texts, text_count, &ed->ws->changes);
}

[[nodiscard]] ExecStatus ed_changes_finish(EditCtx* ed, bool map_sel, PosAssoc point_assoc) {
    const ChangeSet* changes = &ed->ws->changes;
    ExecStatus st = STATUS_OK;
    if (map_sel) {
        st = sel_set_map(&ed->view->sel, changes, SEL_MAP_FORWARD, point_assoc);
        if (st != STATUS_OK) {
            return st;
        }
    }
    layout_cache_on_changes(&ed->view->cache, ed->buf, changes);
    ed->view->anchor.top_line_byte =
        change_map_pos(changes, ed->view->anchor.top_line_byte, ASSOC_BEFORE);
    st = ed_reset_goals(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return ws_remap_views(ed->ws, ed->view->buffer, ed->view_id, changes);
}

[[nodiscard]] ExecStatus ed_sweep(
    EditCtx* ed,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
) {
    ExecStatus st = ed_sweep_other(ed, &ed->view->sel, spec, texts, text_count);
    if (st != STATUS_OK) {
        return st;
    }
    return ed_changes_finish(ed, false, ASSOC_AFTER);
}

static ExecStatus map_through_steps(EditCtx* ed, const UndoStep* steps, uint64_t count) {
    for (uint64_t i = 0; i < count; i += 1U) {
        const UndoNode* node = undo_tree_get_const(&ed->buf->undo, steps[i].node_id);
        SelMapDir dir = steps[i].is_inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD;
        ExecStatus st = sel_set_map(&ed->view->sel, &node->changes, dir, ASSOC_BEFORE);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus restore_after_step(EditCtx* ed) {
    const UndoStep* steps = (const UndoStep*)ed->ws->undo_steps.data;
    uint64_t count = ed->ws->undo_steps.len / (uint64_t)sizeof(UndoStep);
    ExecStatus st = map_through_steps(ed, steps, count);
    if (st != STATUS_OK) {
        return st;
    }
    ed->view->anchor.top_line_byte =
        undo_steps_map_pos(
            &ed->buf->undo, steps, count, ed->view->anchor.top_line_byte, ASSOC_BEFORE
        );
    layout_cache_invalidate_all(&ed->view->cache);
    st = ws_remap_views_steps(ed->ws, ed->view->buffer, ed->view_id, steps, count);
    if (st != STATUS_OK) {
        return st;
    }
    if (count > 0) {
        const UndoStep* last = &steps[count - 1U];
        const UndoNode* node = undo_tree_get_const(&ed->buf->undo, last->node_id);
        const HeapBuf* blob = last->is_inverse ? &node->pre_sel : &node->post_sel;
        SelectionSet restored = { 0 };
        sel_set_init(&restored);
        if (sel_set_decode(&restored, slice_from_parts(blob->data, blob->len)) == STATUS_OK
            && sel_set_count(&restored) > 0) {
            st = sel_set_clamp(&restored, buffer_total_bytes(ed->buf));
            if (st == STATUS_OK) {
                SelectionSet old = ed->view->sel;
                ed->view->sel = restored;
                restored = old;
            }
        }
        sel_set_destroy(&restored);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return ed_reset_goals(ed);
}

[[nodiscard]] ExecStatus ed_history(EditCtx* ed, bool redo, uint32_t count) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);
    for (uint32_t i = 0; i < count; i += 1U) {
        ExecStatus st = redo ? buffer_redo(ed->buf, &ed->ws->undo_steps)
                             : buffer_undo(ed->buf, &ed->ws->undo_steps);
        if (st == STATUS_ERR_NOT_FOUND) {
            ws_set_message(ed->ws, redo ? "already at newest change" : "already at oldest change");
            return STATUS_OK;
        }
        if (st != STATUS_OK) {
            return st;
        }
        st = restore_after_step(ed);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ws_set_message(ed->ws, redo ? "redo" : "undo");
    return STATUS_OK;
}

void ed_swap_set(EditCtx* ed, SelectionSet* set) {
    SelectionSet old = ed->view->sel;
    ed->view->sel = *set;
    *set = old;
}
