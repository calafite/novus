/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-30
 */
#include "command.h"
#include "workspace_internal.h"

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "edit_ops.h"
#include "editor.h"
#include "grammar/parse.h"
#include "insert.h"
#include "registers.h"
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

static constexpr u64 INDENT_TEXT_CAP = 4096;
static constexpr u64 DEDENT_SPACES_CAP = 256;

typedef struct {
    u64 line;
    u64 start;
    u64 row;
} RowPos;

typedef struct {
    const LayoutEnv* env;
    const Buffer* buffer;
    Scan* scan;
    bool down;
    bool extend;
    u64 steps;
} VisualStepCtx;

typedef struct {
    const EditCtx* edit;
    Scan* scan;
    Arena* frame;
    u64 reg_values;
    u64 sel_count;
    bool after;
} PasteCtx;

typedef struct {
    u64 offset;
    ByteSlice text;
} PasteEntry;

typedef struct {
    u64* offsets;
    ByteSlice* texts;
    u64 count;
    u64 primary;
} PastePlan;

typedef struct {
    Scan* scan;
    u32 tabstop;
    u64 allowed;
    SelectionSet* edits;
    ByteBuffer* overshoot;
} DedentCtx;

typedef struct {
    bool dedent;
    u32 count;
    Arena* frame;
    SelectionSet* edits;
    const ByteBuffer* overshoot;
} IndentPlan;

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
 * applies a cursor or selection motion across all active selections, extending
 * selections when in select mode.
 *
 * @param edit active edit context, must not be null.
 * @param kind motion kind to perform.
 * @param count repeat count; zero is treated as one.
 * @param target optional target byte slice for character search motions.
 * @return success on completion, or a motion or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_motion(EditCtx* edit, MotionKind kind, u32 count, ByteSlice target) {
    assert(edit != nullptr);

    const MotionCtx motion_ctx = editor_motion_ctx(edit);
    const MotionSpec spec = {
        .kind = kind,
        .count = max_u32(count, 1U),
        .extend = edit->ws->modal.mode == MODE_SELECT,
        .target = target,
    };
    return motion_apply(&motion_ctx, edit->view->sel, &edit->view->goals, spec);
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
    u64 count
) {
    assert(env != nullptr);
    assert(buffer != nullptr);
    assert(row_pos != nullptr);

    u64 remaining = count;
    const u64 line_count = buffer_line_count(buffer);
    while (true) {
        const u64 row_count = layout_visual_rows(env, row_pos->start);
        const u64 available = row_count - 1U - row_pos->row;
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
        TRY(buffer_line_start(buffer, row_pos->line, &row_pos->start));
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
    u64 count
) {
    assert(env != nullptr);
    assert(buffer != nullptr);
    assert(row_pos != nullptr);

    u64 remaining = count;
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
        TRY(buffer_line_start(buffer, row_pos->line, &row_pos->start));
        row_pos->row = layout_visual_rows(env, row_pos->start) - 1U;
    }
}

/**
 * steps one selection vertically by visual display rows and produces its
 * snapped or extended target selection.
 *
 * @param context visual row stepping parameters and layout state, must not be null.
 * @param selection input selection to step.
 * @param out_selection output updated selection, must not be null.
 * @return success on completion, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus visual_step_selection(
    const VisualStepCtx* context,
    Selection selection,
    Selection* out_selection
) {
    assert(context != nullptr);
    assert(out_selection != nullptr);

    const u64 cursor = scan_cursor(context->scan, selection);
    RowPos row_pos = { 0 };
    TRY(buffer_line_at(context->buffer, cursor, &row_pos.line, &row_pos.start));

    const VisualPos visual = layout_to_visual(context->env, row_pos.start, cursor);
    row_pos.row = visual.row;
    if (context->down) {
        TRY(rows_down(context->env, context->buffer, &row_pos, context->steps));
    } else {
        TRY(rows_up(context->env, context->buffer, &row_pos, context->steps));
    }

    u64 target = layout_to_byte(context->env, row_pos.start, row_pos.row, visual.col);
    ScanLine line = { 0 };
    scan_line_at(context->scan, row_pos.line, &line);
    if (target >= line.content_end && line.content_end > line.start) {
        target = scan_prev_boundary(context->scan, line.content_end);
    }
    target = scan_snap(context->scan, target);
    if (context->extend) {
        *out_selection =
            scan_place(context->scan, scan_extend_anchor(context->scan, selection), target);
    } else {
        *out_selection = scan_cell(context->scan, target);
    }
    return STATUS_OK;
}

/**
 * moves each selection cursor up or down by wrapped visual display rows and
 * resets goal columns after normalization.
 *
 * @param edit active edit context, must not be null.
 * @param down true to move down, false to move up.
 * @param count number of visual rows to move; zero is treated as one.
 * @return success on completion, or a buffer or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_visual_rows(EditCtx* edit, bool down, u32 count) {
    assert(edit != nullptr);

    const LayoutEnv env = editor_layout_env(edit);
    Scan scan = { 0 };
    scan_init(&scan, edit->buf);
    const VisualStepCtx ctx = {
        .env = &env,
        .buffer = edit->buf,
        .scan = &scan,
        .down = down,
        .extend = edit->ws->modal.mode == MODE_SELECT,
        .steps = max_u32(count, 1U),
    };
    Selection* items = sel_set_items_mut(edit->view->sel);
    const u64 total = sel_set_count(edit->view->sel);

    for (u64 index = 0; index < total; index += 1U) {
        TRY(visual_step_selection(&ctx, items[index], &items[index]));
    }
    TRY(scan.status);
    TRY(sel_set_normalize(edit->view->sel));
    return ed_reset_goals(edit);
}

/**
 * selects the entire contents of the focused buffer and resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_select_all(EditCtx* edit) {
    assert(edit != nullptr);

    TRY(sel_select_all(edit->buf, edit->view->sel));
    return ed_reset_goals(edit);
}

/**
 * collapses every selection in the focused view to its single cursor cell and
 * resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_collapse(EditCtx* edit) {
    assert(edit != nullptr);

    TRY(sel_collapse_cursor(edit->buf, edit->view->sel));
    return ed_reset_goals(edit);
}

/**
 * discards all secondary selections, keeping only the primary selection, and
 * resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_keep_primary(EditCtx* edit) {
    assert(edit != nullptr);

    TRY(sel_keep_primary(edit->view->sel));
    return ed_reset_goals(edit);
}

/**
 * swaps the anchor and head of every active selection.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_flip(EditCtx* edit) {
    assert(edit != nullptr);

    return sel_set_flip(edit->view->sel);
}

/**
 * copies each active selection onto adjacent lines above or below at matching
 * display columns and resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @param down true to copy downward, false to copy upward.
 * @param count number of lines to copy onto; zero is treated as one.
 * @return success on completion, or a selection copy or goal update error.
 */
[[nodiscard]] ExecStatus cmd_copy_lines(EditCtx* edit, bool down, u32 count) {
    assert(edit != nullptr);

    const MotionCtx motion_ctx = editor_motion_ctx(edit);
    SelCopyDir direction = SEL_COPY_UP;
    if (down) {
        direction = SEL_COPY_DOWN;
    }
    TRY(sel_copy_line(&motion_ctx, edit->view->sel, direction, max_u32(count, 1U)));
    return ed_reset_goals(edit);
}

/**
 * moves or extends selections to the matching delimiter for each cursor and
 * resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a bracket search or goal update error.
 */
[[nodiscard]] ExecStatus cmd_match_bracket(EditCtx* edit) {
    assert(edit != nullptr);

    const bool extend = edit->ws->modal.mode == MODE_SELECT;
    TRY(textobj_match_bracket(edit->buf, edit->view->sel, extend));
    return ed_reset_goals(edit);
}

/**
 * map a text-object key scalar to its corresponding grammar AST object kind.
 *
 * @param key unicode scalar pressed after mi or ma.
 * @param out_kind output receiving the matching grammar object kind.
 * @return true when key names a supported AST text object.
 */
[[nodiscard]] static bool ast_obj_from_char(u32 key, GrammarObjKind* out_kind) {
    assert(out_kind != nullptr);

    if (key == 'f') {
        *out_kind = GRAMMAR_OBJ_FUNCTION;
        return true;
    }
    if (key == 'c') {
        *out_kind = GRAMMAR_OBJ_CLASS;
        return true;
    }
    if (key == 'a') {
        *out_kind = GRAMMAR_OBJ_PARAMETER;
        return true;
    }
    return false;
}

/**
 * push one AST selection expansion step onto the bounded per-view stack.
 *
 * @param hist per-view AST selection history stack, must not be null.
 * @param prev selection before expansion.
 * @param after byte range produced by expansion.
 */
static void ast_hist_push(AstHist* hist, Selection prev, ByteRange after) {
    assert(hist != nullptr);

    if (hist->len >= AST_HIST_CAP) {
        core_memmove(
            &hist->items[0], &hist->items[1],
            static_cast(u64, AST_HIST_CAP - 1U) * static_cast(u64, sizeof(AstHistEntry))
        );
        hist->len = AST_HIST_CAP - 1U;
    }
    hist->items[hist->len] = (AstHistEntry){ .prev = prev, .after = after };
    hist->len += 1U;
}

/**
 * replace the primary selection in edit's view, normalize, and reset goals.
 *
 * @param edit active edit context, must not be null.
 * @param next replacement selection for the primary slot.
 * @return success on completion, or a normalization or goal update error.
 */
[[nodiscard]] static ExecStatus replace_primary(EditCtx* edit, Selection next) {
    assert(edit != nullptr);

    Selection* items = sel_set_items_mut(edit->view->sel);
    items[sel_set_primary_index(edit->view->sel)] = next;
    TRY(sel_set_normalize(edit->view->sel));
    return ed_reset_goals(edit);
}

/**
 * select the enclosing or interior AST text object of kind for each selection.
 *
 * @param edit active edit context, must not be null.
 * @param kind syntax node category to select.
 * @param around true for around selection, false for interior selection.
 * @return success on completion or when no tree is active, or a normalize error.
 */
[[nodiscard]] static ExecStatus cmd_ast_textobj(EditCtx* edit, GrammarObjKind kind, bool around) {
    assert(edit != nullptr);

    if (!grammar_parse_has_tree(edit->slot->gparse)) {
        return STATUS_OK;
    }
    Selection* items = sel_set_items_mut(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);
    bool matched = false;
    for (u64 index = 0U; index < count; index += 1U) {
        ByteRange target = { 0 };
        if (grammar_parse_textobject(
                edit->slot->gparse, sel_start(items[index]), kind, around, &target
            )) {
            items[index] =
                sel_from_range(target.start.raw, target.end.raw, sel_is_forward(items[index]));
            matched = true;
        }
    }
    if (!matched) {
        return STATUS_OK;
    }
    TRY(sel_set_normalize(edit->view->sel));
    return ed_reset_goals(edit);
}

/**
 * selects an inner or outer text object around each active cursor and resets
 * goal columns.
 *
 * @param edit active edit context, must not be null.
 * @param key unicode scalar identifying the text object.
 * @param around true for around selection, false for inner selection.
 * @param count nesting count; zero is treated as one.
 * @return success on completion or unknown key, or an internal selection error.
 */
[[nodiscard]] ExecStatus cmd_textobj(EditCtx* edit, u32 key, bool around, u32 count) {
    assert(edit != nullptr);

    GrammarObjKind ast_kind = GRAMMAR_OBJ_FUNCTION;
    if (ast_obj_from_char(key, &ast_kind)) {
        return cmd_ast_textobj(edit, ast_kind, around);
    }
    TextObjSpec spec = { 0 };
    if (!textobj_from_char(key, &spec)) {
        ws_set_error(edit->ws, "unknown text object");
        return STATUS_OK;
    }
    spec.around = around;
    spec.count = max_u32(count, 1U);
    TRY(textobj_select(edit->buf, edit->view->sel, spec));
    return ed_reset_goals(edit);
}

/**
 * expands the primary selection to its smallest strictly enclosing AST node
 * and records the prior selection on the per-view AST history stack.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion or when no tree or enclosing node exists.
 */
[[nodiscard]] ExecStatus cmd_ast_expand(EditCtx* edit) {
    assert(edit != nullptr);

    if (!grammar_parse_has_tree(edit->slot->gparse)) {
        return STATUS_OK;
    }
    const Selection current = sel_set_primary(edit->view->sel);
    const ByteRange cur_range = sel_range(current);
    AstHist* hist = &edit->view->ast_hist;
    if (hist->len > 0U && !byte_range_eq(cur_range, hist->items[hist->len - 1U].after)) {
        hist->len = 0U;
    }
    ByteRange next_range = { 0 };
    if (!grammar_parse_node_enclosing(edit->slot->gparse, cur_range, &next_range)) {
        return STATUS_OK;
    }
    ast_hist_push(hist, current, next_range);
    const Selection next =
        sel_from_range(next_range.start.raw, next_range.end.raw, sel_is_forward(current));
    return replace_primary(edit, next);
}

/**
 * restores the prior AST selection from the per-view history stack when it
 * matches the current selection, or shrinks to the first named child node.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion or when no tree or child node exists.
 */
[[nodiscard]] ExecStatus cmd_ast_shrink(EditCtx* edit) {
    assert(edit != nullptr);

    const Selection current = sel_set_primary(edit->view->sel);
    const ByteRange cur_range = sel_range(current);
    AstHist* hist = &edit->view->ast_hist;
    if (hist->len > 0U) {
        const AstHistEntry top = hist->items[hist->len - 1U];
        if (byte_range_eq(cur_range, top.after)) {
            hist->len -= 1U;
            return replace_primary(edit, top.prev);
        }
        hist->len = 0U;
    }
    if (!grammar_parse_has_tree(edit->slot->gparse)) {
        return STATUS_OK;
    }
    ByteRange child_range = { 0 };
    if (!grammar_parse_node_child(edit->slot->gparse, cur_range, &child_range)) {
        return STATUS_OK;
    }
    const Selection next =
        sel_from_range(child_range.start.raw, child_range.end.raw, sel_is_forward(current));
    return replace_primary(edit, next);
}

/**
 * moves or extends the primary selection to the start of the next or previous
 * AST node matching kind, quietly doing nothing when no tree is active.
 *
 * @param edit active edit context, must not be null.
 * @param kind syntax node category to seek.
 * @param forward true to search forward, false to search backward.
 * @return success on completion or when no matching node exists.
 */
[[nodiscard]] ExecStatus cmd_ast_goto(EditCtx* edit, GrammarObjKind kind, bool forward) {
    assert(edit != nullptr);

    if (!grammar_parse_has_tree(edit->slot->gparse)) {
        return STATUS_OK;
    }
    const Selection current = sel_set_primary(edit->view->sel);
    ByteRange target = { 0 };
    if (!grammar_parse_next_node(edit->slot->gparse, current.head, kind, forward, &target)) {
        return STATUS_OK;
    }
    if (edit->ws->modal.mode == MODE_SELECT) {
        return replace_primary(edit, sel_extend(current, target.start.raw));
    }
    TRY(sel_set_assign_single(edit->view->sel, sel_point(target.start.raw)));
    return ed_reset_goals(edit);
}

/**
 * translates surround operation status into user feedback messages and syncs
 * workspace change sets and layout state when the buffer changed.
 *
 * @param edit active edit context, must not be null.
 * @param before undo tree head before the surround operation.
 * @param after undo tree head after the surround operation.
 * @param status status returned by the underlying surround edit.
 * @return success on completion or user-facing error notice, or a fatal error.
 */
[[nodiscard]] static ExecStatus finish_surround(
    EditCtx* edit,
    UndoId before,
    UndoId after,
    ExecStatus status
) {
    assert(edit != nullptr);

    switch (status) {
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(edit->ws, "no surrounding pair");
        return STATUS_OK;
    case STATUS_ERR_INVALID:
        ws_set_error(edit->ws, "surround needs an ASCII bracket or quote");
        return STATUS_OK;
    case STATUS_ERR_OOM:
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
    case STATUS_ERR_CONFLICT:
    case STATUS_ERR_UNSUPPORTED:
        return status;
    case STATUS_OK:
        break;
    }

    if (undo_id_eq(before, after)) {
        change_set_clear(session_changes(edit->ws->session));
    } else {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(edit->buf), after);
        ChangeSet* cloned = nullptr;
        TRY(change_set_clone(edit->ws->allocator, undo_node_changes(node), &cloned));
        session_replace_changes(edit->ws->session, cloned);
    }
    return ed_changes_finish(edit, false, ASSOC_AFTER);
}

/**
 * wraps every active selection with the delimiter pair corresponding to key.
 *
 * @param edit active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar selecting the pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_add(EditCtx* edit, u32 key) {
    assert(edit != nullptr);
    assert(!edit->slot->group_open);

    const UndoId before = undo_tree_current(buffer_undo_tree(edit->buf));
    UndoId after = before;
    const ExecStatus status = surround_add(edit->buf, edit->view->sel, key, &after);
    return finish_surround(edit, before, after, status);
}

/**
 * removes the nearest enclosing delimiter pair matching key around every
 * active selection.
 *
 * @param edit active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar identifying the pair to remove.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_delete(EditCtx* edit, u32 key) {
    assert(edit != nullptr);
    assert(!edit->slot->group_open);

    const UndoId before = undo_tree_current(buffer_undo_tree(edit->buf));
    UndoId after = before;
    const ExecStatus status = surround_delete(edit->buf, edit->view->sel, key, &after);
    return finish_surround(edit, before, after, status);
}

/**
 * replaces the nearest enclosing delimiter pair matching the source key with
 * the pair matching the target key around every active selection.
 *
 * @param edit active edit context, must not be null and must not have an open edit group.
 * @param from_key ASCII delimiter scalar of the existing pair.
 * @param to_key ASCII delimiter scalar of the replacement pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_replace(EditCtx* edit, u32 from_key, u32 to_key) {
    assert(edit != nullptr);
    assert(!edit->slot->group_open);

    const UndoId before = undo_tree_current(buffer_undo_tree(edit->buf));
    UndoId after = before;
    const ExecStatus status =
        surround_replace(edit->buf, edit->view->sel, from_key, to_key, &after);
    return finish_surround(edit, before, after, status);
}

/**
 * reads the bytes covered by each active selection into a register slot.
 *
 * @param edit active edit context, must not be null.
 * @param slot destination register slot, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] static ExecStatus gather_selected_text(const EditCtx* edit, RegSlot* slot) {
    assert(edit != nullptr);
    assert(slot != nullptr);

    ByteBuffer* scratch = nullptr;
    ExecStatus status = byte_buffer_create(edit->ws->allocator, 0, &scratch);
    const Selection* items = sel_set_items(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);

    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        const u64 length = sel_len(items[index]);
        TRY_CLEANUP(byte_buffer_resize(scratch, length));
        if (length > 0) {
            TRY_CLEANUP(buffer_read(
                edit->buf, sel_start(items[index]), length, byte_buffer_mutable_data(scratch)
            ));
        }
        TRY_CLEANUP(reg_slot_push(slot, byte_buffer_slice(scratch)));
    }
cleanup:
    byte_buffer_destroy(scratch);
    return status;
}

/**
 * joins all values in a register slot with newlines, wraps them in an OSC 52
 * clipboard sequence, and appends it to workspace terminal output.
 *
 * @param edit active edit context, must not be null.
 * @param slot register slot containing yanked entries, must not be null.
 * @return success on completion, or an allocation or encoding error.
 */
[[nodiscard]] static ExecStatus emit_clipboard(EditCtx* edit, const RegSlot* slot) {
    assert(edit != nullptr);
    assert(slot != nullptr);

    ByteBuffer* joined = nullptr;
    ByteBuffer* sequence = nullptr;
    ExecStatus status = byte_buffer_create(edit->ws->allocator, 0, &joined);
    if (status == STATUS_OK) {
        status = byte_buffer_create(edit->ws->allocator, 0, &sequence);
    }
    if (status != STATUS_OK) {
        goto cleanup;
    }

    const u64 count = reg_slot_count(slot);
    const ByteSlice newline = SLICE_LIT("\n");
    for (u64 index = 0; index < count; index += 1U) {
        const ByteSlice value = reg_slot_value(slot, index);
        TRY_CLEANUP(byte_buffer_append(joined, value));
        if (index + 1U < count) {
            TRY_CLEANUP(byte_buffer_append(joined, newline));
        }
    }
    TRY_CLEANUP(osc52_build_copy(byte_buffer_slice(joined), sequence));
    TRY_CLEANUP(ensure_buf(&edit->ws->output, edit->ws->allocator));
    status = byte_buffer_append(edit->ws->output, byte_buffer_slice(sequence));

cleanup:
    byte_buffer_destroy(joined);
    byte_buffer_destroy(sequence);
    return status;
}

/**
 * commits a populated register slot to the active workspace register and emits
 * an OSC 52 sequence when writing to the clipboard register, or when a plain
 * copy goes to the default register and the clipboard option is on.
 *
 * @param edit active edit context, must not be null.
 * @param slot populated register slot to commit, must not be null.
 * @param copies true for a yank, false when the text is also deleted.
 * @return success on completion, or a clipboard encoding error.
 */
[[nodiscard]] static ExecStatus store_yank(EditCtx* edit, RegSlot* slot, bool copies) {
    assert(edit != nullptr);
    assert(slot != nullptr);

    const RegId reg = edit->ws->modal.reg;
    const bool shared = copies && ws_options(edit->ws)->ui.clipboard && reg_id_eq(reg, REG_DEFAULT);
    if (shared || reg_id_eq(reg, REG_CLIPBOARD)) {
        TRY(emit_clipboard(edit, slot));
    }
    reg_commit(&edit->ws->regs, edit->ws->modal.reg, slot);
    return STATUS_OK;
}

/**
 * yanks every active selection into the active workspace register.
 *
 * @param edit active edit context, must not be null.
 * @param copies true for a yank, false when the text is also deleted.
 * @return success on completion, or a read, allocation, or clipboard error.
 */
[[nodiscard]] static ExecStatus yank_selections(EditCtx* edit, bool copies) {
    assert(edit != nullptr);

    RegSlot slot = { 0 };
    reg_slot_init(&slot, edit->ws->allocator);
    ExecStatus status = gather_selected_text(edit, &slot);
    if (status == STATUS_OK) {
        status = store_yank(edit, &slot, copies);
    }
    reg_slot_destroy(&slot);
    return status;
}

/**
 * copies all active selections into the active register and posts a status
 * message.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] ExecStatus cmd_yank(EditCtx* edit) {
    assert(edit != nullptr);

    TRY(yank_selections(edit, true));
    const char* message = "yanked selections";
    if (sel_set_count(edit->view->sel) == 1) {
        message = "yanked 1 selection";
    }
    ws_set_message(edit->ws, message);
    return STATUS_OK;
}

/**
 * yanks all active selections into the active register, deletes their text
 * inside one undo group, and collapses selections to cursor cells.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_delete(EditCtx* edit) {
    assert(edit != nullptr);

    TRY(yank_selections(edit, false));
    TRY(ed_group_begin(edit));
    TRY(ed_sweep(edit, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0));
    TRY(sel_collapse_cursor(edit->buf, edit->view->sel));
    return ed_group_commit(edit);
}

/**
 * yanks all active selections into the active register, deletes their text
 * inside an open edit group, and resumes insert mode.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_change(EditCtx* edit) {
    assert(edit != nullptr);

    TRY(yank_selections(edit, false));
    TRY(ed_group_begin(edit));
    TRY(ed_sweep(edit, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0));
    ins_resume(edit);
    return STATUS_OK;
}

/**
 * expands any empty point selections into single grapheme cells and normalizes
 * the selection set.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a scan or normalization error.
 */
[[nodiscard]] static ExecStatus cells_for_empty(EditCtx* edit) {
    assert(edit != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, edit->buf);
    Selection* items = sel_set_items_mut(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        if (sel_is_empty(items[index])) {
            items[index] = scan_cell(&scan, scan_snap(&scan, items[index].head));
        }
    }
    TRY(scan.status);
    return sel_set_normalize(edit->view->sel);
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
 * @param context paste planning context holding edit, scanner, and arena state, must not be null.
 * @param selection target selection for this entry.
 * @param sel_index zero-based index of the selection.
 * @param out_entry output insertion offset and byte slice, must not be null.
 * @return success on completion, or an arena allocation error.
 */
[[nodiscard]] static ExecStatus paste_entry_for(
    const PasteCtx* context,
    Selection selection,
    u64 sel_index,
    PasteEntry* out_entry
) {
    assert(context != nullptr);
    assert(out_entry != nullptr);

    u64 reg_index = 0;
    if (context->reg_values == context->sel_count) {
        reg_index = sel_index;
    }
    ByteSlice value = reg_value(&context->edit->ws->regs, context->edit->ws->modal.reg, reg_index);
    u64 offset = sel_start(selection);
    if (context->after) {
        offset = sel_end(selection);
    }

    if (ends_with_newline(value)) {
        u64 probe = offset;
        if (context->after && sel_len(selection) > 0) {
            probe = offset - 1U;
        }
        ScanLine line = { 0 };
        scan_line_at(context->scan, scan_line_of(context->scan, probe), &line);
        offset = line.start;
        if (context->after) {
            offset = line.end;
        }
        const bool needs_leading_lf = context->after && line.end == line.content_end;
        if (needs_leading_lf) {
            void* joined = nullptr;
            TRY(arena_alloc(context->frame, value.len, 1, &joined));
            u8* bytes = joined;
            bytes[0] = '\n';
            core_memcpy(bytes + 1, value.ptr, value.len - 1U);
            value = slice_from_parts(bytes, value.len);
        }
    }

    out_entry->offset = offset;
    out_entry->text = value;
    return STATUS_OK;
}

/**
 * builds sorted, deduplicated paste insertion points and slices across all
 * active selections while tracking the primary paste target.
 *
 * @param edit active edit context, must not be null.
 * @param after true to paste after each selection, false to paste before.
 * @param frame frame scratch arena for plan arrays, must not be null.
 * @param plan output paste plan, must not be null.
 * @return success on completion, or an allocation or buffer scan error.
 */
[[nodiscard]] static ExecStatus plan_paste(
    const EditCtx* edit,
    bool after,
    Arena* frame,
    PastePlan* plan
) {
    assert(edit != nullptr);
    assert(frame != nullptr);
    assert(plan != nullptr);

    const u64 sel_count = sel_set_count(edit->view->sel);
    void* raw_offsets = nullptr;
    void* raw_texts = nullptr;
    TRY(arena_alloc(frame, sel_count * static_cast(u64, sizeof(u64)), 8, &raw_offsets));
    TRY(arena_alloc(frame, sel_count * static_cast(u64, sizeof(ByteSlice)), 8, &raw_texts));

    plan->offsets = raw_offsets;
    plan->texts = raw_texts;
    plan->count = 0;

    Scan scan = { 0 };
    scan_init(&scan, edit->buf);
    const PasteCtx ctx = {
        .edit = edit,
        .scan = &scan,
        .frame = frame,
        .reg_values = reg_count(&edit->ws->regs, edit->ws->modal.reg),
        .sel_count = sel_count,
        .after = after,
    };
    const Selection* items = sel_set_items(edit->view->sel);
    const u64 primary_index = sel_set_primary_index(edit->view->sel);

    for (u64 index = 0; index < sel_count; index += 1U) {
        PasteEntry entry = { 0 };
        TRY(paste_entry_for(&ctx, items[index], index, &entry));
        if (plan->count > 0) {
            entry.offset = max_u64(entry.offset, plan->offsets[plan->count - 1U]);
        }
        const bool duplicate = plan->count > 0 && plan->offsets[plan->count - 1U] == entry.offset;
        if (duplicate) {
            if (index == primary_index) {
                plan->primary = plan->count - 1U;
            }
            continue;
        }
        if (index == primary_index) {
            plan->primary = plan->count;
        }
        plan->offsets[plan->count] = entry.offset;
        plan->texts[plan->count] = entry.text;
        plan->count += 1U;
    }
    return scan.status;
}

/**
 * pastes values from the active register before or after each selection inside
 * one undo group.
 *
 * @param edit active edit context, must not be null.
 * @param after true to paste after each selection, false to paste before.
 * @param frame frame scratch arena for paste planning arrays, must not be null.
 * @return success on completion or empty register notice, or an edit error.
 */
[[nodiscard]] ExecStatus cmd_paste(EditCtx* edit, bool after, Arena* frame) {
    assert(edit != nullptr);
    assert(frame != nullptr);

    if (reg_count(&edit->ws->regs, edit->ws->modal.reg) == 0) {
        ws_set_error(edit->ws, "register is empty");
        return STATUS_OK;
    }
    PastePlan plan = { 0 };
    TRY(plan_paste(edit, after, frame, &plan));

    SelectionSet* points = nullptr;
    ExecStatus status = sel_set_create(edit->ws->allocator, &points);
    if (status != STATUS_OK) {
        goto cleanup;
    }
    for (u64 index = 0; index < plan.count; index += 1U) {
        TRY_CLEANUP(sel_set_push(points, sel_point(plan.offsets[index])));
    }
    if (plan.count > 0U) {
        sel_set_set_primary(points, plan.primary);
    }
    TRY_CLEANUP(ed_group_begin(edit));
    TRY_CLEANUP(ed_sweep_other(
        edit, points, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_COVER }, plan.texts,
        plan.count
    ));
    ed_swap_set(edit, &points);
    TRY_CLEANUP(ed_changes_finish(edit, false, ASSOC_AFTER));
    sel_set_destroy(points);
    points = nullptr;
    TRY(cells_for_empty(edit));
    return ed_group_commit(edit);

cleanup:
    sel_set_destroy(points);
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
    ByteBuffer* scratch
) {
    assert(scan != nullptr);
    assert(scratch != nullptr);

    byte_buffer_clear(scratch);
    const u64 end = sel_end(selection);
    u64 offset = sel_start(selection);
    ScanUnit unit = { 0 };

    while (offset < end) {
        if (!scan_unit_at(scan, offset, &unit)) {
            break;
        }
        ByteSlice keep = replacement;
        if (scan_is_eol(unit)) {
            keep = scan_unit_bytes(scan, unit);
        }
        TRY(byte_buffer_append(scratch, keep));
        offset = unit.end;
    }
    return STATUS_OK;
}

/**
 * constructs per-selection replacement strings inside a temporary register slot.
 *
 * @param edit active edit context, must not be null.
 * @param replacement UTF-8 replacement bytes for each non-EOL unit.
 * @param texts destination slot receiving one string per selection, must not be null.
 * @return success on completion, or a buffer scan or allocation error.
 */
[[nodiscard]] static ExecStatus build_replacements(
    const EditCtx* edit,
    ByteSlice replacement,
    RegSlot* texts
) {
    assert(edit != nullptr);
    assert(texts != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, edit->buf);
    ByteBuffer* scratch = nullptr;
    ExecStatus status = byte_buffer_create(edit->ws->allocator, 0, &scratch);
    const Selection* items = sel_set_items(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);

    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        TRY_CLEANUP(append_replacement_for(&scan, items[index], replacement, scratch));
        TRY_CLEANUP(reg_slot_push(texts, byte_buffer_slice(scratch)));
    }
    if (status == STATUS_OK) {
        status = scan.status;
    }

cleanup:
    byte_buffer_destroy(scratch);
    return status;
}

/**
 * replaces every non-EOL grapheme inside each active selection with the given
 * replacement text while preserving existing line endings.
 *
 * @param edit active edit context, must not be null.
 * @param replacement UTF-8 replacement bytes for each character.
 * @param frame frame scratch arena for replacement slice pointers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_replace(EditCtx* edit, ByteSlice replacement, Arena* frame) {
    assert(edit != nullptr);
    assert(frame != nullptr);

    RegSlot texts = { 0 };
    reg_slot_init(&texts, edit->ws->allocator);
    ExecStatus status = build_replacements(edit, replacement, &texts);
    if (status != STATUS_OK) {
        goto cleanup;
    }

    const u64 count = sel_set_count(edit->view->sel);
    void* raw = nullptr;
    TRY_CLEANUP(arena_alloc(frame, count * static_cast(u64, sizeof(ByteSlice)), 8, &raw));
    ByteSlice* slices = raw;
    for (u64 index = 0; index < count; index += 1U) {
        slices[index] = reg_slot_value(&texts, index);
    }
    TRY_CLEANUP(ed_group_begin(edit));
    TRY_CLEANUP(ed_sweep(edit, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, slices, count));
    status = ed_group_commit(edit);

cleanup:
    reg_slot_destroy(&texts);
    return status;
}

/**
 * records the leading whitespace range to remove on one line during dedent,
 * along with any overshoot spaces needed when splitting a tab.
 *
 * @param context dedent scanner parameters and output collections, must not be null.
 * @param line scanned metadata for the target line.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus collect_dedent_line(DedentCtx* context, ScanLine line) {
    assert(context != nullptr);
    assert(context->tabstop > 0);

    u64 column = 0;
    u64 offset = line.start;
    u8 byte = 0;
    u8 overshoot_bytes = 0;

    while (offset < line.content_end) {
        if (!scan_byte(context->scan, offset, &byte)) {
            break;
        }
        if (byte != ' ' && byte != '\t') {
            break;
        }
        u64 advance = context->tabstop - (column % context->tabstop);
        if (byte == ' ') {
            advance = 1U;
        }
        if (column + advance > context->allowed) {
            if (byte == '\t' && column < context->allowed) {
                overshoot_bytes = narrow_u8(column + advance - context->allowed);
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
    TRY(sel_set_push(context->edits, sel_from_range(line.start, offset, true)));
    return byte_buffer_append(context->overshoot, slice_from_parts(&overshoot_bytes, 1));
}

/**
 * gathers one edit span per unique buffer line touched by any active
 * selection for an indent or dedent sweep.
 *
 * @param edit active edit context, must not be null.
 * @param dedent true for dedent spans, false for indent insertion points.
 * @param count number of indentation levels.
 * @param edits destination selection set of line edits, must not be null.
 * @param overshoot destination array of per-line overshoot space counts, must not be null.
 * @return success on completion, or a buffer scan or allocation error.
 */
[[nodiscard]] static ExecStatus collect_line_edits(
    const EditCtx* edit,
    bool dedent,
    u32 count,
    SelectionSet* edits,
    ByteBuffer* overshoot
) {
    assert(edit != nullptr);
    assert(edits != nullptr);
    assert(overshoot != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, edit->buf);
    const u32 tabstop = edit->view->cfg.tabstop;
    const u64 allowed = static_cast(u64, count) * ws_indent_width(edit->ws, edit->slot, tabstop);
    DedentCtx dedent_ctx = {
        .scan = &scan,
        .tabstop = tabstop,
        .allowed = allowed,
        .edits = edits,
        .overshoot = overshoot,
    };
    const Selection* items = sel_set_items(edit->view->sel);
    const u64 total = sel_set_count(edit->view->sel);
    u64 next_line = 0;

    for (u64 index = 0; index < total; index += 1U) {
        const u64 first = scan_line_of(&scan, sel_start(items[index]));
        u64 last = first;
        if (sel_len(items[index]) > 0) {
            last = scan_line_of(&scan, sel_end(items[index]) - 1U);
        }
        for (u64 line_index = max_u64(first, next_line); line_index <= last; line_index += 1U) {
            ScanLine line = { 0 };
            scan_line_at(&scan, line_index, &line);
            if (dedent) {
                TRY(collect_dedent_line(&dedent_ctx, line));
            } else if (line.content_end > line.start) {
                TRY(sel_set_push(edits, sel_point(line.start)));
            }
        }
        next_line = max_u64(next_line, last + 1U);
    }
    return scan.status;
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
    u64 edit_count,
    const ByteBuffer* overshoot,
    const ByteSlice** out_texts,
    u64* out_count
) {
    assert(frame != nullptr);
    assert(overshoot != nullptr);
    assert(out_texts != nullptr);
    assert(out_count != nullptr);

    const u8* overshoot_data = byte_buffer_data(overshoot);
    bool has_overshoot = false;
    for (u64 index = 0; index < edit_count; index += 1U) {
        if (overshoot_data[index] > 0) {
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
    TRY(arena_alloc(frame, edit_count * static_cast(u64, sizeof(ByteSlice)), 8, &raw_texts));
    TRY(arena_alloc(frame, DEDENT_SPACES_CAP, 1, &raw_spaces));

    core_memset(raw_spaces, ' ', DEDENT_SPACES_CAP);
    ByteSlice* texts = raw_texts;
    for (u64 index = 0; index < edit_count; index += 1U) {
        texts[index] = slice_from_parts(raw_spaces, overshoot_data[index]);
    }
    *out_texts = texts;
    *out_count = edit_count;
    return STATUS_OK;
}

/**
 * builds the shared indentation prefix slice for adding count indentation
 * levels in the focused buffer.
 *
 * @param edit active edit context, must not be null.
 * @param frame frame scratch arena, must not be null.
 * @param count number of indentation levels to insert.
 * @param out_text output indentation byte slice, must not be null.
 * @return success on completion, or an arena allocation error.
 */
[[nodiscard]] static ExecStatus build_indent_text(
    const EditCtx* edit,
    Arena* frame,
    u32 count,
    ByteSlice* out_text
) {
    assert(edit != nullptr);
    assert(frame != nullptr);
    assert(out_text != nullptr);

    const bool expand_tabs = ws_buffer_expandtab(edit->ws, edit->slot);
    const u32 tabstop = edit->view->cfg.tabstop;
    u64 unit = 1U;
    if (expand_tabs) {
        unit = ws_indent_width(edit->ws, edit->slot, tabstop);
    }
    const u64 length = min_u64(unit * count, INDENT_TEXT_CAP);
    void* raw = nullptr;
    TRY(arena_alloc(frame, length, 1, &raw));
    u8 fill_byte = '\t';
    if (expand_tabs) {
        fill_byte = ' ';
    }
    core_memset(raw, fill_byte, length);
    *out_text = slice_from_parts(raw, length);
    return STATUS_OK;
}

/**
 * prepares replacement or insertion slices and sweeps collected line edits
 * inside an undo edit group.
 *
 * @param edit active edit context, must not be null.
 * @param plan indentation direction, count, arena, edits, and overshoot data, must not be null.
 * @return success on completion, or an allocation or sweep error.
 */
[[nodiscard]] static ExecStatus apply_indent_sweep(EditCtx* edit, const IndentPlan* plan) {
    assert(edit != nullptr);
    assert(plan != nullptr);
    assert(plan->frame != nullptr);
    assert(plan->edits != nullptr);
    assert(plan->overshoot != nullptr);

    const ByteSlice* texts = nullptr;
    u64 text_count = 0;
    ByteSlice single_text = slice_empty();

    if (plan->dedent) {
        TRY(build_dedent_texts(
            plan->frame, sel_set_count(plan->edits), plan->overshoot, &texts, &text_count
        ));
    } else {
        TRY(build_indent_text(edit, plan->frame, plan->count, &single_text));
        texts = &single_text;
        text_count = 1U;
    }
    TRY(ed_group_begin(edit));
    SelEditSpec spec = { SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP };
    if (plan->dedent) {
        spec = (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER };
    }
    TRY(ed_sweep_other(edit, plan->edits, spec, texts, text_count));
    return ed_changes_finish(edit, true, ASSOC_AFTER);
}

/**
 * indents or dedents every unique line touched by the active selections by the
 * configured indentation width inside one undo group.
 *
 * @param edit active edit context, must not be null.
 * @param dedent true to remove indentation, false to add indentation.
 * @param count number of indentation steps; zero is treated as one.
 * @param frame frame scratch arena for indentation buffers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_indent(EditCtx* edit, bool dedent, u32 count, Arena* frame) {
    assert(edit != nullptr);
    assert(frame != nullptr);

    const u32 steps = max_u32(count, 1U);
    SelectionSet* edits = nullptr;
    ByteBuffer* overshoot = nullptr;
    ExecStatus status = byte_buffer_create(edit->ws->allocator, 0, &overshoot);
    if (status == STATUS_OK) {
        status = sel_set_create(edit->ws->allocator, &edits);
    }
    if (status == STATUS_OK) {
        status = collect_line_edits(edit, dedent, steps, edits, overshoot);
    }
    const bool has_edits = status == STATUS_OK && sel_set_count(edits) > 0;
    if (has_edits) {
        const IndentPlan plan = {
            .dedent = dedent,
            .count = steps,
            .frame = frame,
            .edits = edits,
            .overshoot = overshoot,
        };
        status = apply_indent_sweep(edit, &plan);
    }
    sel_set_destroy(edits);
    byte_buffer_destroy(overshoot);

    if (!has_edits || status != STATUS_OK) {
        return status;
    }
    TRY(cells_for_empty(edit));
    return ed_group_commit(edit);
}

/**
 * walks backward or forward through the focused buffer's undo tree.
 *
 * @param edit active edit context, must not be null.
 * @param redo true to redo forward, false to undo backward.
 * @param count number of history steps; zero is treated as one.
 * @return success on completion, or an undo tree or remap error.
 */
[[nodiscard]] ExecStatus cmd_history(EditCtx* edit, bool redo, u32 count) {
    assert(edit != nullptr);

    return ed_history(edit, redo, max_u32(count, 1U));
}
