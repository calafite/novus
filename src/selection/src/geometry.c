/*
 * author: Walter Linhares
 * created: 2026-10-09
 * modified: 2027-01-01
 */
#include "selection/geometry.h"

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"

#include <assert.h>

typedef struct {
    u64 anchor_line;
    u64 cursor_line;
    u64 anchor_col;
    u64 cursor_col;
    u64 height;
    bool forward;
} SelectionShape;

typedef struct {
    const MotionCtx* context;
    Scan* scan;
    const SelectionShape* shape;
    Selection original;
    SelCopyDir direction;
    u64 offset;
} CopyRequest;

/**
 * collapse every selection in a set to its block cursor cell and re-normalize.
 *
 * @param buffer non-null buffer providing grapheme boundaries
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] ExecStatus sel_collapse_cursor(const Buffer* buffer, SelectionSet* set) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    Scan scan = { 0 };
    scan_init(&scan, buffer);
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        Selection current = items[index];
        current.anchor = scan_snap(&scan, current.anchor);
        current.head = scan_snap(&scan, current.head);
        items[index] = scan_cell(&scan, scan_cursor(&scan, current));
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}

/**
 * reverse the anchor and head direction of every selection in a set.
 *
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success
 */
[[nodiscard]] ExecStatus sel_set_flip(SelectionSet* set) {
    assert(set != nullptr);
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        items[index] = sel_flip(items[index]);
    }
    return STATUS_OK;
}

/**
 * discard all selections except the primary one.
 *
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success or growth error
 */
[[nodiscard]] ExecStatus sel_keep_primary(SelectionSet* set) {
    assert(set != nullptr);
    if (sel_set_count(set) == 0U) {
        return STATUS_OK;
    }
    return sel_set_assign_single(set, sel_set_primary(set));
}

/**
 * replace a selection set with a single selection covering the entire buffer.
 *
 * @param buffer non-null buffer whose full byte range is selected
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success or growth error
 */
[[nodiscard]] ExecStatus sel_select_all(const Buffer* buffer, SelectionSet* set) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    return sel_set_assign_single(
        set, (Selection){ .anchor = 0U, .head = buffer_total_bytes(buffer) }
    );
}

/**
 * locate the byte offset on line matching goal display column exactly.
 *
 * @param context motion context specifying tabstop and width mode
 * @param scan active buffer scanner
 * @param line line span to traverse
 * @param goal target display column
 * @param out_position non-null output receiving the matching byte offset
 * @return true when a grapheme boundary lands exactly on goal
 */
[[nodiscard]] static bool position_at_exact_column(
    const MotionCtx* context,
    Scan* scan,
    ScanLine line,
    u64 goal,
    u64* out_position
) {
    u64 column = 0U;
    u64 position = line.start;
    ScanUnit unit = { 0 };
    while (column < goal && position < line.content_end) {
        if (!scan_unit_at(scan, position, &unit)) {
            break;
        }
        column += scan_unit_width(scan, unit, column, context->tabstop, context->width_mode);
        position = unit.end;
    }
    *out_position = position;
    return column == goal;
}

/**
 * measure line indices, display columns, and height of a snapped selection.
 *
 * @param context motion context specifying tabstop and width mode
 * @param scan active buffer scanner
 * @param selection snapped selection to measure
 * @return measured shape record
 */
[[nodiscard]] static SelectionShape shape_of(
    const MotionCtx* context,
    Scan* scan,
    Selection selection
) {
    const u64 cursor = scan_cursor(scan, selection);
    SelectionShape shape = { 0 };
    ScanLine line = { 0 };
    shape.anchor_line = scan_line_of(scan, selection.anchor);
    scan_line_at(scan, shape.anchor_line, &line);
    ScanSpan anchor_span = { .line_start = line.start, .position = selection.anchor };
    shape.anchor_col = scan_column_of(scan, context->tabstop, context->width_mode, anchor_span);
    shape.cursor_line = scan_line_of(scan, cursor);
    scan_line_at(scan, shape.cursor_line, &line);
    ScanSpan cursor_span = { .line_start = line.start, .position = cursor };
    shape.cursor_col = scan_column_of(scan, context->tabstop, context->width_mode, cursor_span);
    const u64 low = min_u64(shape.anchor_line, shape.cursor_line);
    const u64 high = max_u64(shape.anchor_line, shape.cursor_line);
    shape.height = high - low + 1U;
    shape.forward = selection.head > selection.anchor;
    return shape;
}

/**
 * construct a vertically shifted copy when both endpoints align on grapheme boundaries.
 *
 * @param request copy geometry, scanner, direction, and line offset
 * @param out_copy non-null output receiving the copied selection
 * @return true when both anchor and cursor columns aligned on the target lines
 */
[[nodiscard]] static bool shifted_copy(const CopyRequest* request, Selection* out_copy) {
    const bool down = request->direction == SEL_COPY_DOWN;
    u64 anchor_line = request->shape->anchor_line - request->offset;
    u64 cursor_line = request->shape->cursor_line - request->offset;
    if (down) {
        anchor_line = request->shape->anchor_line + request->offset;
        cursor_line = request->shape->cursor_line + request->offset;
    }
    ScanLine anchor_info = { 0 };
    ScanLine cursor_info = { 0 };
    scan_line_at(request->scan, anchor_line, &anchor_info);
    scan_line_at(request->scan, cursor_line, &cursor_info);
    u64 anchor_pos = 0U;
    u64 cursor_pos = 0U;
    const bool anchor_ok = position_at_exact_column(
        request->context, request->scan, anchor_info, request->shape->anchor_col, &anchor_pos
    );
    if (!anchor_ok) {
        return false;
    }
    const bool cursor_ok = position_at_exact_column(
        request->context, request->scan, cursor_info, request->shape->cursor_col, &cursor_pos
    );
    if (!cursor_ok) {
        return false;
    }
    if (request->original.head > request->original.anchor) {
        *out_copy = (Selection){
            .anchor = anchor_pos,
            .head = scan_next_boundary(request->scan, cursor_pos),
        };
    } else if (request->original.head < request->original.anchor) {
        *out_copy = (Selection){ .anchor = anchor_pos, .head = cursor_pos };
    } else {
        *out_copy = sel_point(anchor_pos);
    }
    return true;
}

/**
 * append the line copies of every selection to a set and normalize it.
 *
 * @param context non-null motion context describing buffer, tabstop, and width mode
 * @param set non-null selection set to extend; left partly extended on failure
 * @param direction upward or downward copy direction
 * @param count positive number of copies to create per selection
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] static ExecStatus append_copies(
    const MotionCtx* context,
    SelectionSet* set,
    SelCopyDir direction,
    u32 count
) {
    assert(context != nullptr);
    assert(set != nullptr);
    assert(count >= 1U);
    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    const u64 original_count = sel_set_count(set);
    const u64 primary = sel_set_primary_index(set);
    u64 new_primary = primary;
    const u64 last_line = scan_last_line(&scan);
    for (u64 index = 0U; index < original_count; index += 1U) {
        Selection current = sel_set_items(set)[index];
        current.anchor = scan_snap(&scan, current.anchor);
        current.head = scan_snap(&scan, current.head);
        const SelectionShape shape = shape_of(context, &scan, current);
        u32 made = 0U;
        for (u64 step = 1U; made < count; step += 1U) {
            const u64 offset = step * shape.height;
            bool in_range = min_u64(shape.anchor_line, shape.cursor_line) >= offset;
            if (direction == SEL_COPY_DOWN) {
                in_range = max_u64(shape.anchor_line, shape.cursor_line) + offset <= last_line;
            }
            if (!in_range) {
                break;
            }
            const CopyRequest request = {
                .context = context,
                .scan = &scan,
                .shape = &shape,
                .original = current,
                .direction = direction,
                .offset = offset,
            };
            Selection copy = { 0 };
            if (!shifted_copy(&request, &copy)) {
                continue;
            }
            TRY(sel_set_push(set, copy));
            if (index == primary) {
                new_primary = sel_set_count(set) - 1U;
            }
            made += 1U;
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    sel_set_set_primary(set, new_primary);
    return sel_set_normalize(set);
}

/**
 * copy every selection upward or downward by line count steps.
 *
 * @param context non-null motion context describing buffer, tabstop, and width mode
 * @param set non-null selection set augmented and normalized in place; unchanged on failure
 * @param direction upward or downward copy direction
 * @param count positive number of copies to create per selection
 * @return execution status; STATUS_OK on success or read/allocation error
 */
[[nodiscard]] ExecStatus sel_copy_line(
    const MotionCtx* context,
    SelectionSet* set,
    SelCopyDir direction,
    u32 count
) {
    assert(context != nullptr);
    assert(set != nullptr);
    SelectionSet* copies = nullptr;
    TRY(sel_set_clone(buffer_allocator(context->buf), set, &copies));
    const ExecStatus status = append_copies(context, copies, direction, count);
    if (status == STATUS_OK) {
        sel_set_swap(set, copies);
    }
    sel_set_destroy(copies);
    return status;
}
