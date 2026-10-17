#include "editor/edit_ops.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "selection/edit.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/layout.h"

#include <assert.h>
#include <stdint.h>

[[nodiscard]] ExecStatus ed_reset_goals(Editor* ed) {
    return goal_cols_reset(&ed->goals, sel_set_count(&ed->sel));
}

[[nodiscard]] ExecStatus ed_group_begin(Editor* ed) {
    assert(ed != nullptr);
    assert(!ed->group_open);
    HeapBuf blob = { 0 };
    heap_buf_init(&blob);
    ExecStatus st = sel_set_encode(&ed->sel, &blob);
    if (st == STATUS_OK) {
        st = buffer_begin_edit(&ed->buf, slice_from_parts(blob.data, blob.len));
    }
    heap_buf_destroy(&blob);
    if (st == STATUS_OK) {
        ed->group_open = true;
    }
    return st;
}

[[nodiscard]] ExecStatus ed_group_commit(Editor* ed) {
    assert(ed != nullptr);
    assert(ed->group_open);
    HeapBuf blob = { 0 };
    heap_buf_init(&blob);
    ExecStatus st = sel_set_encode(&ed->sel, &blob);
    if (st == STATUS_OK) {
        st = buffer_commit_edit(&ed->buf, slice_from_parts(blob.data, blob.len), nullptr);
    }
    heap_buf_destroy(&blob);
    if (st == STATUS_OK) {
        ed->group_open = false;
    }
    return st;
}

[[nodiscard]] ExecStatus ed_sweep_other(
    Editor* ed,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
) {
    assert(ed->group_open);
    return sel_edit_sweep(&ed->buf, set, spec, texts, text_count, &ed->changes);
}

[[nodiscard]] ExecStatus ed_changes_finish(Editor* ed, bool map_sel, PosAssoc point_assoc) {
    ExecStatus st = STATUS_OK;
    if (map_sel) {
        st = sel_set_map(&ed->sel, &ed->changes, SEL_MAP_FORWARD, point_assoc);
        if (st != STATUS_OK) {
            return st;
        }
    }
    layout_cache_on_changes(&ed->cache, &ed->buf, &ed->changes);
    ed->anchor.top_line_byte = change_map_pos(&ed->changes, ed->anchor.top_line_byte, ASSOC_BEFORE);
    return ed_reset_goals(ed);
}

[[nodiscard]] ExecStatus ed_sweep(
    Editor* ed,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
) {
    ExecStatus st = ed_sweep_other(ed, &ed->sel, spec, texts, text_count);
    if (st != STATUS_OK) {
        return st;
    }
    return ed_changes_finish(ed, false, ASSOC_AFTER);
}

static ExecStatus map_through_steps(Editor* ed, const UndoStep* steps, uint64_t count) {
    for (uint64_t i = 0; i < count; i += 1U) {
        const UndoNode* node = undo_tree_get_const(&ed->buf.undo, steps[i].node_id);
        SelMapDir dir = steps[i].is_inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD;
        ExecStatus st = sel_set_map(&ed->sel, &node->changes, dir, ASSOC_BEFORE);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus restore_after_step(Editor* ed) {
    const UndoStep* steps = (const UndoStep*)ed->undo_steps.data;
    uint64_t count = ed->undo_steps.len / (uint64_t)sizeof(UndoStep);
    ExecStatus st = map_through_steps(ed, steps, count);
    if (st != STATUS_OK) {
        return st;
    }
    ed->anchor.top_line_byte =
        undo_steps_map_pos(&ed->buf.undo, steps, count, ed->anchor.top_line_byte, ASSOC_BEFORE);
    layout_cache_invalidate_all(&ed->cache);
    if (count > 0) {
        const UndoStep* last = &steps[count - 1U];
        const UndoNode* node = undo_tree_get_const(&ed->buf.undo, last->node_id);
        const HeapBuf* blob = last->is_inverse ? &node->pre_sel : &node->post_sel;
        SelectionSet restored = { 0 };
        sel_set_init(&restored);
        if (sel_set_decode(&restored, slice_from_parts(blob->data, blob->len)) == STATUS_OK
            && sel_set_count(&restored) > 0) {
            st = sel_set_clamp(&restored, buffer_total_bytes(&ed->buf));
            if (st == STATUS_OK) {
                SelectionSet old = ed->sel;
                ed->sel = restored;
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

[[nodiscard]] ExecStatus ed_history(Editor* ed, bool redo, uint32_t count) {
    assert(ed != nullptr);
    assert(!ed->group_open);
    for (uint32_t i = 0; i < count; i += 1U) {
        ExecStatus st = redo ? buffer_redo(&ed->buf, &ed->undo_steps)
                             : buffer_undo(&ed->buf, &ed->undo_steps);
        if (st == STATUS_ERR_NOT_FOUND) {
            editor_set_message(ed, redo ? "already at newest change" : "already at oldest change");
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
    return STATUS_OK;
}

void ed_swap_set(Editor* ed, SelectionSet* set) {
    SelectionSet old = ed->sel;
    ed->sel = *set;
    *set = old;
}
