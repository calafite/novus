/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "editor/mouse.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/slab.h"
#include "core/types.h"
#include "editor/complete.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/insert.h"
#include "editor/picker.h"
#include "editor/tree.h"
#include "workspace_internal.h"
#include "selection/cursor.h"
#include "selection/geometry.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/word.h"
#include "term/layout.h"
#include "ui/tree_view.h"

#include <assert.h>

constexpr u32 BORDER_RATIO_MAX = 65535;

typedef struct {
    u64 line_index;
    u64 line_start;
    u64 row;
} AnchorPosition;

/**
 * clamps an unsigned 16-bit coordinate to the inclusive range from low to high.
 *
 * @param value coordinate to clamp.
 * @param low inclusive lower bound.
 * @param high inclusive upper bound.
 * @return clamped coordinate within bounds.
 */
[[nodiscard]] static u16 clamp_u16(u16 value, u16 low, u16 high) {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

/**
 * returns the number of visual rows occupied by a logical line under the
 * current layout wrap configuration.
 *
 * @param env layout environment for the target view, must not be null.
 * @param line_start byte offset of the logical line start.
 * @return visual row count, at least one.
 */
[[nodiscard]] static u64 visual_row_count(const LayoutEnv* env, u64 line_start) {
    assert(env != nullptr);

    if (env->cfg.wrap) {
        return layout_visual_rows(env, line_start);
    }
    return 1U;
}

/**
 * reports whether a terminal cell coordinate falls inside a screen rectangle.
 *
 * @param rect screen rectangle to test.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @return true when the cell lies within the rectangle bounds.
 */
[[nodiscard]] static bool rect_contains(ViewRect rect, u16 column, u16 row) {
    const u32 right = static_cast(u32, rect.x) + rect.w;
    const u32 bottom = static_cast(u32, rect.y) + rect.h;
    const bool in_column = column >= rect.x && static_cast(u32, column) < right;
    const bool in_row = row >= rect.y && static_cast(u32, row) < bottom;
    return in_column && in_row;
}

/**
 * initializes mouse interaction state and its underlying hit map.
 *
 * @param mouse mouse state to initialize, must not be null.
 * @param allocator allocator used for the hit map.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus mouse_state_init(MouseState* mouse, Allocator allocator) {
    assert(mouse != nullptr);

    *mouse = (MouseState){ 0 };
    return hit_map_create(allocator, &mouse->hits);
}

/**
 * releases resources owned by mouse interaction state.
 *
 * @param mouse mouse state to destroy, must not be null.
 */
void mouse_state_destroy(MouseState* mouse) {
    assert(mouse != nullptr);

    hit_map_destroy(mouse->hits);
    mouse->hits = nullptr;
}

/**
 * builds an edit context bound to a specific view and its active buffer slot.
 *
 * @param workspace active workspace, must not be null.
 * @param view_id live view identifier to bind.
 * @return populated edit context for the target view.
 */
[[nodiscard]] static EditCtx context_for(Workspace* workspace, ViewId view_id) {
    assert(workspace != nullptr);

    View* view = ws_view(workspace, view_id);
    BufferSlot* slot = ws_buffer(workspace, view->buffer);
    return (EditCtx){
        .ws = workspace,
        .view_id = view_id,
        .view = view,
        .slot = slot,
        .buf = slot->buf,
    };
}

/**
 * finds the visible workspace view whose screen rectangle contains a cell.
 *
 * @param workspace active workspace, must not be null.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @return matching view identifier, or the null view identifier if none matches.
 */
[[nodiscard]] static ViewId view_at(const Workspace* workspace, u16 column, u16 row) {
    assert(workspace != nullptr);

    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        const View* view = ws_view_const(workspace, view_id);
        if (ws_view_visible(view) && rect_contains(view->rect, column, row)) {
            return view_id;
        }
    }
    return VIEW_NULL;
}

/**
 * reports whether a terminal row falls on the bottom status line of a view.
 *
 * @param view view to inspect, must not be null.
 * @param row zero-based terminal row.
 * @return true when the row is the bottom row of the view rectangle.
 */
[[nodiscard]] static bool is_status_row(const View* view, u16 row) {
    assert(view != nullptr);

    return static_cast(u32, row) + 1U == static_cast(u32, view->rect.y) + view->rect.h;
}

/**
 * commits and exits insert mode when a pointer interaction switches focus away
 * from the currently focused view.
 *
 * @param workspace active workspace, must not be null.
 * @param target view identifier receiving focus.
 * @return success if no transition was needed or escape completed, else an error.
 */
[[nodiscard]] static ExecStatus leave_insert_for_other_view(Workspace* workspace, ViewId target) {
    assert(workspace != nullptr);

    if (workspace->modal.mode != MODE_INSERT) {
        return STATUS_OK;
    }
    if (view_id_eq(target, session_focus(workspace->session))) {
        return STATUS_OK;
    }
    EditCtx context = editor_focus(workspace);
    return ins_escape(&context);
}

/**
 * focuses a target view, leaving insert mode when switching views, closing open
 * completion popups, and clearing pending command prefixes.
 *
 * @param workspace active workspace, must not be null.
 * @param target view identifier to focus.
 * @return success on completion, or an insert escape error.
 */
[[nodiscard]] static ExecStatus focus_view(Workspace* workspace, ViewId target) {
    assert(workspace != nullptr);

    workspace->tree.focused = false;
    TRY(leave_insert_for_other_view(workspace, target));
    comp_close_popups(workspace);
    if (!view_id_eq(target, session_focus(workspace->session))) {
        ws_focus_view(workspace, target);
    } else {
        ws_reset_command(workspace);
    }
    return STATUS_OK;
}

/**
 * replaces or appends a selection in the view, normalizes or collapses to a
 * single cursor cell depending on mode, and resets cursor goal columns.
 *
 * @param context edit context for the target view, must not be null.
 * @param selection selection range or point to apply.
 * @param add_cursor true to append the selection and make it primary.
 * @param as_cell true to collapse a point into a block cursor cell outside insert mode.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] static ExecStatus set_cursor(
    EditCtx* context,
    Selection selection,
    bool add_cursor,
    bool as_cell
) {
    assert(context != nullptr);

    SelectionSet* set = context->view->sel;
    if (add_cursor) {
        TRY(sel_set_push(set, selection));
        sel_set_set_primary(set, sel_set_count(set) - 1U);
    } else {
        TRY(sel_set_assign_single(set, selection));
    }

    const bool keep_raw_range = context->ws->modal.mode == MODE_INSERT || !as_cell;
    if (keep_raw_range) {
        TRY(sel_set_normalize(set));
    } else {
        TRY(sel_collapse_cursor(context->buf, set));
    }
    return ed_reset_goals(context);
}

/**
 * reports whether the unit immediately preceding start shares the target word
 * category, storing it in out_unit when matched.
 *
 * @param scan initialized buffer scanner, must not be null.
 * @param start byte offset to inspect before.
 * @param category expected word category.
 * @param out_unit destination for the preceding unit, must not be null.
 * @return true when a preceding unit exists with the matching category.
 */
[[nodiscard]] static bool prev_unit_in_category(
    Scan* scan,
    u64 start,
    WordCat category,
    ScanUnit* out_unit
) {
    assert(scan != nullptr);
    assert(out_unit != nullptr);

    if (!scan_unit_before(scan, start, out_unit)) {
        return false;
    }
    return word_category(*out_unit) == category;
}

/**
 * reports whether the unit starting at offset shares the target word category,
 * storing it in out_unit when matched.
 *
 * @param scan initialized buffer scanner, must not be null.
 * @param offset byte offset to inspect.
 * @param category expected word category.
 * @param out_unit destination for the unit at offset, must not be null.
 * @return true when a unit exists at offset with the matching category.
 */
[[nodiscard]] static bool next_unit_in_category(
    Scan* scan,
    u64 offset,
    WordCat category,
    ScanUnit* out_unit
) {
    assert(scan != nullptr);
    assert(out_unit != nullptr);

    if (!scan_unit_at(scan, offset, out_unit)) {
        return false;
    }
    return word_category(*out_unit) == category;
}

/**
 * computes a forward selection covering the contiguous word or punctuation
 * category at a byte offset, falling back to the single grapheme cell on line
 * endings or invalid boundaries.
 *
 * @param buffer text buffer to scan, must not be null.
 * @param offset byte offset under the pointer.
 * @return forward selection spanning the unit group or cell.
 */
[[nodiscard]] static Selection word_at(const Buffer* buffer, u64 offset) {
    assert(buffer != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, buffer);
    const u64 snapped = scan_snap(&scan, offset);
    ScanUnit unit = { 0 };
    if (!scan_unit_at(&scan, snapped, &unit)) {
        return scan_cell(&scan, snapped);
    }
    const WordCat category = word_category(unit);
    if (category == WORD_CAT_EOL) {
        return scan_cell(&scan, snapped);
    }

    u64 start = unit.start;
    u64 end = unit.end;
    ScanUnit neighbor = { 0 };
    while (prev_unit_in_category(&scan, start, category, &neighbor)) {
        start = neighbor.start;
    }
    while (next_unit_in_category(&scan, end, category, &neighbor)) {
        end = neighbor.end;
    }
    return sel_from_range(start, end, true);
}

/**
 * clamps a screen cell coordinate into the view text rectangle and maps it to a
 * buffer byte offset.
 *
 * @param context edit context for the target view, must not be null.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @param out_offset destination for the resolved buffer byte offset, must not be null.
 * @return success on hit test, or a layout or buffer read error.
 */
[[nodiscard]] static ExecStatus hit_byte(EditCtx* context, u16 column, u16 row, u64* out_offset) {
    assert(context != nullptr);
    assert(out_offset != nullptr);

    const ViewRect rect = editor_view_rect(context);
    assert(rect.w > 0);
    assert(rect.h > 0);
    const LayoutEnv env = editor_layout_env(context);
    const u16 last_col = narrow_u16(static_cast(u32, rect.x) + rect.w - 1U);
    const u16 last_row = narrow_u16(static_cast(u32, rect.y) + rect.h - 1U);
    const u16 clamped_col = clamp_u16(column, rect.x, last_col);
    const u16 clamped_row = clamp_u16(row, rect.y, last_row);
    return layout_hit_test(
        &env, rect, &context->view->anchor, (LayoutCell){ clamped_col, clamped_row }, out_offset
    );
}

/**
 * updates consecutive-click tracking and returns the current click count for
 * double-click detection on repeated presses at the same cell.
 *
 * @param mouse mouse state tracking recent presses, must not be null.
 * @param event mouse press event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return updated click count of one or two.
 */
[[nodiscard]] static u8 count_click(MouseState* mouse, const InputEvent* event, u64 now_ns) {
    assert(mouse != nullptr);
    assert(event != nullptr);

    const u16 column = narrow_u16(event->as.mouse.column);
    const u16 row = narrow_u16(event->as.mouse.row);
    const bool same_cell = mouse->last_col == column && mouse->last_row == row;
    bool within_window = false;
    if (now_ns >= mouse->last_press_ns) {
        within_window = now_ns - mouse->last_press_ns <= MOUSE_DOUBLE_CLICK_NS;
    }
    const bool first_match = mouse->clicks == 1U && same_cell;
    if (first_match && within_window) {
        mouse->clicks = 2U;
    } else {
        mouse->clicks = 1U;
    }
    mouse->last_press_ns = now_ns;
    mouse->last_col = column;
    mouse->last_row = row;
    return mouse->clicks;
}

/**
 * records a click and consumes the double-click sequence when a second rapid
 * press lands on the same cell so a third press starts a fresh sequence.
 *
 * @param mouse mouse state tracking recent presses, must not be null.
 * @param event mouse press event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return true when this press completed a double click.
 */
[[nodiscard]] static bool consume_double_click(
    MouseState* mouse,
    const InputEvent* event,
    u64 now_ns
) {
    assert(mouse != nullptr);
    assert(event != nullptr);

    const bool double_click = count_click(mouse, event, now_ns) == 2U;
    if (double_click) {
        mouse->clicks = 0;
    }
    return double_click;
}

/**
 * resolves a scroll anchor into its logical line index, line start offset, and
 * visual sub-row within that line.
 *
 * @param env layout environment for the target view, must not be null.
 * @param anchor scroll anchor to resolve, must not be null.
 * @param out_position destination for the resolved anchor position, must not be null.
 * @return success on lookup, or a buffer offset lookup error.
 */
[[nodiscard]] static ExecStatus anchor_position(
    const LayoutEnv* env,
    const ScrollAnchor* anchor,
    AnchorPosition* out_position
) {
    assert(env != nullptr);
    assert(anchor != nullptr);
    assert(out_position != nullptr);

    const u64 clamped_byte = min_u64(anchor->top_line_byte, buffer_total_bytes(env->buf));
    const ExecStatus status = buffer_line_at(
        env->buf, clamped_byte, &out_position->line_index, &out_position->line_start
    );
    out_position->row = 0U;
    if (env->cfg.wrap) {
        out_position->row = anchor->top_visual_row;
    }
    return status;
}

/**
 * advances a scroll anchor downward by a number of visual or logical rows,
 * stopping at the last row of the buffer.
 *
 * @param env layout environment for the target view, must not be null.
 * @param anchor scroll anchor to advance, must not be null.
 * @param rows number of rows to scroll downward.
 * @return success on update, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus scroll_anchor_down(
    const LayoutEnv* env,
    ScrollAnchor* anchor,
    u64 rows
) {
    assert(env != nullptr);
    assert(anchor != nullptr);

    AnchorPosition position = { 0 };
    ExecStatus status = anchor_position(env, anchor, &position);
    const u64 line_count = buffer_line_count(env->buf);
    while (status == STATUS_OK && rows > 0) {
        const u64 in_line = visual_row_count(env, position.line_start);
        assert(in_line >= 1U);
        u64 room = 0U;
        if (in_line > position.row) {
            room = in_line - position.row - 1U;
        }
        if (rows <= room) {
            position.row += rows;
            break;
        }
        if (position.line_index + 1U >= line_count) {
            position.row = in_line - 1U;
            break;
        }
        rows -= room + 1U;
        position.line_index += 1U;
        position.row = 0;
        status = buffer_line_start(env->buf, position.line_index, &position.line_start);
    }
    anchor->top_line_byte = position.line_start;
    anchor->top_visual_row = 0U;
    if (env->cfg.wrap) {
        anchor->top_visual_row = position.row;
    }
    return status;
}

/**
 * moves a scroll anchor upward by a number of visual or logical rows,
 * stopping at the top of the buffer.
 *
 * @param env layout environment for the target view, must not be null.
 * @param anchor scroll anchor to move upward, must not be null.
 * @param rows number of rows to scroll upward.
 * @return success on update, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus scroll_anchor_up(
    const LayoutEnv* env,
    ScrollAnchor* anchor,
    u64 rows
) {
    assert(env != nullptr);
    assert(anchor != nullptr);

    AnchorPosition position = { 0 };
    ExecStatus status = anchor_position(env, anchor, &position);
    while (status == STATUS_OK && rows > 0) {
        if (position.row >= rows) {
            position.row -= rows;
            break;
        }
        if (position.line_index == 0) {
            position.row = 0;
            break;
        }
        rows -= position.row + 1U;
        position.line_index -= 1U;
        status = buffer_line_start(env->buf, position.line_index, &position.line_start);
        if (status == STATUS_OK) {
            const u64 in_line = visual_row_count(env, position.line_start);
            assert(in_line >= 1U);
            position.row = in_line - 1U;
        }
    }
    anchor->top_line_byte = position.line_start;
    anchor->top_visual_row = 0U;
    if (env->cfg.wrap) {
        anchor->top_visual_row = position.row;
    }
    return status;
}

/**
 * reports whether the first scroll anchor precedes the second in document order.
 *
 * @param first first scroll anchor to compare, must not be null.
 * @param second second scroll anchor to compare, must not be null.
 * @return true when the first anchor lies above the second.
 */
[[nodiscard]] static bool anchor_before(const ScrollAnchor* first, const ScrollAnchor* second) {
    assert(first != nullptr);
    assert(second != nullptr);

    if (first->top_line_byte != second->top_line_byte) {
        return first->top_line_byte < second->top_line_byte;
    }
    return first->top_visual_row < second->top_visual_row;
}

/**
 * resolves the buffer byte offset representing the primary cursor for viewport
 * visibility checks.
 *
 * @param context edit context for the target view, must not be null.
 * @param frame per-frame scratch arena for grapheme cell inspection, must not be null.
 * @param out_offset destination for the cursor byte offset, must not be null.
 * @return success on resolution, or a buffer read error.
 */
[[nodiscard]] static ExecStatus cursor_byte_of(
    const EditCtx* context,
    Arena* frame,
    u64* out_offset
) {
    assert(context != nullptr);
    assert(frame != nullptr);
    assert(out_offset != nullptr);

    const Selection primary = sel_set_primary(context->view->sel);
    const bool focused_insert = context->ws->modal.mode == MODE_INSERT;
    const bool same_view = view_id_eq(context->view_id, session_focus(context->ws->session));
    if (focused_insert && same_view) {
        *out_offset = min_u64(primary.head, buffer_total_bytes(context->buf));
        return STATUS_OK;
    }
    CursorCell cell = { 0 };
    const ExecStatus status = sel_cursor_cell(context->buf, frame, primary, &cell);
    *out_offset = cell.start;
    return status;
}

/**
 * moves an off-screen primary cursor onto the nearest visible top or bottom row
 * of the viewport while preserving its horizontal column when possible.
 *
 * @param context edit context for the target view, must not be null.
 * @param rect view text rectangle.
 * @param env layout environment for the target view, must not be null.
 * @param cursor current primary cursor byte offset.
 * @param above true when the cursor scrolled above the top edge of the viewport.
 * @return success on update, or a line lookup, hit test, or selection error.
 */
[[nodiscard]] static ExecStatus clamp_cursor_to_view(
    EditCtx* context,
    ViewRect rect,
    const LayoutEnv* env,
    u64 cursor,
    bool above
) {
    assert(context != nullptr);
    assert(env != nullptr);
    assert(rect.h > 0);

    u64 line_index = 0;
    u64 line_start = 0;
    TRY(buffer_line_at(context->buf, cursor, &line_index, &line_start));

    const VisualPos visual = layout_to_visual(env, line_start, cursor);
    const u16 gutter = layout_gutter_width(context->buf, &env->cfg, rect.w);
    const ScrollAnchor* anchor = &context->view->anchor;
    u64 horiz_col = anchor->horiz_col;
    if (env->cfg.wrap) {
        horiz_col = 0U;
    }
    u64 raw_rel = 0U;
    if (visual.col > horiz_col) {
        raw_rel = visual.col - horiz_col;
    }
    u32 text_cols = 0U;
    if (rect.w > gutter) {
        text_cols = static_cast(u32, rect.w) - gutter;
    }
    u32 max_rel = 0U;
    if (text_cols > 0U) {
        max_rel = text_cols - 1U;
    }
    const u64 rel_col = min_u64(raw_rel, max_rel);
    const u16 target_col = narrow_u16(static_cast(u32, rect.x) + gutter + narrow_u32(rel_col));
    u16 target_row = narrow_u16(static_cast(u32, rect.y) + rect.h - 1U);
    if (above) {
        target_row = rect.y;
    }

    u64 byte = 0;
    TRY(layout_hit_test(env, rect, anchor, (LayoutCell){ target_col, target_row }, &byte));
    return set_cursor(context, sel_point(byte), false, true);
}

/**
 * keeps the primary cursor inside the visible viewport after scrolling by
 * clamping it to the top or bottom visible row if it scrolled out of view.
 *
 * @param context edit context for the target view, must not be null.
 * @param frame per-frame scratch arena, must not be null.
 * @return success when visible or clamped, or a layout or selection error.
 */
[[nodiscard]] static ExecStatus keep_cursor_in_view(EditCtx* context, Arena* frame) {
    assert(context != nullptr);
    assert(frame != nullptr);

    const ViewRect rect = editor_view_rect(context);
    const LayoutEnv env = editor_layout_env(context);
    u64 cursor = 0;
    TRY(cursor_byte_of(context, frame, &cursor));

    ScrollAnchor probe = context->view->anchor;
    TRY(layout_reveal_cursor(&env, rect.h, &probe, cursor));

    const ScrollAnchor* anchor = &context->view->anchor;
    const bool already_visible = probe.top_line_byte == anchor->top_line_byte
                                 && probe.top_visual_row == anchor->top_visual_row;
    if (already_visible) {
        return STATUS_OK;
    }

    const bool above = anchor_before(&probe, anchor);
    return clamp_cursor_to_view(context, rect, &env, cursor, above);
}

/**
 * scrolls a view vertically by a signed row delta and clamps its cursor to the
 * resulting viewport.
 *
 * @param workspace active workspace, must not be null.
 * @param view_id view identifier to scroll.
 * @param rows signed row delta, positive to scroll down and negative to scroll up.
 * @param frame per-frame scratch arena, must not be null.
 * @return success on scroll, or a layout or selection update error.
 */
[[nodiscard]] static ExecStatus scroll_view(
    Workspace* workspace,
    ViewId view_id,
    i32 rows,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);

    EditCtx context = context_for(workspace, view_id);
    if (rows == 0 || ws_view_rect(context.view).h == 0) {
        return STATUS_OK;
    }
    const LayoutEnv env = editor_layout_env(&context);
    ScrollAnchor next = context.view->anchor;
    if (rows > 0) {
        TRY(scroll_anchor_down(&env, &next, static_cast(u64, rows)));
    } else {
        TRY(scroll_anchor_up(&env, &next, static_cast(u64, -static_cast(i64, rows))));
    }
    context.view->anchor = next;
    return keep_cursor_in_view(&context, frame);
}

/**
 * handles a left mouse press inside the text region of a view, focusing the
 * view, selecting a word on double-click, or placing a cursor and arming a text
 * drag.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse press event, must not be null.
 * @param view_id target view under the pointer.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return success on completion, or a commit, hit test, or selection error.
 */
[[nodiscard]] static ExecStatus text_press(
    Workspace* workspace,
    const InputEvent* event,
    ViewId view_id,
    u64 now_ns
) {
    assert(workspace != nullptr);
    assert(event != nullptr);

    TRY(focus_view(workspace, view_id));
    EditCtx context = editor_focus(workspace);
    if (workspace->modal.mode == MODE_INSERT) {
        TRY(ins_commit(&context));
    }

    u64 byte = 0;
    TRY(hit_byte(
        &context, narrow_u16(event->as.mouse.column), narrow_u16(event->as.mouse.row), &byte
    ));

    const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
    const bool add_cursor = (event->as.mouse.mods & KEY_MOD_ALT) != 0;
    workspace->mouse.drag = DRAG_TEXT;
    workspace->mouse.drag_view = view_id.raw;
    workspace->mouse.anchor = byte;
    if (double_click && workspace->modal.mode != MODE_INSERT) {
        return set_cursor(&context, word_at(context.buf, byte), add_cursor, false);
    }
    return set_cursor(&context, sel_point(byte), add_cursor, true);
}

/**
 * auto-scrolls the dragged view by one row when the pointer moves above or
 * below its text rectangle during a text drag.
 *
 * @param workspace active workspace, must not be null.
 * @param view_id dragged view identifier.
 * @param rect view text rectangle.
 * @param row current pointer row.
 * @param frame per-frame scratch arena, must not be null.
 * @return success on scroll or when inside bounds, else a scroll error.
 */
[[nodiscard]] static ExecStatus scroll_drag_edge(
    Workspace* workspace,
    ViewId view_id,
    ViewRect rect,
    u16 row,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);

    if (row < rect.y) {
        return scroll_view(workspace, view_id, -1, frame);
    }
    if (static_cast(u32, row) >= static_cast(u32, rect.y) + rect.h) {
        return scroll_view(workspace, view_id, 1, frame);
    }
    return STATUS_OK;
}

/**
 * extends the primary selection from the drag anchor to the byte under the
 * pointer during a left-button text drag.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse drag event, must not be null.
 * @param frame per-frame scratch arena, must not be null.
 * @return success on completion, or a scroll, hit test, or scan error.
 */
[[nodiscard]] static ExecStatus text_drag(
    Workspace* workspace,
    const InputEvent* event,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    const ViewId view_id = { .raw = workspace->mouse.drag_view };
    const bool live_view = session_view_live(workspace->session, view_id.raw);
    const bool focused = view_id_eq(view_id, session_focus(workspace->session));
    if (!live_view || !focused) {
        workspace->mouse.drag = DRAG_NONE;
        return STATUS_OK;
    }

    EditCtx context = editor_focus(workspace);
    const ViewRect rect = editor_view_rect(&context);
    const u16 row = narrow_u16(event->as.mouse.row);
    TRY(scroll_drag_edge(workspace, view_id, rect, row, frame));

    u64 byte = 0;
    TRY(hit_byte(&context, narrow_u16(event->as.mouse.column), row, &byte));
    if (workspace->modal.mode == MODE_INSERT) {
        const u64 anchor = workspace->mouse.anchor;
        return sel_set_assign_single(
            context.view->sel, sel_from_range(anchor, byte, byte >= anchor)
        );
    }

    Scan scan = { 0 };
    scan_init(&scan, context.buf);
    const Selection selection =
        scan_place(&scan, scan_snap(&scan, workspace->mouse.anchor), scan_snap(&scan, byte));
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    TRY(sel_set_assign_single(context.view->sel, selection));
    return ed_reset_goals(&context);
}

/**
 * finds a live vertical split border drawn at the given terminal cell.
 *
 * @param workspace active workspace, must not be null.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @param out_split destination for the matched split identifier, must not be null.
 * @return true when a vertical split divider occupies the cell.
 */
[[nodiscard]] static bool vertical_border_at(
    const Workspace* workspace,
    u16 column,
    u16 row,
    SplitId* out_split
) {
    assert(workspace != nullptr);
    assert(out_split != nullptr);

    for (u32 index = 1; index < session_split_cap(workspace->session); index += 1U) {
        if (!session_split_live(workspace->session, index)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
        if (node->kind != SPLIT_VERTICAL || !node->has_border) {
            continue;
        }
        if (node->border_x != column) {
            continue;
        }
        const u32 node_bottom = static_cast(u32, node->rect.y) + node->rect.h;
        if (row >= node->rect.y && static_cast(u32, row) < node_bottom) {
            *out_split = (SplitId){ .raw = index };
            return true;
        }
    }
    return false;
}

/**
 * finds a live horizontal split whose bottom divider row aligns with the given
 * status cell.
 *
 * @param workspace active workspace, must not be null.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @param out_split destination for the matched split identifier, must not be null.
 * @return true when a horizontal split edge lies on the cell.
 */
[[nodiscard]] static bool horizontal_edge_at(
    const Workspace* workspace,
    u16 column,
    u16 row,
    SplitId* out_split
) {
    assert(workspace != nullptr);
    assert(out_split != nullptr);

    for (u32 index = 1; index < session_split_cap(workspace->session); index += 1U) {
        if (!session_split_live(workspace->session, index)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
        if (node->kind != SPLIT_HORIZONTAL) {
            continue;
        }
        if (node->rect.w == 0 || node->rect.h == 0) {
            continue;
        }
        const SplitNode* first = ws_split_node_const(workspace, node->first);
        const SplitNode* second = ws_split_node_const(workspace, node->second);
        if (first->rect.h == 0 || second->rect.h == 0) {
            continue;
        }
        const u32 edge = static_cast(u32, first->rect.y) + first->rect.h;
        if (edge == 0 || static_cast(u32, row) + 1U != edge) {
            continue;
        }
        const u32 node_right = static_cast(u32, node->rect.x) + node->rect.w;
        if (column >= node->rect.x && static_cast(u32, column) < node_right) {
            *out_split = (SplitId){ .raw = index };
            return true;
        }
    }
    return false;
}

/**
 * updates the split ratio of a dragged split node and re-runs workspace layout.
 *
 * @param workspace active workspace, must not be null.
 * @param column current pointer column.
 * @param row current pointer row.
 */
static void border_drag(Workspace* workspace, u16 column, u16 row) {
    assert(workspace != nullptr);

    const SplitId split_id = { .raw = workspace->mouse.drag_split };
    if (!session_split_live(workspace->session, split_id.raw)) {
        workspace->mouse.drag = DRAG_NONE;
        return;
    }

    SplitNode* node = ws_split_node(workspace, split_id);
    u32 span = 0;
    u32 first = 0;
    if (workspace->mouse.border_vertical) {
        if (node->kind != SPLIT_VERTICAL || node->rect.w < 2U) {
            return;
        }
        span = static_cast(u32, node->rect.w) - 1U;
        if (column > node->rect.x) {
            first = static_cast(u32, column) - node->rect.x;
        }
    } else {
        if (node->kind != SPLIT_HORIZONTAL || node->rect.h < 1U) {
            return;
        }
        span = node->rect.h;
        const u32 row_end = static_cast(u32, row) + 1U;
        if (row_end > node->rect.y) {
            first = row_end - node->rect.y;
        }
    }
    first = min_u32(first, span);
    const u32 ratio = (first * WS_RATIO_DEN + span - 1U) / span;
    node->ratio = narrow_u16(max_u32(1U, min_u32(ratio, BORDER_RATIO_MAX)));
    ws_relayout(workspace);
}

/**
 * closes a tab buffer on close-button click, arming a second confirmation click
 * when unsaved modifications prevent an immediate close.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer_id target buffer identifier to close.
 * @return success when closed or armed, or a close error.
 */
[[nodiscard]] static ExecStatus close_tab(Workspace* workspace, BufferId buffer_id) {
    assert(workspace != nullptr);

    if (workspace->modal.mode == MODE_INSERT) {
        EditCtx context = editor_focus(workspace);
        TRY(ins_escape(&context));
    }
    const bool armed = workspace->mouse.armed_close == buffer_id.raw;
    workspace->mouse.armed_close = 0;
    const ExecStatus status = ws_close_buffer(workspace, buffer_id, armed);
    if (status == STATUS_ERR_BUSY) {
        workspace->mouse.armed_close = buffer_id.raw;
        ws_set_error(workspace, "unsaved changes: click the close mark again to discard them");
        return STATUS_OK;
    }
    return status;
}

/**
 * handles a click on a tab label or tab close mark in the tabline.
 *
 * @param workspace active workspace, must not be null.
 * @param hit matched tab or tab-close hit region, must not be null.
 * @return success on completion, or a close or buffer switch error.
 */
[[nodiscard]] static ExecStatus tab_press(Workspace* workspace, const HitRegion* hit) {
    assert(workspace != nullptr);
    assert(hit != nullptr);

    const BufferId buffer_id = { .raw = hit->index };
    if (!session_buffer_live(workspace->session, buffer_id.raw)) {
        return STATUS_OK;
    }
    if (hit->kind == HIT_TAB_CLOSE) {
        return close_tab(workspace, buffer_id);
    }

    workspace->mouse.armed_close = 0;
    workspace->tree.focused = false;
    TRY(leave_insert_for_other_view(workspace, session_focus(workspace->session)));
    if (workspace->modal.mode == MODE_INSERT) {
        EditCtx context = editor_focus(workspace);
        TRY(ins_escape(&context));
    }
    comp_close_popups(workspace);
    return ws_bind_buffer(workspace, session_focus(workspace->session), buffer_id);
}

/**
 * focuses the clicked view and opens its diagnostics picker when the status
 * diagnostic badge is clicked.
 *
 * @param workspace active workspace, must not be null.
 * @param hit matched status diagnostic hit region, must not be null.
 * @return success on completion, or a focus or picker error.
 */
[[nodiscard]] static ExecStatus diag_press(Workspace* workspace, const HitRegion* hit) {
    assert(workspace != nullptr);
    assert(hit != nullptr);

    const ViewId view_id = { .raw = hit->index };
    if (!session_view_live(workspace->session, view_id.raw)) {
        return STATUS_OK;
    }
    TRY(focus_view(workspace, view_id));
    return picker_open_diagnostics(workspace);
}

/**
 * selects the clicked completion popup item and accepts it on double-click.
 *
 * @param workspace active workspace, must not be null.
 * @param hit matched completion item hit region, must not be null.
 * @param double_click true when the press completed a double click.
 * @return success on completion, or a completion accept error.
 */
[[nodiscard]] static ExecStatus popup_press(
    Workspace* workspace,
    const HitRegion* hit,
    bool double_click
) {
    assert(workspace != nullptr);
    assert(hit != nullptr);

    if (hit->index >= comp_match_count(&workspace->comp)) {
        return STATUS_OK;
    }
    workspace->comp.selected = hit->index;
    if (double_click) {
        return comp_accept(workspace);
    }
    return STATUS_OK;
}

/**
 * handles mouse presses when a modal picker, command prompt candidate list, or
 * completion popup overlay is active.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse press event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @param frame per-frame scratch arena, must not be null.
 * @param out_handled set to true when the overlay consumed the press, must not be null.
 * @return success when handled or passed through, or an overlay action error.
 */
[[nodiscard]] static ExecStatus press_overlay(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame,
    bool* out_handled
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);
    assert(out_handled != nullptr);

    *out_handled = true;
    const u16 column = narrow_u16(event->as.mouse.column);
    const u16 row = narrow_u16(event->as.mouse.row);
    const HitRegion* hit = hit_map_find(workspace->mouse.hits, column, row);

    switch (workspace->modal.mode) {
    case MODE_PICKER:
        if (hit != nullptr && hit->kind == HIT_PICKER_ITEM) {
            const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
            return picker_click(workspace, frame, hit->index, double_click);
        }
        return STATUS_OK;
    case MODE_COMMAND:
        if (hit != nullptr && hit->kind == HIT_PROMPT_ITEM) {
            const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
            return ex_prompt_click(workspace, frame, hit->index, double_click);
        }
        return STATUS_OK;
    case MODE_NORMAL:
    case MODE_INSERT:
    case MODE_SELECT:
        if (workspace->comp.open && hit != nullptr) {
            if (hit->kind == HIT_POPUP_ITEM) {
                const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
                return popup_press(workspace, hit, double_click);
            }
        }
        break;
    }

    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatches non-overlay recorded chrome hit regions such as tabline entries
 * and status diagnostic indicators, clearing any armed dirty-tab close when a
 * non-tab region is pressed.
 *
 * @param workspace active workspace, must not be null.
 * @param hit topmost hit region under the pointer, may be null.
 * @param out_handled set to true when a chrome hit region consumed the press, must not be null.
 * @return success on completion, or a tab or diagnostics action error.
 */
[[nodiscard]] static ExecStatus press_chrome_hit(
    Workspace* workspace,
    const HitRegion* hit,
    bool* out_handled
) {
    assert(workspace != nullptr);
    assert(out_handled != nullptr);

    *out_handled = true;
    if (hit == nullptr) {
        workspace->mouse.armed_close = 0;
        *out_handled = false;
        return STATUS_OK;
    }

    switch (hit->kind) {
    case HIT_TAB:
    case HIT_TAB_CLOSE:
        return tab_press(workspace, hit);
    case HIT_STATUS_DIAG:
        workspace->mouse.armed_close = 0;
        return diag_press(workspace, hit);
    case HIT_PICKER_ITEM:
    case HIT_POPUP_ITEM:
    case HIT_PROMPT_ITEM:
        workspace->mouse.armed_close = 0;
        *out_handled = false;
        return STATUS_OK;
    }

    *out_handled = false;
    return STATUS_OK;
}

/**
 * routes a left mouse button press to overlays, tabline or status hit regions,
 * the file tree, split dividers, or view text.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse press event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @param frame per-frame scratch arena, must not be null.
 * @return success on completion, or an editor interaction error.
 */
[[nodiscard]] static ExecStatus press(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    bool handled = false;
    ExecStatus status = press_overlay(workspace, event, now_ns, frame, &handled);
    if (handled || status != STATUS_OK) {
        return status;
    }

    const u16 column = narrow_u16(event->as.mouse.column);
    const u16 row = narrow_u16(event->as.mouse.row);
    const HitRegion* hit = hit_map_find(workspace->mouse.hits, column, row);
    status = press_chrome_hit(workspace, hit, &handled);
    if (handled || status != STATUS_OK) {
        return status;
    }

    u32 tree_index = 0;
    const u32 taken =
        static_cast(u32, workspace->view_dims.reserved_rows) + workspace->view_dims.top_rows;
    u16 tree_height = 0U;
    if (workspace->view_dims.rows > taken) {
        tree_height = narrow_u16(static_cast(u32, workspace->view_dims.rows) - taken);
    }
    TreeViewModel tree_model = {
        .tree = workspace->tree.model,
        .list_rows = tree_list_rows(workspace),
        .x = 0,
        .y = workspace->view_dims.top_rows,
        .width = workspace->view_dims.tree_cols,
        .height = tree_height,
        .show_chrome = tree_height >= TREE_MIN_ROWS,
    };
    if (tree_view_row_at(&tree_model, column, row, &tree_index)) {
        TRY(leave_insert_for_other_view(workspace, session_focus(workspace->session)));
        return tree_click(workspace, frame, tree_index);
    }

    SplitId split = SPLIT_NULL;
    if (vertical_border_at(workspace, column, row, &split)) {
        workspace->mouse.drag = DRAG_BORDER;
        workspace->mouse.drag_split = split.raw;
        workspace->mouse.border_vertical = true;
        return STATUS_OK;
    }

    const ViewId view = view_at(workspace, column, row);
    if (view_id_is_null(view)) {
        return STATUS_OK;
    }
    if (is_status_row(ws_view_const(workspace, view), row)) {
        if (horizontal_edge_at(workspace, column, row, &split)) {
            workspace->mouse.drag = DRAG_BORDER;
            workspace->mouse.drag_split = split.raw;
            workspace->mouse.border_vertical = false;
        }
        return focus_view(workspace, view);
    }
    return text_press(workspace, event, view, now_ns);
}

/**
 * routes vertical mouse wheel events to the active picker, file tree, or view
 * under the pointer.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse wheel event, must not be null.
 * @param frame per-frame scratch arena, must not be null.
 * @return success on scroll, or a view scroll error.
 */
[[nodiscard]] static ExecStatus wheel(Workspace* workspace, const InputEvent* event, Arena* frame) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    const u16 column = narrow_u16(event->as.mouse.column);
    const u16 row = narrow_u16(event->as.mouse.row);
    const bool down = event->as.mouse.action == MOUSE_WHEEL_DOWN;

    switch (workspace->modal.mode) {
    case MODE_PICKER: {
        const HitRegion* hit = hit_map_find(workspace->mouse.hits, column, row);
        if (hit != nullptr && hit->kind == HIT_PICKER_ITEM) {
            picker_wheel(workspace, down);
        }
        return STATUS_OK;
    }
    case MODE_COMMAND:
        return STATUS_OK;
    case MODE_NORMAL:
    case MODE_INSERT:
    case MODE_SELECT:
        break;
    }

    i32 rows = -static_cast(i32, MOUSE_WHEEL_ROWS);
    if (down) {
        rows = static_cast(i32, MOUSE_WHEEL_ROWS);
    }
    if (workspace->view_dims.tree_cols > 0 && column < workspace->view_dims.tree_cols) {
        tree_scroll_rows(workspace, rows);
        return STATUS_OK;
    }
    const ViewId view_id = view_at(workspace, column, row);
    if (view_id_is_null(view_id)) {
        return STATUS_OK;
    }
    return scroll_view(workspace, view_id, rows, frame);
}

/**
 * dispatches an active left-button drag across text selection or split border
 * resizing.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse drag event, must not be null.
 * @param frame per-frame scratch arena, must not be null.
 * @return success on update, or a text drag error.
 */
[[nodiscard]] static ExecStatus handle_drag(
    Workspace* workspace,
    const InputEvent* event,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    if (event->as.mouse.button != MOUSE_BUTTON_LEFT) {
        return STATUS_OK;
    }
    switch (workspace->mouse.drag) {
    case DRAG_NONE:
        return STATUS_OK;
    case DRAG_TEXT:
        return text_drag(workspace, event, frame);
    case DRAG_BORDER:
        border_drag(workspace, narrow_u16(event->as.mouse.column), narrow_u16(event->as.mouse.row));
        return STATUS_OK;
    }
    return STATUS_OK;
}

/**
 * applies a decoded terminal mouse event to the workspace when mouse support is
 * enabled and the coordinates lie within the terminal grid.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse input event to process, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds for double-click detection.
 * @param frame per-frame scratch arena for cursor cell calculations, must not be null.
 * @return success when ignored or handled, or an editor state update error.
 */
[[nodiscard]] ExecStatus mouse_handle(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);
    assert(event->kind == INPUT_EVENT_MOUSE);

    const bool out_of_bounds = event->as.mouse.column >= workspace->view_dims.cols
                               || event->as.mouse.row >= workspace->view_dims.rows;
    if (!workspace->options.ui.mouse || out_of_bounds) {
        return STATUS_OK;
    }

    switch (event->as.mouse.action) {
    case MOUSE_PRESS:
        workspace->mouse.drag = DRAG_NONE;
        if (event->as.mouse.button != MOUSE_BUTTON_LEFT) {
            return STATUS_OK;
        }
        return press(workspace, event, now_ns, frame);
    case MOUSE_DRAG:
        return handle_drag(workspace, event, frame);
    case MOUSE_RELEASE:
        workspace->mouse.drag = DRAG_NONE;
        return STATUS_OK;
    case MOUSE_WHEEL_UP:
    case MOUSE_WHEEL_DOWN:
        return wheel(workspace, event, frame);
    case MOUSE_MOVE:
    case MOUSE_WHEEL_LEFT:
    case MOUSE_WHEEL_RIGHT:
        return STATUS_OK;
    }
    return STATUS_OK;
}
