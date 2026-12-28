/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-27
 */
#include "editor/mouse.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/types.h"
#include "editor/complete.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/insert.h"
#include "editor/picker.h"
#include "editor/tree.h"
#include "editor/workspace.h"
#include "selection/cursor.h"
#include "selection/geometry.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/word.h"
#include "term/layout.h"
#include "ui/tree_view.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t BORDER_RATIO_MAX = 65535;

typedef struct {
    uint64_t line_index;
    uint64_t line_start;
    uint64_t row;
} AnchorPosition;

/**
 * reports whether a terminal cell coordinate falls inside a screen rectangle.
 *
 * @param rect screen rectangle to test.
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @return true when the cell lies within the rectangle bounds.
 */
[[nodiscard]] static bool rect_contains(ViewRect rect, uint16_t col, uint16_t row) {
    const bool in_col = col >= rect.x && (uint32_t)col < (uint32_t)rect.x + rect.w;
    const bool in_row = row >= rect.y && (uint32_t)row < (uint32_t)rect.y + rect.h;
    return in_col && in_row;
}

/**
 * initializes an empty hit map.
 *
 * @param map hit map to initialize, must not be null.
 */
void hit_map_init(HitMap* map) {
    assert(map != nullptr);

    heap_buf_init(&map->regions);
}

/**
 * releases heap storage owned by a hit map.
 *
 * @param map hit map to destroy, must not be null.
 */
void hit_map_destroy(HitMap* map) {
    assert(map != nullptr);

    heap_buf_destroy(&map->regions);
}

/**
 * clears all recorded hit regions without releasing underlying capacity.
 *
 * @param map hit map to reset, must not be null.
 */
void hit_map_clear(HitMap* map) {
    assert(map != nullptr);

    map->regions.len = 0;
}

/**
 * appends a clickable region to the hit map in paint order.
 *
 * @param map hit map to update, must not be null.
 * @param rect screen-space cell rectangle of the interactive element.
 * @param kind interactive element category.
 * @param index element-specific target identifier or list index.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus hit_map_push(HitMap* map, ViewRect rect, HitKind kind, uint32_t index) {
    assert(map != nullptr);

    const HitRegion region = { .rect = rect, .kind = kind, .index = index };
    return heap_buf_append(&map->regions, &region, (uint64_t)sizeof(region));
}

/**
 * finds the topmost recorded hit region containing a terminal cell.
 *
 * @param map hit map to query, must not be null.
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @return topmost matching hit region, or null when no region contains the cell.
 */
[[nodiscard]] const HitRegion* hit_map_find(const HitMap* map, uint16_t col, uint16_t row) {
    assert(map != nullptr);

    const uint64_t count = map->regions.len / (uint64_t)sizeof(HitRegion);
    const HitRegion* items = (const HitRegion*)map->regions.data;
    for (uint64_t index = count; index > 0; index -= 1U) {
        const HitRegion* region = &items[index - 1U];
        if (rect_contains(region->rect, col, row)) {
            return region;
        }
    }
    return nullptr;
}

/**
 * initializes mouse interaction state and its underlying hit map.
 *
 * @param mouse mouse state to initialize, must not be null.
 */
void mouse_state_init(MouseState* mouse) {
    assert(mouse != nullptr);

    *mouse = (MouseState){ 0 };
    hit_map_init(&mouse->hits);
}

/**
 * releases resources owned by mouse interaction state.
 *
 * @param mouse mouse state to destroy, must not be null.
 */
void mouse_state_destroy(MouseState* mouse) {
    assert(mouse != nullptr);

    hit_map_destroy(&mouse->hits);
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
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @return matching view identifier, or the null view identifier if none matches.
 */
[[nodiscard]] static ViewId view_at(const Workspace* workspace, uint16_t col, uint16_t row) {
    assert(workspace != nullptr);

    for (ViewId view_id = ws_view_next_id(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_view_next_id(workspace, view_id)) {
        const View* view = ws_view_const(workspace, view_id);
        if (ws_view_visible(view) && rect_contains(view->rect, col, row)) {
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
[[nodiscard]] static bool is_status_row(const View* view, uint16_t row) {
    assert(view != nullptr);

    return (uint32_t)row + 1U == (uint32_t)view->rect.y + view->rect.h;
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

    if (workspace->mode != MODE_INSERT || view_id_eq(target, workspace->focus)) {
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
    const ExecStatus status = leave_insert_for_other_view(workspace, target);
    if (status != STATUS_OK) {
        return status;
    }
    comp_close_popups(workspace);
    if (!view_id_eq(target, workspace->focus)) {
        ws_focus_view(workspace, target);
    } else {
        ws_reset_command_state(workspace);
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
    ExecStatus status = STATUS_OK;
    if (add_cursor) {
        status = sel_set_push(set, selection);
        if (status == STATUS_OK) {
            sel_set_set_primary(set, sel_set_count(set) - 1U);
        }
    } else {
        status = sel_set_assign_single(set, selection);
    }
    if (status != STATUS_OK) {
        return status;
    }

    const bool keep_raw_range = context->ws->mode == MODE_INSERT || !as_cell;
    status = keep_raw_range ? sel_set_normalize(set) : sel_collapse_to_cursor(context->buf, set);
    return status == STATUS_OK ? ed_reset_goals(context) : status;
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
[[nodiscard]] static Selection word_at(const Buffer* buffer, uint64_t offset) {
    assert(buffer != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, buffer);
    const uint64_t snapped = scan_snap(&scan, offset);
    ScanUnit unit = { 0 };
    if (!scan_unit_at(&scan, snapped, &unit)) {
        return scan_cell(&scan, snapped);
    }
    const WordCat category = word_category(unit);
    if (category == WORD_CAT_EOL) {
        return scan_cell(&scan, snapped);
    }

    uint64_t start = unit.start;
    uint64_t end = unit.end;
    ScanUnit neighbor = { 0 };
    while (scan_unit_before(&scan, start, &neighbor) && word_category(neighbor) == category) {
        start = neighbor.start;
    }
    while (scan_unit_at(&scan, end, &neighbor) && word_category(neighbor) == category) {
        end = neighbor.end;
    }
    return sel_from_range(start, end, true);
}

/**
 * clamps a screen cell coordinate into the view text rectangle and maps it to a
 * buffer byte offset.
 *
 * @param context edit context for the target view, must not be null.
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @param out_offset destination for the resolved buffer byte offset, must not be null.
 * @return success on hit test, or a layout or buffer read error.
 */
[[nodiscard]] static ExecStatus hit_byte(
    EditCtx* context,
    uint16_t col,
    uint16_t row,
    uint64_t* out_offset
) {
    assert(context != nullptr);
    assert(out_offset != nullptr);

    const ViewRect rect = editor_view_rect(context);
    assert(rect.w > 0);
    assert(rect.h > 0);
    const LayoutEnv env = editor_layout_env(context);
    const uint16_t last_col = u16_from_u32((uint32_t)rect.x + rect.w - 1U);
    const uint16_t last_row = u16_from_u32((uint32_t)rect.y + rect.h - 1U);
    const uint16_t clamped_col = col < rect.x ? rect.x : (col > last_col ? last_col : col);
    const uint16_t clamped_row = row < rect.y ? rect.y : (row > last_row ? last_row : row);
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
[[nodiscard]] static uint8_t count_click(
    MouseState* mouse,
    const InputEvent* event,
    uint64_t now_ns
) {
    assert(mouse != nullptr);
    assert(event != nullptr);

    const uint16_t col = u16_from_u32(event->as.mouse.column);
    const uint16_t row = u16_from_u32(event->as.mouse.row);
    const bool same_cell = mouse->last_col == col && mouse->last_row == row;
    const bool within_window =
        now_ns >= mouse->last_press_ns && now_ns - mouse->last_press_ns <= MOUSE_DOUBLE_CLICK_NS;
    const bool repeat = mouse->clicks == 1U && same_cell && within_window;
    mouse->clicks = repeat ? 2U : 1U;
    mouse->last_press_ns = now_ns;
    mouse->last_col = col;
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
    uint64_t now_ns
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
 * @param out_pos destination for the resolved anchor position, must not be null.
 * @return success on lookup, or a buffer offset lookup error.
 */
[[nodiscard]] static ExecStatus anchor_position(
    const LayoutEnv* env,
    const ScrollAnchor* anchor,
    AnchorPosition* out_pos
) {
    assert(env != nullptr);
    assert(anchor != nullptr);
    assert(out_pos != nullptr);

    const uint64_t clamped_byte = min_u64(anchor->top_line_byte, buffer_total_bytes(env->buf));
    const ExecStatus status =
        buffer_byte_to_line(env->buf, clamped_byte, &out_pos->line_index, &out_pos->line_start);
    out_pos->row = env->cfg.wrap ? anchor->top_visual_row : 0U;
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
    uint64_t rows
) {
    assert(env != nullptr);
    assert(anchor != nullptr);

    AnchorPosition pos = { 0 };
    ExecStatus status = anchor_position(env, anchor, &pos);
    const uint64_t line_count = buffer_line_count(env->buf);
    while (status == STATUS_OK && rows > 0) {
        const uint64_t in_line = env->cfg.wrap ? layout_count_visual_rows(env, pos.line_start) : 1U;
        assert(in_line >= 1U);
        const uint64_t room = in_line > pos.row ? in_line - pos.row - 1U : 0U;
        if (rows <= room) {
            pos.row += rows;
            break;
        }
        if (pos.line_index + 1U >= line_count) {
            pos.row = in_line - 1U;
            break;
        }
        rows -= room + 1U;
        pos.line_index += 1U;
        pos.row = 0;
        status = buffer_line_start(env->buf, pos.line_index, &pos.line_start);
    }
    anchor->top_line_byte = pos.line_start;
    anchor->top_visual_row = env->cfg.wrap ? pos.row : 0U;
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
    uint64_t rows
) {
    assert(env != nullptr);
    assert(anchor != nullptr);

    AnchorPosition pos = { 0 };
    ExecStatus status = anchor_position(env, anchor, &pos);
    while (status == STATUS_OK && rows > 0) {
        if (pos.row >= rows) {
            pos.row -= rows;
            break;
        }
        if (pos.line_index == 0) {
            pos.row = 0;
            break;
        }
        rows -= pos.row + 1U;
        pos.line_index -= 1U;
        status = buffer_line_start(env->buf, pos.line_index, &pos.line_start);
        if (status == STATUS_OK) {
            const uint64_t in_line =
                env->cfg.wrap ? layout_count_visual_rows(env, pos.line_start) : 1U;
            assert(in_line >= 1U);
            pos.row = in_line - 1U;
        }
    }
    anchor->top_line_byte = pos.line_start;
    anchor->top_visual_row = env->cfg.wrap ? pos.row : 0U;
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
    uint64_t* out_offset
) {
    assert(context != nullptr);
    assert(frame != nullptr);
    assert(out_offset != nullptr);

    const Selection primary = sel_set_primary(context->view->sel);
    if (context->ws->mode == MODE_INSERT && view_id_eq(context->view_id, context->ws->focus)) {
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
    uint64_t cursor,
    bool above
) {
    assert(context != nullptr);
    assert(env != nullptr);
    assert(rect.h > 0);

    uint64_t line_index = 0;
    uint64_t line_start = 0;
    ExecStatus status = buffer_byte_to_line(context->buf, cursor, &line_index, &line_start);
    if (status != STATUS_OK) {
        return status;
    }

    const VisualPos visual = layout_byte_to_visual(env, line_start, cursor);
    const uint16_t gutter = layout_gutter_width(context->buf, &env->cfg, rect.w);
    const ScrollAnchor* anchor = &context->view->anchor;
    const uint64_t horiz_col = env->cfg.wrap ? 0U : anchor->horiz_col;
    const uint64_t raw_rel = visual.col > horiz_col ? visual.col - horiz_col : 0U;
    const uint32_t text_cols = rect.w > gutter ? (uint32_t)rect.w - gutter : 0U;
    const uint64_t rel_col = min_u64(raw_rel, text_cols > 0 ? text_cols - 1U : 0U);
    const uint16_t target_col = u16_from_u32((uint32_t)rect.x + gutter + (uint32_t)rel_col);
    const uint16_t target_row = above ? rect.y : u16_from_u32((uint32_t)rect.y + rect.h - 1U);

    uint64_t byte = 0;
    status = layout_hit_test(env, rect, anchor, (LayoutCell){ target_col, target_row }, &byte);
    return status == STATUS_OK ? set_cursor(context, sel_point(byte), false, true) : status;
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
    uint64_t cursor = 0;
    ExecStatus status = cursor_byte_of(context, frame, &cursor);
    if (status != STATUS_OK) {
        return status;
    }

    ScrollAnchor probe = context->view->anchor;
    status = layout_ensure_cursor_visible(&env, rect.h, &probe, cursor);
    if (status != STATUS_OK) {
        return status;
    }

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
    int32_t rows,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);

    EditCtx context = context_for(workspace, view_id);
    if (rows == 0 || ws_view_text_rect(context.view).h == 0) {
        return STATUS_OK;
    }
    const LayoutEnv env = editor_layout_env(&context);
    ScrollAnchor next = context.view->anchor;
    const ExecStatus status = rows > 0 ? scroll_anchor_down(&env, &next, (uint64_t)rows)
                                       : scroll_anchor_up(&env, &next, (uint64_t)-(int64_t)rows);
    if (status != STATUS_OK) {
        return status;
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
    uint64_t now_ns
) {
    assert(workspace != nullptr);
    assert(event != nullptr);

    ExecStatus status = focus_view(workspace, view_id);
    if (status != STATUS_OK) {
        return status;
    }
    EditCtx context = editor_focus(workspace);
    if (workspace->mode == MODE_INSERT) {
        status = ins_commit(&context);
        if (status != STATUS_OK) {
            return status;
        }
    }

    uint64_t byte = 0;
    status = hit_byte(
        &context, u16_from_u32(event->as.mouse.column), u16_from_u32(event->as.mouse.row), &byte
    );
    if (status != STATUS_OK) {
        return status;
    }

    const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
    const bool add_cursor = (event->as.mouse.mods & KEY_MOD_ALT) != 0;
    workspace->mouse.drag = DRAG_TEXT;
    workspace->mouse.drag_view = view_id.raw;
    workspace->mouse.anchor = byte;
    if (double_click && workspace->mode != MODE_INSERT) {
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
    uint16_t row,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);

    if (row < rect.y) {
        return scroll_view(workspace, view_id, -1, frame);
    }
    if ((uint32_t)row >= (uint32_t)rect.y + rect.h) {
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
    if (!slab_is_live(workspace->views, view_id.raw) || !view_id_eq(view_id, workspace->focus)) {
        workspace->mouse.drag = DRAG_NONE;
        return STATUS_OK;
    }

    EditCtx context = editor_focus(workspace);
    const ViewRect rect = editor_view_rect(&context);
    const uint16_t row = u16_from_u32(event->as.mouse.row);
    ExecStatus status = scroll_drag_edge(workspace, view_id, rect, row, frame);
    if (status != STATUS_OK) {
        return status;
    }

    uint64_t byte = 0;
    status = hit_byte(&context, u16_from_u32(event->as.mouse.column), row, &byte);
    if (status != STATUS_OK) {
        return status;
    }
    if (workspace->mode == MODE_INSERT) {
        const uint64_t anchor = workspace->mouse.anchor;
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
    status = sel_set_assign_single(context.view->sel, selection);
    return status == STATUS_OK ? ed_reset_goals(&context) : status;
}

/**
 * finds a live vertical split border drawn at the given terminal cell.
 *
 * @param workspace active workspace, must not be null.
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @param out_split destination for the matched split identifier, must not be null.
 * @return true when a vertical split divider occupies the cell.
 */
[[nodiscard]] static bool vertical_border_at(
    const Workspace* workspace,
    uint16_t col,
    uint16_t row,
    SplitId* out_split
) {
    assert(workspace != nullptr);
    assert(out_split != nullptr);

    for (uint32_t index = 1; index < slab_capacity(workspace->splits); index += 1U) {
        if (!slab_is_live(workspace->splits, index)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
        const bool on_border = node->kind == SPLIT_VERTICAL && node->has_border
                               && node->border_x == col && row >= node->rect.y
                               && (uint32_t)row < (uint32_t)node->rect.y + node->rect.h;
        if (on_border) {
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
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @param out_split destination for the matched split identifier, must not be null.
 * @return true when a horizontal split edge lies on the cell.
 */
[[nodiscard]] static bool horizontal_edge_at(
    const Workspace* workspace,
    uint16_t col,
    uint16_t row,
    SplitId* out_split
) {
    assert(workspace != nullptr);
    assert(out_split != nullptr);

    for (uint32_t index = 1; index < slab_capacity(workspace->splits); index += 1U) {
        if (!slab_is_live(workspace->splits, index)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
        if (node->kind != SPLIT_HORIZONTAL || node->rect.w == 0 || node->rect.h == 0) {
            continue;
        }
        const SplitNode* first = ws_split_node_const(workspace, node->first);
        const SplitNode* second = ws_split_node_const(workspace, node->second);
        const bool split_shown = first->rect.h > 0 && second->rect.h > 0;
        const uint32_t edge = (uint32_t)first->rect.y + first->rect.h;
        const bool on_edge = split_shown && edge > 0 && (uint32_t)row + 1U == edge
                             && col >= node->rect.x
                             && (uint32_t)col < (uint32_t)node->rect.x + node->rect.w;
        if (on_edge) {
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
 * @param col current pointer column.
 * @param row current pointer row.
 */
static void border_drag(Workspace* workspace, uint16_t col, uint16_t row) {
    assert(workspace != nullptr);

    const SplitId split_id = { .raw = workspace->mouse.drag_split };
    if (!slab_is_live(workspace->splits, split_id.raw)) {
        workspace->mouse.drag = DRAG_NONE;
        return;
    }

    SplitNode* node = ws_split_node(workspace, split_id);
    uint32_t span = 0;
    uint32_t first = 0;
    if (workspace->mouse.border_vertical) {
        if (node->kind != SPLIT_VERTICAL || node->rect.w < 2U) {
            return;
        }
        span = (uint32_t)node->rect.w - 1U;
        first = col > node->rect.x ? (uint32_t)col - node->rect.x : 0U;
    } else {
        if (node->kind != SPLIT_HORIZONTAL || node->rect.h < 1U) {
            return;
        }
        span = node->rect.h;
        first = row + 1U > node->rect.y ? (uint32_t)row + 1U - node->rect.y : 0U;
    }
    first = min_u32(first, span);
    const uint32_t ratio = (first * WS_RATIO_DEN + span - 1U) / span;
    node->ratio = u16_from_u32(max_u32(1U, min_u32(ratio, BORDER_RATIO_MAX)));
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

    if (workspace->mode == MODE_INSERT) {
        EditCtx context = editor_focus(workspace);
        const ExecStatus escape_status = ins_escape(&context);
        if (escape_status != STATUS_OK) {
            return escape_status;
        }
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
    if (!slab_is_live(workspace->buffers, buffer_id.raw)) {
        return STATUS_OK;
    }
    if (hit->kind == HIT_TAB_CLOSE) {
        return close_tab(workspace, buffer_id);
    }

    workspace->mouse.armed_close = 0;
    workspace->tree.focused = false;
    ExecStatus status = leave_insert_for_other_view(workspace, workspace->focus);
    if (status == STATUS_OK && workspace->mode == MODE_INSERT) {
        EditCtx context = editor_focus(workspace);
        status = ins_escape(&context);
    }
    if (status != STATUS_OK) {
        return status;
    }
    comp_close_popups(workspace);
    return ws_set_view_buffer(workspace, workspace->focus, buffer_id);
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
    if (!slab_is_live(workspace->views, view_id.raw)) {
        return STATUS_OK;
    }
    const ExecStatus status = focus_view(workspace, view_id);
    return status == STATUS_OK ? picker_open_diagnostics(workspace) : status;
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
    return double_click ? comp_accept(workspace) : STATUS_OK;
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
    uint64_t now_ns,
    Arena* frame,
    bool* out_handled
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);
    assert(out_handled != nullptr);

    *out_handled = true;
    const uint16_t col = u16_from_u32(event->as.mouse.column);
    const uint16_t row = u16_from_u32(event->as.mouse.row);
    const HitRegion* hit = hit_map_find(&workspace->mouse.hits, col, row);

    switch (workspace->mode) {
    case MODE_PICKER:
        if (hit != nullptr && hit->kind == HIT_PICKER_ITEM) {
            const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
            return picker_click(workspace, frame, hit->index, double_click);
        }
        return STATUS_OK;
    case MODE_COMMAND:
        if (hit != nullptr && hit->kind == HIT_PROMPT_ITEM) {
            const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
            return ex_prompt_click_candidate(workspace, frame, hit->index, double_click);
        }
        return STATUS_OK;
    case MODE_NORMAL:
    case MODE_INSERT:
    case MODE_SELECT:
        if (hit != nullptr && hit->kind == HIT_POPUP_ITEM && workspace->comp.open) {
            const bool double_click = consume_double_click(&workspace->mouse, event, now_ns);
            return popup_press(workspace, hit, double_click);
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
    uint64_t now_ns,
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

    const uint16_t col = u16_from_u32(event->as.mouse.column);
    const uint16_t row = u16_from_u32(event->as.mouse.row);
    const HitRegion* hit = hit_map_find(&workspace->mouse.hits, col, row);
    status = press_chrome_hit(workspace, hit, &handled);
    if (handled || status != STATUS_OK) {
        return status;
    }

    uint32_t tree_index = 0;
    if (tree_view_row_at(workspace, col, row, &tree_index)) {
        status = leave_insert_for_other_view(workspace, workspace->focus);
        if (status != STATUS_OK) {
            return status;
        }
        return tree_click(workspace, frame, tree_index);
    }

    SplitId split = SPLIT_NULL;
    if (vertical_border_at(workspace, col, row, &split)) {
        workspace->mouse.drag = DRAG_BORDER;
        workspace->mouse.drag_split = split.raw;
        workspace->mouse.border_vertical = true;
        return STATUS_OK;
    }

    const ViewId view = view_at(workspace, col, row);
    if (view_id_is_null(view)) {
        return STATUS_OK;
    }
    if (is_status_row(ws_view_const(workspace, view), row)) {
        if (horizontal_edge_at(workspace, col, row, &split)) {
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

    const uint16_t col = u16_from_u32(event->as.mouse.column);
    const uint16_t row = u16_from_u32(event->as.mouse.row);
    const bool down = event->as.mouse.action == MOUSE_WHEEL_DOWN;

    switch (workspace->mode) {
    case MODE_PICKER: {
        const HitRegion* hit = hit_map_find(&workspace->mouse.hits, col, row);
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

    const int32_t rows = down ? (int32_t)MOUSE_WHEEL_ROWS : -(int32_t)MOUSE_WHEEL_ROWS;
    if (workspace->tree_cols > 0 && col < workspace->tree_cols) {
        tree_scroll_rows(workspace, rows);
        return STATUS_OK;
    }
    const ViewId view_id = view_at(workspace, col, row);
    return view_id_is_null(view_id) ? STATUS_OK : scroll_view(workspace, view_id, rows, frame);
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
        border_drag(
            workspace, u16_from_u32(event->as.mouse.column), u16_from_u32(event->as.mouse.row)
        );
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
    uint64_t now_ns,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);
    assert(event->kind == INPUT_EVENT_MOUSE);

    const bool out_of_bounds =
        event->as.mouse.column >= workspace->cols || event->as.mouse.row >= workspace->rows;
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
