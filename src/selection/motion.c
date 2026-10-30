#include "selection/motion.h"

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/word.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    Selection sel;
    uint64_t idx;
    uint32_t goal;
} Tagged;

void goal_cols_init(GoalCols* goals) {
    assert(goals != nullptr);
    heap_buf_init(&goals->cols);
}

void goal_cols_destroy(GoalCols* goals) {
    assert(goals != nullptr);
    heap_buf_destroy(&goals->cols);
}

[[nodiscard]] ExecStatus goal_cols_reset(GoalCols* goals, uint64_t count) {
    assert(goals != nullptr);
    ExecStatus st = heap_buf_resize(&goals->cols, count * (uint64_t)sizeof(uint32_t));
    if (st != STATUS_OK) {
        return st;
    }
    core_memset(goals->cols.data, 0xFF, goals->cols.len);
    return STATUS_OK;
}

uint32_t goal_cols_get(const GoalCols* goals, uint64_t index) {
    assert(goals != nullptr);
    if ((index + 1) * sizeof(uint32_t) > goals->cols.len) {
        return GOAL_COL_NONE;
    }
    return ((const uint32_t*)goals->cols.data)[index];
}

static uint64_t last_cell_of(Scan* s, ScanLine line) {
    return line.content_end > line.start ? scan_prev_boundary(s, line.content_end) : line.start;
}

static uint64_t position_at_column(const MotionCtx* ctx, Scan* s, ScanLine line, uint64_t goal) {
    uint64_t col = 0;
    uint64_t p = line.start;
    ScanUnit unit = { 0 };
    while (p < line.content_end && scan_unit_at(s, p, &unit)) {
        uint64_t width = scan_unit_width(s, unit, col, ctx->tabstop, ctx->width_mode);
        if (col + width > goal) {
            return p;
        }
        col += width;
        p = unit.end;
    }
    return last_cell_of(s, line);
}

static Selection finish_cursor(Scan* s, MotionSpec spec, Selection sel, uint64_t cursor) {
    if (spec.extend) {
        return scan_place(s, scan_extend_anchor(s, sel), cursor);
    }
    return scan_cell(s, cursor);
}

static Selection move_horizontal(Scan* s, MotionSpec spec, Selection sel) {
    uint64_t c = scan_cursor(s, sel);
    for (uint32_t i = 0; i < spec.count; i += 1) {
        uint64_t next = spec.kind == MOTION_RIGHT ? scan_next_boundary(s, c)
                                                  : scan_prev_boundary(s, c);
        if (next == c) {
            break;
        }
        c = next;
    }
    return finish_cursor(s, spec, sel, c);
}

static Selection move_vertical(
    const MotionCtx* ctx,
    Scan* s,
    MotionSpec spec,
    Selection sel,
    uint32_t* goal
) {
    uint64_t c = scan_cursor(s, sel);
    uint64_t line = scan_line_of(s, c);
    uint64_t goal_col = *goal;
    if (*goal == GOAL_COL_NONE) {
        ScanLine from = { 0 };
        scan_line_at(s, line, &from);
        goal_col = scan_column_of(s, ctx->tabstop, ctx->width_mode, from.start, c);
    }
    uint64_t target = line;
    if (spec.kind == MOTION_DOWN) {
        target = min_u64(scan_last_line(s), line + spec.count);
    } else {
        target = line - min_u64(line, spec.count);
    }
    ScanLine to = { 0 };
    scan_line_at(s, target, &to);
    uint64_t pos = position_at_column(ctx, s, to, goal_col);
    *goal = u32_from_u64(min_u64(goal_col, GOAL_COL_NONE - 1));
    return finish_cursor(s, spec, sel, pos);
}

static Selection move_word(Scan* s, MotionSpec spec, Selection sel) {
    WordTarget target = WORD_NEXT_START;
    bool long_word = false;
    switch (spec.kind) {
    case MOTION_LONG_WORD_NEXT_START:
        long_word = true;
        [[fallthrough]];
    case MOTION_WORD_NEXT_START:
        target = WORD_NEXT_START;
        break;
    case MOTION_LONG_WORD_NEXT_END:
        long_word = true;
        [[fallthrough]];
    case MOTION_WORD_NEXT_END:
        target = WORD_NEXT_END;
        break;
    case MOTION_LONG_WORD_PREV_START:
        long_word = true;
        [[fallthrough]];
    case MOTION_WORD_PREV_START:
        target = WORD_PREV_START;
        break;
    default:
        assert(false);
    }
    Selection range = word_move(s, target, long_word, sel, spec.count);
    if (!spec.extend) {
        if (range.anchor == range.head && range.head < s->total) {
            range.head = scan_next_boundary(s, range.head);
        }
        return range;
    }
    uint64_t c = range.anchor < range.head ? scan_prev_boundary(s, range.head) : range.head;
    return scan_place(s, scan_extend_anchor(s, sel), c);
}

static bool unit_matches(Scan* s, ScanUnit unit, ByteSlice target) {
    return unit.end - unit.start == target.len && slice_eq(scan_unit_bytes(s, unit), target);
}

static bool find_forward(
    Scan* s,
    ScanLine line,
    uint64_t from,
    ByteSlice target,
    uint32_t count,
    ScanUnit* out
) {
    uint64_t p = from;
    uint32_t left = count;
    while (p < line.content_end && scan_unit_at(s, p, out)) {
        if (unit_matches(s, *out, target)) {
            left -= 1;
            if (left == 0) {
                return true;
            }
        }
        p = out->end;
    }
    return false;
}

static bool find_backward(
    Scan* s,
    ScanLine line,
    uint64_t from,
    ByteSlice target,
    uint32_t count,
    ScanUnit* out
) {
    uint64_t p = from;
    uint32_t left = count;
    while (p > line.start && scan_unit_before(s, p, out)) {
        if (unit_matches(s, *out, target)) {
            left -= 1;
            if (left == 0) {
                return true;
            }
        }
        p = out->start;
    }
    return false;
}

static Selection move_find(Scan* s, MotionSpec spec, Selection sel) {
    if (spec.target.len == 0) {
        return sel;
    }
    uint64_t c = scan_cursor(s, sel);
    ScanLine line = { 0 };
    scan_line_at(s, scan_line_of(s, c), &line);
    ScanUnit match = { 0 };
    uint64_t cursor = c;
    switch (spec.kind) {
    case MOTION_FIND_NEXT:
    case MOTION_TILL_NEXT:
        if (!find_forward(s, line, scan_next_boundary(s, c), spec.target, spec.count, &match)) {
            return sel;
        }
        cursor = spec.kind == MOTION_FIND_NEXT ? match.start : scan_prev_boundary(s, match.start);
        break;
    case MOTION_FIND_PREV:
    case MOTION_TILL_PREV:
        if (!find_backward(s, line, c, spec.target, spec.count, &match)) {
            return sel;
        }
        cursor = spec.kind == MOTION_FIND_PREV ? match.start : match.end;
        break;
    default:
        assert(false);
    }
    uint64_t anchor_cell = spec.extend ? scan_extend_anchor(s, sel) : c;
    return scan_place(s, anchor_cell, cursor);
}

static Selection select_line(Scan* s, MotionSpec spec, Selection sel) {
    uint64_t first = scan_line_of(s, sel_start(sel));
    uint64_t last = first;
    if (!sel_is_empty(sel)) {
        last = scan_line_of(s, sel_end(sel) - 1);
    }
    uint64_t start = scan_line_start_or_total(s, first);
    uint64_t full_end = scan_line_start_or_total(s, last + 1);
    bool already_full = start < full_end && sel_start(sel) == start && sel_end(sel) == full_end;
    uint64_t reach = already_full ? last + (uint64_t)spec.count + 1 : last + (uint64_t)spec.count;
    return (Selection){ .anchor = start, .head = scan_line_start_or_total(s, reach) };
}

static uint64_t goto_fixed_line_start(Scan* s, MotionSpec spec) {
    ScanLine line = { 0 };
    if (spec.kind == MOTION_GOTO_LINE) {
        scan_line_at(s, min_u64(scan_last_line(s), (uint64_t)spec.count - 1), &line);
        return line.start;
    }
    uint64_t last = scan_last_line(s);
    scan_line_at(s, last, &line);
    if (last > 0 && line.start == s->total) {
        scan_line_at(s, last - 1, &line);
    }
    return line.start;
}

static Selection goto_line(Scan* s, MotionSpec spec, Selection sel, uint64_t fixed_pos) {
    uint64_t c = scan_cursor(s, sel);
    ScanLine line = { 0 };
    uint64_t pos = c;
    switch (spec.kind) {
    case MOTION_GOTO_LINE:
    case MOTION_GOTO_LAST_LINE:
        pos = fixed_pos;
        break;
    case MOTION_GOTO_LINE_START:
        scan_line_at(s, scan_line_of(s, c), &line);
        pos = line.start;
        break;
    case MOTION_GOTO_LINE_END:
        scan_line_at(s, scan_line_of(s, c), &line);
        pos = last_cell_of(s, line);
        break;
    case MOTION_GOTO_FIRST_NONBLANK: {
        scan_line_at(s, scan_line_of(s, c), &line);
        pos = last_cell_of(s, line);
        uint64_t p = line.start;
        ScanUnit unit = { 0 };
        while (p < line.content_end && scan_unit_at(s, p, &unit)) {
            if (word_category(unit) != WORD_CAT_SPACE) {
                pos = p;
                break;
            }
            p = unit.end;
        }
        break;
    }
    default:
        assert(false);
    }
    return finish_cursor(s, spec, sel, pos);
}

static Selection apply_one(
    const MotionCtx* ctx,
    Scan* s,
    MotionSpec spec,
    Selection sel,
    uint32_t* goal,
    uint64_t fixed_pos
) {
    switch (spec.kind) {
    case MOTION_LEFT:
    case MOTION_RIGHT:
        return move_horizontal(s, spec, sel);
    case MOTION_UP:
    case MOTION_DOWN:
        return move_vertical(ctx, s, spec, sel, goal);
    case MOTION_WORD_NEXT_START:
    case MOTION_WORD_NEXT_END:
    case MOTION_WORD_PREV_START:
    case MOTION_LONG_WORD_NEXT_START:
    case MOTION_LONG_WORD_NEXT_END:
    case MOTION_LONG_WORD_PREV_START:
        return move_word(s, spec, sel);
    case MOTION_FIND_NEXT:
    case MOTION_TILL_NEXT:
    case MOTION_FIND_PREV:
    case MOTION_TILL_PREV:
        return move_find(s, spec, sel);
    case MOTION_SELECT_LINE:
        return select_line(s, spec, sel);
    case MOTION_GOTO_LINE:
    case MOTION_GOTO_LAST_LINE:
    case MOTION_GOTO_LINE_START:
    case MOTION_GOTO_LINE_END:
    case MOTION_GOTO_FIRST_NONBLANK:
        return goto_line(s, spec, sel, fixed_pos);
    }
    return sel;
}

static int32_t compare_tagged(const void* lhs, const void* rhs) {
    const Tagged* a = lhs;
    const Tagged* b = rhs;
    uint64_t as = sel_start(a->sel);
    uint64_t bs = sel_start(b->sel);
    if (as != bs) {
        return as < bs ? -1 : 1;
    }
    uint64_t ae = sel_end(a->sel);
    uint64_t be = sel_end(b->sel);
    if (ae != be) {
        return ae < be ? -1 : 1;
    }
    if (a->idx != b->idx) {
        return a->idx < b->idx ? -1 : 1;
    }
    return 0;
}

static uint64_t compact_goals(
    const Tagged* sorted,
    uint64_t count,
    uint64_t old_primary,
    uint32_t* goals
) {
    uint64_t groups = 0;
    uint64_t group_start = 0;
    uint64_t group_end = 0;
    for (uint64_t i = 0; i < count; i += 1) {
        Selection sel = sorted[i].sel;
        bool merges = false;
        if (i > 0) {
            bool point_group = group_start == group_end;
            merges = sel_start(sel) < group_end ||
                     (sel_start(sel) == group_end && sel_is_empty(sel) && point_group);
        }
        if (!merges) {
            goals[groups] = sorted[i].goal;
            groups += 1;
            group_start = sel_start(sel);
            group_end = sel_end(sel);
        } else {
            group_end = max_u64(group_end, sel_end(sel));
        }
        if (sorted[i].idx == old_primary) {
            goals[groups - 1] = sorted[i].goal;
        }
    }
    return groups;
}

static ExecStatus finish_with_goals(SelectionSet* set, GoalCols* goals) {
    uint64_t count = sel_set_count(set);
    HeapBuf tmp = { 0 };
    heap_buf_init(&tmp);
    ExecStatus st = heap_buf_resize(&tmp, count * (uint64_t)sizeof(Tagged));
    if (st != STATUS_OK) {
        heap_buf_destroy(&tmp);
        return st;
    }
    Tagged* tagged = (Tagged*)tmp.data;
    uint32_t* cols = (uint32_t*)goals->cols.data;
    const Selection* items = sel_set_items(set);
    for (uint64_t i = 0; i < count; i += 1) {
        tagged[i] = (Tagged){ .sel = items[i], .idx = i, .goal = cols[i] };
    }
    qsort(tagged, count, sizeof(Tagged), compare_tagged);
    Selection* out = sel_set_items_mut(set);
    uint64_t old_primary = set->primary;
    for (uint64_t i = 0; i < count; i += 1) {
        out[i] = tagged[i].sel;
        cols[i] = tagged[i].goal;
        if (tagged[i].idx == old_primary) {
            set->primary = i;
        }
    }
    st = sel_set_normalize(set);
    if (st == STATUS_OK && sel_set_count(set) != count) {
        uint64_t groups = compact_goals(tagged, count, old_primary, cols);
        if (groups == sel_set_count(set)) {
            st = heap_buf_resize(&goals->cols, groups * (uint64_t)sizeof(uint32_t));
        } else {
            st = goal_cols_reset(goals, sel_set_count(set));
        }
    }
    heap_buf_destroy(&tmp);
    return st;
}

[[nodiscard]] ExecStatus motion_apply(
    const MotionCtx* ctx,
    SelectionSet* set,
    GoalCols* goals,
    MotionSpec spec
) {
    assert(ctx != nullptr);
    assert(set != nullptr);
    assert(spec.count >= 1);
    assert(ctx->tabstop >= 1);
    uint64_t count = sel_set_count(set);
    if (goals != nullptr && goals->cols.len != count * (uint64_t)sizeof(uint32_t)) {
        ExecStatus reset = goal_cols_reset(goals, count);
        if (reset != STATUS_OK) {
            return reset;
        }
    }
    bool vertical = spec.kind == MOTION_UP || spec.kind == MOTION_DOWN;
    Scan scan = { 0 };
    scan_init(&scan, ctx->buf);
    uint64_t fixed_pos = 0;
    if (spec.kind == MOTION_GOTO_LINE || spec.kind == MOTION_GOTO_LAST_LINE) {
        fixed_pos = goto_fixed_line_start(&scan, spec);
    }
    uint32_t scratch_goal = GOAL_COL_NONE;
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        uint32_t* goal = &scratch_goal;
        if (goals != nullptr) {
            goal = &((uint32_t*)goals->cols.data)[i];
        }
        if (!vertical) {
            *goal = GOAL_COL_NONE;
        }
        Selection sel = items[i];
        sel.anchor = scan_snap(&scan, sel.anchor);
        sel.head = scan_snap(&scan, sel.head);
        items[i] = apply_one(ctx, &scan, spec, sel, goal, fixed_pos);
        scratch_goal = GOAL_COL_NONE;
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    if (goals == nullptr || sel_set_is_normalized(set)) {
        return sel_set_normalize(set);
    }
    return finish_with_goals(set, goals);
}
