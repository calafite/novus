/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
 */
#include "editor/command.h"

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/insert.h"
#include "editor/registers.h"
#include "selection/edit.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/surround.h"
#include "selection/textobj.h"
#include "term/layout.h"
#include "term/osc52.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t INDENT_TEXT_CAP = 4096;
constexpr uint64_t DEDENT_SPACES_CAP = 256;

typedef struct {
    uint64_t line;
    uint64_t start;
    uint64_t row;
} RowPos;

typedef struct {
    uint64_t* offsets;
    ByteSlice* texts;
    uint64_t count;
    uint64_t primary;
} PastePlan;

/**
 * applies a cursor or selection motion across all active selections, extending
 * selections when in select mode.
 *
 * @param ed active edit context, must not be null.
 * @param kind motion kind to perform.
 * @param count repeat count; zero is treated as one.
 * @param target optional target byte slice for character search motions.
 * @return success on completion, or a motion or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_motion(
    EditCtx* ed,
    MotionKind kind,
    uint32_t count,
    ByteSlice target
) {
    assert(ed != nullptr);

    const MotionCtx motion_ctx = editor_motion_ctx(ed);
    const MotionSpec spec = {
        .kind = kind,
        .count = max_u32(count, 1U),
        .extend = ed->ws->mode == MODE_SELECT,
        .target = target,
    };
    return motion_apply(&motion_ctx, ed->view->sel, &ed->view->goals, spec);
}

/**
 * advances a visual row position downward across wrapped buffer lines,
 * clamping at the final visual row of the last buffer line.
 *
 * @param env layout environment for visual row counting, must not be null.
 * @param buffer target text buffer, must not be null.
 * @param row_pos line and visual row cursor updated in place, must not be null.
 * @param count number of visual rows to advance.
 * @return success on completion, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus rows_down(
    const LayoutEnv* env,
    const Buffer* buffer,
    RowPos* row_pos,
    uint64_t count
) {
    assert(env != nullptr);
    assert(buffer != nullptr);
    assert(row_pos != nullptr);

    uint64_t remaining = count;
    const uint64_t line_count = buffer_line_count(buffer);
    while (true) {
        const uint64_t row_count = layout_count_visual_rows(env, row_pos->start);
        const uint64_t available = row_count - 1U - row_pos->row;
        if (remaining <= available) {
            row_pos->row += remaining;
            return STATUS_OK;
        }
        remaining -= available + 1U;
        if (row_pos->line + 1U >= line_count) {
            row_pos->row = row_count - 1U;
            return STATUS_OK;
        }
        row_pos->line += 1U;
        row_pos->row = 0;
        const ExecStatus status = buffer_line_start(buffer, row_pos->line, &row_pos->start);
        if (status != STATUS_OK) {
            return status;
        }
    }
}

/**
 * moves a visual row position upward across wrapped buffer lines, clamping at
 * the first visual row of the first buffer line.
 *
 * @param env layout environment for visual row counting, must not be null.
 * @param buffer target text buffer, must not be null.
 * @param row_pos line and visual row cursor updated in place, must not be null.
 * @param count number of visual rows to move upward.
 * @return success on completion, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus rows_up(
    const LayoutEnv* env,
    const Buffer* buffer,
    RowPos* row_pos,
    uint64_t count
) {
    assert(env != nullptr);
    assert(buffer != nullptr);
    assert(row_pos != nullptr);

    uint64_t remaining = count;
    while (true) {
        if (remaining <= row_pos->row) {
            row_pos->row -= remaining;
            return STATUS_OK;
        }
        remaining -= row_pos->row + 1U;
        if (row_pos->line == 0) {
            row_pos->row = 0;
            return STATUS_OK;
        }
        row_pos->line -= 1U;
        const ExecStatus status = buffer_line_start(buffer, row_pos->line, &row_pos->start);
        if (status != STATUS_OK) {
            return status;
        }
        row_pos->row = layout_count_visual_rows(env, row_pos->start) - 1U;
    }
}

/**
 * steps one selection vertically by visual display rows and produces its
 * snapped or extended target selection.
 *
 * @param env layout environment for coordinate mapping, must not be null.
 * @param buffer target text buffer, must not be null.
 * @param scan active buffer scanner, must not be null.
 * @param selection input selection to step.
 * @param down true to move down, false to move up.
 * @param extend true to preserve anchor and extend selection.
 * @param steps number of visual rows to move.
 * @param out_selection output updated selection, must not be null.
 * @return success on completion, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus visual_step_selection(
    const LayoutEnv* env,
    const Buffer* buffer,
    Scan* scan,
    Selection selection,
    bool down,
    bool extend,
    uint64_t steps,
    Selection* out_selection
) {
    assert(env != nullptr);
    assert(buffer != nullptr);
    assert(scan != nullptr);
    assert(out_selection != nullptr);

    const uint64_t cursor = scan_cursor(scan, selection);
    RowPos row_pos = { 0 };
    ExecStatus status = buffer_byte_to_line(buffer, cursor, &row_pos.line, &row_pos.start);
    if (status != STATUS_OK) {
        return status;
    }

    const VisualPos visual = layout_byte_to_visual(env, row_pos.start, cursor);
    row_pos.row = visual.row;
    status = down ? rows_down(env, buffer, &row_pos, steps) : rows_up(env, buffer, &row_pos, steps);
    if (status != STATUS_OK) {
        return status;
    }

    uint64_t target = layout_visual_to_byte(env, row_pos.start, row_pos.row, visual.col);
    ScanLine line = { 0 };
    scan_line_at(scan, row_pos.line, &line);
    if (target >= line.content_end && line.content_end > line.start) {
        target = scan_prev_boundary(scan, line.content_end);
    }
    target = scan_snap(scan, target);
    *out_selection = extend ? scan_place(scan, scan_extend_anchor(scan, selection), target)
                            : scan_cell(scan, target);
    return STATUS_OK;
}

/**
 * moves each selection cursor up or down by wrapped visual display rows and
 * resets goal columns after normalization.
 *
 * @param ed active edit context, must not be null.
 * @param down true to move down, false to move up.
 * @param count number of visual rows to move; zero is treated as one.
 * @return success on completion, or a buffer or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_visual_rows(EditCtx* ed, bool down, uint32_t count) {
    assert(ed != nullptr);

    const LayoutEnv env = editor_layout_env(ed);
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const bool extend = ed->ws->mode == MODE_SELECT;
    const uint64_t steps = max_u32(count, 1U);
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t total = sel_set_count(ed->view->sel);
    ExecStatus status = STATUS_OK;

    for (uint64_t index = 0; index < total && status == STATUS_OK; index += 1U) {
        status = visual_step_selection(
            &env, ed->buf, &scan, items[index], down, extend, steps, &items[index]
        );
    }
    if (status == STATUS_OK) {
        status = scan.status;
    }
    if (status == STATUS_OK) {
        status = sel_set_normalize(ed->view->sel);
    }
    if (status == STATUS_OK) {
        status = ed_reset_goals(ed);
    }
    return status;
}

/**
 * selects the entire contents of the focused buffer and resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_select_all(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = sel_select_all(ed->buf, ed->view->sel);
    return status == STATUS_OK ? ed_reset_goals(ed) : status;
}

/**
 * collapses every selection in the focused view to its single cursor cell and
 * resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_collapse(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = sel_collapse_to_cursor(ed->buf, ed->view->sel);
    return status == STATUS_OK ? ed_reset_goals(ed) : status;
}

/**
 * discards all secondary selections, keeping only the primary selection, and
 * resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_keep_primary(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = sel_keep_primary(ed->view->sel);
    return status == STATUS_OK ? ed_reset_goals(ed) : status;
}

/**
 * swaps the anchor and head of every active selection.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_flip(EditCtx* ed) {
    assert(ed != nullptr);

    return sel_set_flip(ed->view->sel);
}

/**
 * copies each active selection onto adjacent lines above or below at matching
 * display columns and resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @param down true to copy downward, false to copy upward.
 * @param count number of lines to copy onto; zero is treated as one.
 * @return success on completion, or a selection copy or goal update error.
 */
[[nodiscard]] ExecStatus cmd_copy_lines(EditCtx* ed, bool down, uint32_t count) {
    assert(ed != nullptr);

    const MotionCtx motion_ctx = editor_motion_ctx(ed);
    const SelCopyDir dir = down ? SEL_COPY_DOWN : SEL_COPY_UP;
    const ExecStatus status = sel_copy_to_line(&motion_ctx, ed->view->sel, dir, max_u32(count, 1U));
    return status == STATUS_OK ? ed_reset_goals(ed) : status;
}

/**
 * moves or extends selections to the matching delimiter for each cursor and
 * resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a bracket search or goal update error.
 */
[[nodiscard]] ExecStatus cmd_match_bracket(EditCtx* ed) {
    assert(ed != nullptr);

    const bool extend = ed->ws->mode == MODE_SELECT;
    const ExecStatus status = textobj_match_bracket(ed->buf, ed->view->sel, extend);
    return status == STATUS_OK ? ed_reset_goals(ed) : status;
}

/**
 * selects an inner or outer text object around each active cursor and resets
 * goal columns.
 *
 * @param ed active edit context, must not be null.
 * @param key unicode scalar identifying the text object.
 * @param around true for around selection, false for inner selection.
 * @param count nesting count; zero is treated as one.
 * @return success on completion or unknown key, or an internal selection error.
 */
[[nodiscard]] ExecStatus cmd_textobj(EditCtx* ed, uint32_t key, bool around, uint32_t count) {
    assert(ed != nullptr);

    TextObjSpec spec = { 0 };
    if (!textobj_spec_from_char(key, &spec)) {
        ws_set_error(ed->ws, "unknown text object");
        return STATUS_OK;
    }
    spec.around = around;
    spec.count = max_u32(count, 1U);
    const ExecStatus status = textobj_select(ed->buf, ed->view->sel, spec);
    return status == STATUS_OK ? ed_reset_goals(ed) : status;
}

/**
 * translates surround operation status into user feedback messages and syncs
 * workspace change sets and layout state when the buffer changed.
 *
 * @param ed active edit context, must not be null.
 * @param before undo tree head before the surround operation.
 * @param after undo tree head after the surround operation.
 * @param status status returned by the underlying surround edit.
 * @return success on completion or user-facing error notice, or a fatal error.
 */
[[nodiscard]] static ExecStatus finish_surround(
    EditCtx* ed,
    UndoId before,
    UndoId after,
    ExecStatus status
) {
    assert(ed != nullptr);

    switch (status) {
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(ed->ws, "no surrounding pair");
        return STATUS_OK;
    case STATUS_ERR_INVALID:
        ws_set_error(ed->ws, "surround needs an ASCII bracket or quote");
        return STATUS_OK;
    case STATUS_ERR_OOM:
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
    case STATUS_ERR_CONFLICT:
        return status;
    case STATUS_OK:
        break;
    }

    if (undo_id_eq(before, after)) {
        change_set_clear(ed->ws->changes);
    } else {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(ed->buf), after);
        ChangeSet* cloned = nullptr;
        status = change_set_clone(allocator_heap(), undo_node_changes(node), &cloned);
        if (status != STATUS_OK) {
            return status;
        }
        change_set_destroy(ed->ws->changes);
        ed->ws->changes = cloned;
    }
    return ed_changes_finish(ed, false, ASSOC_AFTER);
}

/**
 * wraps every active selection with the delimiter pair corresponding to key.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar selecting the pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_add(EditCtx* ed, uint32_t key) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);

    const UndoId before = undo_tree_current(buffer_undo_tree(ed->buf));
    UndoId after = before;
    const ExecStatus status = surround_add(ed->buf, ed->view->sel, key, &after);
    return finish_surround(ed, before, after, status);
}

/**
 * removes the nearest enclosing delimiter pair matching key around every
 * active selection.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar identifying the pair to remove.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_delete(EditCtx* ed, uint32_t key) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);

    const UndoId before = undo_tree_current(buffer_undo_tree(ed->buf));
    UndoId after = before;
    const ExecStatus status = surround_delete(ed->buf, ed->view->sel, key, &after);
    return finish_surround(ed, before, after, status);
}

/**
 * replaces the nearest enclosing delimiter pair matching the source key with
 * the pair matching the target key around every active selection.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param from_key ASCII delimiter scalar of the existing pair.
 * @param to_key ASCII delimiter scalar of the replacement pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_replace(EditCtx* ed, uint32_t from_key, uint32_t to_key) {
    assert(ed != nullptr);
    assert(!ed->slot->group_open);

    const UndoId before = undo_tree_current(buffer_undo_tree(ed->buf));
    UndoId after = before;
    const ExecStatus status = surround_replace(ed->buf, ed->view->sel, from_key, to_key, &after);
    return finish_surround(ed, before, after, status);
}

/**
 * reads the bytes covered by each active selection into a register slot.
 *
 * @param ed active edit context, must not be null.
 * @param slot destination register slot, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] static ExecStatus gather_selected_text(const EditCtx* ed, RegSlot* slot) {
    assert(ed != nullptr);
    assert(slot != nullptr);

    HeapBuf scratch = { 0 };
    heap_buf_init(&scratch);
    const Selection* items = sel_set_items(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    ExecStatus status = STATUS_OK;

    for (uint64_t index = 0; index < count && status == STATUS_OK; index += 1U) {
        const uint64_t length = sel_len(items[index]);
        status = heap_buf_resize(&scratch, length);
        if (status == STATUS_OK && length > 0) {
            status = buffer_read(ed->buf, sel_start(items[index]), length, scratch.data);
        }
        if (status == STATUS_OK) {
            status = reg_slot_push(slot, slice_from_parts(scratch.data, length));
        }
    }
    heap_buf_destroy(&scratch);
    return status;
}

/**
 * joins all values in a register slot with newlines, wraps them in an OSC 52
 * clipboard sequence, and appends it to workspace terminal output.
 *
 * @param ed active edit context, must not be null.
 * @param slot register slot containing yanked entries, must not be null.
 * @return success on completion, or an allocation or encoding error.
 */
[[nodiscard]] static ExecStatus emit_clipboard(EditCtx* ed, const RegSlot* slot) {
    assert(ed != nullptr);
    assert(slot != nullptr);

    HeapBuf joined = { 0 };
    ByteBuffer* sequence = nullptr;
    heap_buf_init(&joined);
    ExecStatus status = byte_buffer_create(allocator_heap(), 0, &sequence);
    const uint64_t count = reg_slot_count(slot);

    for (uint64_t index = 0; index < count && status == STATUS_OK; index += 1U) {
        const ByteSlice value = reg_slot_value(slot, index);
        status = heap_buf_append(&joined, value.ptr, value.len);
        if (status == STATUS_OK && index + 1U < count) {
            status = heap_buf_append(&joined, "\n", 1);
        }
    }
    if (status == STATUS_OK) {
        status = osc52_build_copy(slice_from_parts(joined.data, joined.len), sequence);
    }
    if (status == STATUS_OK) {
        ByteSlice encoded = byte_buffer_slice(sequence);
        status = heap_buf_append(&ed->ws->output, encoded.ptr, encoded.len);
    }
    heap_buf_destroy(&joined);
    byte_buffer_destroy(sequence);
    return status;
}

/**
 * commits a populated register slot to the active workspace register and emits
 * an OSC 52 sequence when writing to the clipboard register.
 *
 * @param ed active edit context, must not be null.
 * @param slot populated register slot to commit, must not be null.
 * @return success on completion, or a clipboard encoding error.
 */
[[nodiscard]] static ExecStatus store_yank(EditCtx* ed, RegSlot* slot) {
    assert(ed != nullptr);
    assert(slot != nullptr);

    if (reg_id_eq(ed->ws->reg, REG_CLIPBOARD)) {
        const ExecStatus status = emit_clipboard(ed, slot);
        if (status != STATUS_OK) {
            return status;
        }
    }
    reg_commit(&ed->ws->regs, ed->ws->reg, slot);
    return STATUS_OK;
}

/**
 * yanks every active selection into the active workspace register.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a read, allocation, or clipboard error.
 */
[[nodiscard]] static ExecStatus yank_selections(EditCtx* ed) {
    assert(ed != nullptr);

    RegSlot slot = { 0 };
    reg_slot_init(&slot);
    ExecStatus status = gather_selected_text(ed, &slot);
    if (status == STATUS_OK) {
        status = store_yank(ed, &slot);
    }
    reg_slot_destroy(&slot);
    return status;
}

/**
 * copies all active selections into the active register and posts a status
 * message.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] ExecStatus cmd_yank(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = yank_selections(ed);
    if (status == STATUS_OK) {
        const char* message =
            sel_set_count(ed->view->sel) == 1 ? "yanked 1 selection" : "yanked selections";
        ws_set_message(ed->ws, message);
    }
    return status;
}

/**
 * yanks all active selections into the active register, deletes their text
 * inside one undo group, and collapses selections to cursor cells.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_delete(EditCtx* ed) {
    assert(ed != nullptr);

    ExecStatus status = yank_selections(ed);
    if (status == STATUS_OK) {
        status = ed_group_begin(ed);
    }
    if (status == STATUS_OK) {
        status = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0);
    }
    if (status == STATUS_OK) {
        status = sel_collapse_to_cursor(ed->buf, ed->view->sel);
    }
    if (status == STATUS_OK) {
        status = ed_group_commit(ed);
    }
    return status;
}

/**
 * yanks all active selections into the active register, deletes their text
 * inside an open edit group, and resumes insert mode.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_change(EditCtx* ed) {
    assert(ed != nullptr);

    ExecStatus status = yank_selections(ed);
    if (status == STATUS_OK) {
        status = ed_group_begin(ed);
    }
    if (status == STATUS_OK) {
        status = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0);
    }
    if (status == STATUS_OK) {
        ins_resume(ed);
    }
    return status;
}

/**
 * expands any empty point selections into single grapheme cells and normalizes
 * the selection set.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a scan or normalization error.
 */
[[nodiscard]] static ExecStatus cells_for_empty(EditCtx* ed) {
    assert(ed != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
        if (sel_is_empty(items[index])) {
            items[index] = scan_cell(&scan, scan_snap(&scan, items[index].head));
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(ed->view->sel);
}

/**
 * reports whether a byte slice ends with a line feed byte.
 *
 * @param value byte slice to inspect.
 * @return true when non-empty and terminated by a line feed.
 */
[[nodiscard]] static bool ends_with_newline(ByteSlice value) {
    return value.len > 0 && value.ptr[value.len - 1U] == '\n';
}

/**
 * resolves the insertion byte offset and adjusted slice for one selection's
 * paste entry, promoting linewise entries on an unterminated final line.
 *
 * @param ed active edit context, must not be null.
 * @param scan active buffer scanner, must not be null.
 * @param frame frame scratch arena used when prepending a newline, must not be null.
 * @param selection target selection for this entry.
 * @param sel_index zero-based index of the selection.
 * @param reg_values number of entries in the active register.
 * @param sel_count total number of selections.
 * @param after true to paste after the selection, false to paste before.
 * @param out_offset output insertion byte offset, must not be null.
 * @param out_text output slice to insert, must not be null.
 * @return success on completion, or an arena allocation error.
 */
[[nodiscard]] static ExecStatus paste_entry_for(
    const EditCtx* ed,
    Scan* scan,
    Arena* frame,
    Selection selection,
    uint64_t sel_index,
    uint64_t reg_values,
    uint64_t sel_count,
    bool after,
    uint64_t* out_offset,
    ByteSlice* out_text
) {
    assert(ed != nullptr);
    assert(scan != nullptr);
    assert(frame != nullptr);
    assert(out_offset != nullptr);
    assert(out_text != nullptr);

    const uint64_t reg_index = reg_values == sel_count ? sel_index : 0;
    ByteSlice value = reg_value(&ed->ws->regs, ed->ws->reg, reg_index);
    uint64_t offset = after ? sel_end(selection) : sel_start(selection);

    if (ends_with_newline(value)) {
        const uint64_t probe = after && sel_len(selection) > 0 ? offset - 1U : offset;
        ScanLine line = { 0 };
        scan_line_at(scan, scan_line_of(scan, probe), &line);
        offset = after ? line.end : line.start;
        const bool needs_leading_lf = after && line.end == line.content_end;
        if (needs_leading_lf) {
            void* joined = nullptr;
            const ExecStatus status = arena_alloc(frame, value.len, 1, &joined);
            if (status != STATUS_OK) {
                return status;
            }
            uint8_t* bytes = joined;
            bytes[0] = '\n';
            core_memcpy(bytes + 1, value.ptr, value.len - 1U);
            value = slice_from_parts(bytes, value.len);
        }
    }

    *out_offset = offset;
    *out_text = value;
    return STATUS_OK;
}

/**
 * builds sorted, deduplicated paste insertion points and slices across all
 * active selections while tracking the primary paste target.
 *
 * @param ed active edit context, must not be null.
 * @param after true to paste after each selection, false to paste before.
 * @param frame frame scratch arena for plan arrays, must not be null.
 * @param plan output paste plan, must not be null.
 * @return success on completion, or an allocation or buffer scan error.
 */
[[nodiscard]] static ExecStatus plan_paste(
    const EditCtx* ed,
    bool after,
    Arena* frame,
    PastePlan* plan
) {
    assert(ed != nullptr);
    assert(frame != nullptr);
    assert(plan != nullptr);

    const uint64_t sel_count = sel_set_count(ed->view->sel);
    const uint64_t reg_values = reg_count(&ed->ws->regs, ed->ws->reg);
    void* raw_offsets = nullptr;
    void* raw_texts = nullptr;
    ExecStatus status = arena_alloc(frame, sel_count * (uint64_t)sizeof(uint64_t), 8, &raw_offsets);
    if (status != STATUS_OK) {
        return status;
    }
    status = arena_alloc(frame, sel_count * (uint64_t)sizeof(ByteSlice), 8, &raw_texts);
    if (status != STATUS_OK) {
        return status;
    }

    plan->offsets = raw_offsets;
    plan->texts = raw_texts;
    plan->count = 0;

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const Selection* items = sel_set_items(ed->view->sel);
    for (uint64_t index = 0; index < sel_count && status == STATUS_OK; index += 1U) {
        uint64_t offset = 0;
        ByteSlice value = slice_empty();
        status = paste_entry_for(
            ed, &scan, frame, items[index], index, reg_values, sel_count, after, &offset, &value
        );
        if (status != STATUS_OK) {
            break;
        }
        if (plan->count > 0) {
            offset = max_u64(offset, plan->offsets[plan->count - 1U]);
        }
        const bool duplicate = plan->count > 0 && plan->offsets[plan->count - 1U] == offset;
        if (duplicate) {
            if (index == sel_set_primary_index(ed->view->sel)) {
                plan->primary = plan->count - 1U;
            }
            continue;
        }
        if (index == sel_set_primary_index(ed->view->sel)) {
            plan->primary = plan->count;
        }
        plan->offsets[plan->count] = offset;
        plan->texts[plan->count] = value;
        plan->count += 1U;
    }
    return status == STATUS_OK ? scan.status : status;
}

/**
 * pastes values from the active register before or after each selection inside
 * one undo group.
 *
 * @param ed active edit context, must not be null.
 * @param after true to paste after each selection, false to paste before.
 * @param frame frame scratch arena for paste planning arrays, must not be null.
 * @return success on completion or empty register notice, or an edit error.
 */
[[nodiscard]] ExecStatus cmd_paste(EditCtx* ed, bool after, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);

    if (reg_count(&ed->ws->regs, ed->ws->reg) == 0) {
        ws_set_error(ed->ws, "register is empty");
        return STATUS_OK;
    }
    PastePlan plan = { 0 };
    ExecStatus status = plan_paste(ed, after, frame, &plan);
    if (status != STATUS_OK) {
        return status;
    }

    SelectionSet* points = nullptr;
    status = sel_set_create(allocator_heap(), &points);
    for (uint64_t index = 0; index < plan.count && status == STATUS_OK; index += 1U) {
        status = sel_set_push(points, sel_point(plan.offsets[index]));
    }
    if (status == STATUS_OK && plan.count > 0U) {
        sel_set_set_primary(points, plan.primary);
    }
    if (status == STATUS_OK) {
        status = ed_group_begin(ed);
    }
    if (status == STATUS_OK) {
        status = ed_sweep_other(
            ed, points, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_COVER }, plan.texts,
            plan.count
        );
    }
    if (status == STATUS_OK) {
        ed_swap_set(ed, &points);
        status = ed_changes_finish(ed, false, ASSOC_AFTER);
    }
    sel_set_destroy(points);
    if (status == STATUS_OK) {
        status = cells_for_empty(ed);
    }
    if (status == STATUS_OK) {
        status = ed_group_commit(ed);
    }
    return status;
}

/**
 * builds the replacement text for one selection by substituting non-EOL
 * graphemes with the given replacement bytes while keeping existing EOL bytes.
 *
 * @param scan active buffer scanner, must not be null.
 * @param selection target selection range.
 * @param replacement UTF-8 replacement bytes for each non-EOL unit.
 * @param scratch reusable scratch buffer for building the string, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus append_replacement_for(
    Scan* scan,
    Selection selection,
    ByteSlice replacement,
    HeapBuf* scratch
) {
    assert(scan != nullptr);
    assert(scratch != nullptr);

    scratch->len = 0;
    const uint64_t end = sel_end(selection);
    uint64_t offset = sel_start(selection);
    ScanUnit unit = { 0 };
    ExecStatus status = STATUS_OK;

    while (status == STATUS_OK && offset < end && scan_unit_at(scan, offset, &unit)) {
        const ByteSlice keep = scan_unit_is_eol(unit) ? scan_unit_bytes(scan, unit) : replacement;
        status = heap_buf_append(scratch, keep.ptr, keep.len);
        offset = unit.end;
    }
    return status;
}

/**
 * constructs per-selection replacement strings inside a temporary register slot.
 *
 * @param ed active edit context, must not be null.
 * @param replacement UTF-8 replacement bytes for each non-EOL unit.
 * @param texts destination slot receiving one string per selection, must not be null.
 * @return success on completion, or a buffer scan or allocation error.
 */
[[nodiscard]] static ExecStatus build_replacements(
    const EditCtx* ed,
    ByteSlice replacement,
    RegSlot* texts
) {
    assert(ed != nullptr);
    assert(texts != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    HeapBuf scratch = { 0 };
    heap_buf_init(&scratch);
    const Selection* items = sel_set_items(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    ExecStatus status = STATUS_OK;

    for (uint64_t index = 0; index < count && status == STATUS_OK; index += 1U) {
        status = append_replacement_for(&scan, items[index], replacement, &scratch);
        if (status == STATUS_OK) {
            status = reg_slot_push(texts, slice_from_parts(scratch.data, scratch.len));
        }
    }
    heap_buf_destroy(&scratch);
    return status == STATUS_OK ? scan.status : status;
}

/**
 * replaces every non-EOL grapheme inside each active selection with the given
 * replacement text while preserving existing line endings.
 *
 * @param ed active edit context, must not be null.
 * @param replacement UTF-8 replacement bytes for each character.
 * @param frame frame scratch arena for replacement slice pointers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_replace(EditCtx* ed, ByteSlice replacement, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);

    RegSlot texts = { 0 };
    reg_slot_init(&texts);
    ExecStatus status = build_replacements(ed, replacement, &texts);
    const uint64_t count = sel_set_count(ed->view->sel);
    ByteSlice* slices = nullptr;

    if (status == STATUS_OK) {
        void* raw = nullptr;
        status = arena_alloc(frame, count * (uint64_t)sizeof(ByteSlice), 8, &raw);
        slices = raw;
    }
    for (uint64_t index = 0; status == STATUS_OK && index < count; index += 1U) {
        slices[index] = reg_slot_value(&texts, index);
    }
    if (status == STATUS_OK) {
        status = ed_group_begin(ed);
    }
    if (status == STATUS_OK) {
        status = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, slices, count);
    }
    if (status == STATUS_OK) {
        status = ed_group_commit(ed);
    }
    reg_slot_destroy(&texts);
    return status;
}

/**
 * records the leading whitespace range to remove on one line during dedent,
 * along with any overshoot spaces needed when splitting a tab.
 *
 * @param scan active buffer scanner, must not be null.
 * @param line scanned metadata for the target line.
 * @param tabstop tab expansion width in columns.
 * @param allowed maximum columns of indentation to remove.
 * @param edits selection set receiving the removal span, must not be null.
 * @param overshoot byte array receiving overshoot space counts, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus collect_dedent_line(
    Scan* scan,
    ScanLine line,
    uint32_t tabstop,
    uint64_t allowed,
    SelectionSet* edits,
    HeapBuf* overshoot
) {
    assert(scan != nullptr);
    assert(edits != nullptr);
    assert(overshoot != nullptr);
    assert(tabstop > 0);

    uint64_t column = 0;
    uint64_t offset = line.start;
    uint8_t byte = 0;
    uint8_t overshoot_bytes = 0;

    while (offset < line.content_end && scan_byte(scan, offset, &byte)) {
        if (byte != ' ' && byte != '\t') {
            break;
        }
        const uint64_t advance = byte == ' ' ? 1U : tabstop - (column % tabstop);
        if (column + advance > allowed) {
            if (byte == '\t' && column < allowed) {
                overshoot_bytes = u8_from_u64(column + advance - allowed);
                offset += 1U;
            }
            break;
        }
        column += advance;
        offset += 1U;
    }

    if (offset == line.start) {
        return STATUS_OK;
    }
    const ExecStatus status = sel_set_push(edits, sel_from_range(line.start, offset, true));
    if (status != STATUS_OK) {
        return status;
    }
    return heap_buf_append(overshoot, &overshoot_bytes, 1);
}

/**
 * gathers one edit span per unique buffer line touched by any active
 * selection for an indent or dedent sweep.
 *
 * @param ed active edit context, must not be null.
 * @param dedent true for dedent spans, false for indent insertion points.
 * @param count number of indentation levels.
 * @param edits destination selection set of line edits, must not be null.
 * @param overshoot destination array of per-line overshoot space counts, must not be null.
 * @return success on completion, or a buffer scan or allocation error.
 */
[[nodiscard]] static ExecStatus collect_line_edits(
    const EditCtx* ed,
    bool dedent,
    uint32_t count,
    SelectionSet* edits,
    HeapBuf* overshoot
) {
    assert(ed != nullptr);
    assert(edits != nullptr);
    assert(overshoot != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const uint32_t tabstop = ed->view->cfg.tabstop;
    const uint64_t allowed = (uint64_t)count * ws_buffer_indent_width(ed->ws, ed->slot, tabstop);
    const Selection* items = sel_set_items(ed->view->sel);
    const uint64_t total = sel_set_count(ed->view->sel);
    uint64_t next_line = 0;
    ExecStatus status = STATUS_OK;

    for (uint64_t index = 0; index < total && status == STATUS_OK; index += 1U) {
        const uint64_t first = scan_line_of(&scan, sel_start(items[index]));
        const uint64_t last =
            sel_len(items[index]) > 0 ? scan_line_of(&scan, sel_end(items[index]) - 1U) : first;
        for (uint64_t line_index = max_u64(first, next_line);
             line_index <= last && status == STATUS_OK; line_index += 1U) {
            ScanLine line = { 0 };
            scan_line_at(&scan, line_index, &line);
            if (dedent) {
                status = collect_dedent_line(&scan, line, tabstop, allowed, edits, overshoot);
            } else if (line.content_end > line.start) {
                status = sel_set_push(edits, sel_point(line.start));
            }
        }
        next_line = max_u64(next_line, last + 1U);
    }
    return status == STATUS_OK ? scan.status : status;
}

/**
 * allocates replacement space slices for dedent lines when any line splits a
 * leading tab and requires trailing padding spaces.
 *
 * @param frame frame scratch arena, must not be null.
 * @param edit_count number of dedent edit spans.
 * @param overshoot per-edit overshoot space counts, must not be null.
 * @param out_texts output array of replacement slices or null if all empty, must not be null.
 * @param out_count output slice count matching out_texts, must not be null.
 * @return success on completion, or an arena allocation error.
 */
[[nodiscard]] static ExecStatus build_dedent_texts(
    Arena* frame,
    uint64_t edit_count,
    const HeapBuf* overshoot,
    const ByteSlice** out_texts,
    uint64_t* out_count
) {
    assert(frame != nullptr);
    assert(overshoot != nullptr);
    assert(out_texts != nullptr);
    assert(out_count != nullptr);

    bool has_overshoot = false;
    for (uint64_t index = 0; index < edit_count; index += 1U) {
        if (overshoot->data[index] > 0) {
            has_overshoot = true;
            break;
        }
    }
    if (!has_overshoot) {
        *out_texts = nullptr;
        *out_count = 0;
        return STATUS_OK;
    }

    void* raw_texts = nullptr;
    void* raw_spaces = nullptr;
    ExecStatus status = arena_alloc(frame, edit_count * (uint64_t)sizeof(ByteSlice), 8, &raw_texts);
    if (status == STATUS_OK) {
        status = arena_alloc(frame, DEDENT_SPACES_CAP, 1, &raw_spaces);
    }
    if (status != STATUS_OK) {
        return status;
    }

    core_memset(raw_spaces, ' ', DEDENT_SPACES_CAP);
    ByteSlice* texts = raw_texts;
    for (uint64_t index = 0; index < edit_count; index += 1U) {
        texts[index] = slice_from_parts(raw_spaces, overshoot->data[index]);
    }
    *out_texts = texts;
    *out_count = edit_count;
    return STATUS_OK;
}

/**
 * builds the shared indentation prefix slice for adding count indentation
 * levels in the focused buffer.
 *
 * @param ed active edit context, must not be null.
 * @param frame frame scratch arena, must not be null.
 * @param count number of indentation levels to insert.
 * @param out_text output indentation byte slice, must not be null.
 * @return success on completion, or an arena allocation error.
 */
[[nodiscard]] static ExecStatus build_indent_text(
    const EditCtx* ed,
    Arena* frame,
    uint32_t count,
    ByteSlice* out_text
) {
    assert(ed != nullptr);
    assert(frame != nullptr);
    assert(out_text != nullptr);

    const bool expand_tabs = ws_buffer_expandtab(ed->ws, ed->slot);
    const uint32_t tabstop = ed->view->cfg.tabstop;
    const uint64_t unit = expand_tabs ? ws_buffer_indent_width(ed->ws, ed->slot, tabstop) : 1U;
    const uint64_t length = min_u64(unit * count, INDENT_TEXT_CAP);
    void* raw = nullptr;
    const ExecStatus status = arena_alloc(frame, length, 1, &raw);
    if (status != STATUS_OK) {
        return status;
    }
    const uint8_t fill_byte = expand_tabs ? ' ' : '\t';
    core_memset(raw, fill_byte, length);
    *out_text = slice_from_parts(raw, length);
    return STATUS_OK;
}

/**
 * prepares replacement or insertion slices and sweeps collected line edits
 * inside an undo edit group.
 *
 * @param ed active edit context, must not be null.
 * @param dedent true to remove indentation, false to add indentation.
 * @param count number of indentation steps.
 * @param frame frame scratch arena, must not be null.
 * @param edits collected line edit spans, must not be null.
 * @param overshoot per-line overshoot counts for dedent, must not be null.
 * @return success on completion, or an allocation or sweep error.
 */
[[nodiscard]] static ExecStatus apply_indent_sweep(
    EditCtx* ed,
    bool dedent,
    uint32_t count,
    Arena* frame,
    SelectionSet* edits,
    const HeapBuf* overshoot
) {
    assert(ed != nullptr);
    assert(frame != nullptr);
    assert(edits != nullptr);
    assert(overshoot != nullptr);

    const ByteSlice* texts = nullptr;
    uint64_t text_count = 0;
    ByteSlice single_text = slice_empty();
    ExecStatus status = STATUS_OK;

    if (dedent) {
        status = build_dedent_texts(frame, sel_set_count(edits), overshoot, &texts, &text_count);
    } else {
        status = build_indent_text(ed, frame, count, &single_text);
        texts = &single_text;
        text_count = 1U;
    }
    if (status == STATUS_OK) {
        status = ed_group_begin(ed);
    }
    if (status == STATUS_OK) {
        const SelEditSpec spec = dedent ? (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }
                                        : (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP };
        status = ed_sweep_other(ed, edits, spec, texts, text_count);
    }
    if (status == STATUS_OK) {
        status = ed_changes_finish(ed, true, ASSOC_AFTER);
    }
    return status;
}

/**
 * indents or dedents every unique line touched by the active selections by the
 * configured indentation width inside one undo group.
 *
 * @param ed active edit context, must not be null.
 * @param dedent true to remove indentation, false to add indentation.
 * @param count number of indentation steps; zero is treated as one.
 * @param frame frame scratch arena for indentation buffers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_indent(EditCtx* ed, bool dedent, uint32_t count, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);

    const uint32_t steps = max_u32(count, 1U);
    SelectionSet* edits = nullptr;
    HeapBuf overshoot = { 0 };
    heap_buf_init(&overshoot);
    ExecStatus status = sel_set_create(allocator_heap(), &edits);
    if (status == STATUS_OK) {
        status = collect_line_edits(ed, dedent, steps, edits, &overshoot);
    }
    const bool has_edits = status == STATUS_OK && sel_set_count(edits) > 0;
    if (has_edits) {
        status = apply_indent_sweep(ed, dedent, steps, frame, edits, &overshoot);
    }
    sel_set_destroy(edits);
    heap_buf_destroy(&overshoot);

    if (!has_edits || status != STATUS_OK) {
        return status;
    }
    status = cells_for_empty(ed);
    if (status == STATUS_OK) {
        status = ed_group_commit(ed);
    }
    return status;
}

/**
 * walks backward or forward through the focused buffer's undo tree.
 *
 * @param ed active edit context, must not be null.
 * @param redo true to redo forward, false to undo backward.
 * @param count number of history steps; zero is treated as one.
 * @return success on completion, or an undo tree or remap error.
 */
[[nodiscard]] ExecStatus cmd_history(EditCtx* ed, bool redo, uint32_t count) {
    assert(ed != nullptr);

    return ed_history(ed, redo, max_u32(count, 1U));
}
