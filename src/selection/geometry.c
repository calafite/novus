#include "selection/geometry.h"

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

[[nodiscard]] ExecStatus sel_collapse_to_cursor(const Buffer* buf, SelectionSet* set) {
    assert(buf != nullptr);
    assert(set != nullptr);
    Scan scan = { 0 };
    scan_init(&scan, buf);
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        Selection sel = items[i];
        sel.anchor = scan_snap(&scan, sel.anchor);
        sel.head = scan_snap(&scan, sel.head);
        items[i] = scan_cell(&scan, scan_cursor(&scan, sel));
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}

[[nodiscard]] ExecStatus sel_flip(SelectionSet* set) {
    assert(set != nullptr);
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t anchor = items[i].anchor;
        items[i].anchor = items[i].head;
        items[i].head = anchor;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus sel_keep_primary(SelectionSet* set) {
    assert(set != nullptr);
    if (sel_set_count(set) == 0) {
        return STATUS_OK;
    }
    return sel_set_assign_single(set, sel_set_primary(set));
}

[[nodiscard]] ExecStatus sel_select_all(const Buffer* buf, SelectionSet* set) {
    assert(buf != nullptr);
    assert(set != nullptr);
    return sel_set_assign_single(
        set, (Selection){ .anchor = 0, .head = buffer_total_bytes(buf) }
    );
}

static bool position_at_exact_column(
    const MotionCtx* ctx,
    Scan* s,
    ScanLine line,
    uint64_t goal,
    uint64_t* out
) {
    uint64_t col = 0;
    uint64_t p = line.start;
    ScanUnit unit = { 0 };
    while (col < goal && p < line.content_end && scan_unit_at(s, p, &unit)) {
        col += scan_unit_width(s, unit, col, ctx->tabstop, ctx->width_mode);
        p = unit.end;
    }
    *out = p;
    return col == goal;
}

typedef struct {
    uint64_t anchor_line;
    uint64_t cursor_line;
    uint64_t anchor_col;
    uint64_t cursor_col;
    uint64_t height;
    bool forward;
} Shape;

static Shape shape_of(const MotionCtx* ctx, Scan* s, Selection sel) {
    uint64_t cursor = scan_cursor(s, sel);
    Shape shape = { 0 };
    ScanLine line = { 0 };
    shape.anchor_line = scan_line_of(s, sel.anchor);
    scan_line_at(s, shape.anchor_line, &line);
    shape.anchor_col = scan_column_of(s, ctx->tabstop, ctx->width_mode, line.start, sel.anchor);
    shape.cursor_line = scan_line_of(s, cursor);
    scan_line_at(s, shape.cursor_line, &line);
    shape.cursor_col = scan_column_of(s, ctx->tabstop, ctx->width_mode, line.start, cursor);
    uint64_t lo = min_u64(shape.anchor_line, shape.cursor_line);
    uint64_t hi = max_u64(shape.anchor_line, shape.cursor_line);
    shape.height = hi - lo + 1;
    shape.forward = sel.head > sel.anchor;
    return shape;
}

static bool shifted_copy(
    const MotionCtx* ctx,
    Scan* s,
    const Shape* shape,
    Selection sel,
    SelCopyDir dir,
    uint64_t offset,
    Selection* out
) {
    bool down = dir == SEL_COPY_DOWN;
    uint64_t a_line = down ? shape->anchor_line + offset : shape->anchor_line - offset;
    uint64_t c_line = down ? shape->cursor_line + offset : shape->cursor_line - offset;
    ScanLine a_info = { 0 };
    ScanLine c_info = { 0 };
    scan_line_at(s, a_line, &a_info);
    scan_line_at(s, c_line, &c_info);
    uint64_t a_pos = 0;
    uint64_t c_pos = 0;
    if (!position_at_exact_column(ctx, s, a_info, shape->anchor_col, &a_pos) ||
        !position_at_exact_column(ctx, s, c_info, shape->cursor_col, &c_pos)) {
        return false;
    }
    if (sel.head > sel.anchor) {
        *out = (Selection){ .anchor = a_pos, .head = scan_next_boundary(s, c_pos) };
    } else if (sel.head < sel.anchor) {
        *out = (Selection){ .anchor = a_pos, .head = c_pos };
    } else {
        *out = sel_point(a_pos);
    }
    return true;
}

[[nodiscard]] ExecStatus sel_copy_to_line(
    const MotionCtx* ctx,
    SelectionSet* set,
    SelCopyDir dir,
    uint32_t count
) {
    assert(ctx != nullptr);
    assert(set != nullptr);
    assert(count >= 1);
    Scan scan = { 0 };
    scan_init(&scan, ctx->buf);
    uint64_t original = sel_set_count(set);
    uint64_t primary = set->primary;
    uint64_t new_primary = primary;
    uint64_t last_line = scan_last_line(&scan);
    for (uint64_t i = 0; i < original; i += 1) {
        Selection sel = sel_set_items(set)[i];
        sel.anchor = scan_snap(&scan, sel.anchor);
        sel.head = scan_snap(&scan, sel.head);
        Shape shape = shape_of(ctx, &scan, sel);
        uint32_t made = 0;
        for (uint64_t step = 1; made < count; step += 1) {
            Selection copy = { 0 };
            uint64_t offset = step * shape.height;
            bool in_range = dir == SEL_COPY_DOWN
                ? max_u64(shape.anchor_line, shape.cursor_line) + offset <= last_line
                : min_u64(shape.anchor_line, shape.cursor_line) >= offset;
            if (!in_range) {
                break;
            }
            if (!shifted_copy(ctx, &scan, &shape, sel, dir, offset, &copy)) {
                continue;
            }
            ExecStatus st = sel_set_push(set, copy);
            if (st != STATUS_OK) {
                return st;
            }
            if (i == primary) {
                new_primary = sel_set_count(set) - 1;
            }
            made += 1;
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    set->primary = new_primary;
    return sel_set_normalize(set);
}
