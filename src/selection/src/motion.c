/*
 * author: Walter Linhares
 * created: 2026-10-08
 * modified: 2027-01-01
 */
#include "selection/motion.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/word.h"

#include <assert.h>
#include <stdlib.h>

typedef struct {
    Selection selection;
    u64 index;
    u32 goal;
} TaggedSelection;

typedef struct {
    Scan* scan;
    ScanLine line;
    u64 from;
    ByteSlice target;
    u32 count;
} FindRequest;

typedef struct {
    const MotionCtx* context;
    Scan* scan;
    MotionSpec spec;
    u64 fixed_pos;
} MotionRun;

/**
 * initialize an empty goal-column array bound to allocator.
 *
 * @param goals non-null goal column store to initialize
 * @param allocator valid allocator owning goal column storage
 */
void goal_cols_init(GoalCols* goals, Allocator allocator) {
    assert(goals != nullptr);
    assert(allocator_is_valid(allocator));
    goals->allocator = allocator;
    goals->cols = nullptr;
}

/**
 * release memory owned by a goal-column array.
 *
 * @param goals non-null goal column store to destroy
 */
void goal_cols_destroy(GoalCols* goals) {
    assert(goals != nullptr);
    byte_buffer_destroy(goals->cols);
    goals->cols = nullptr;
}

/**
 * resize and clear goal columns to GOAL_COL_NONE for count selections.
 *
 * @param goals non-null goal column store to reset
 * @param count number of selection slots to prepare
 * @return execution status; STATUS_OK on success or OOM error
 */
[[nodiscard]] ExecStatus goal_cols_reset(GoalCols* goals, u64 count) {
    assert(goals != nullptr);
    if (goals->cols == nullptr) {
        TRY(byte_buffer_create(goals->allocator, 0, &goals->cols));
    }
    TRY(byte_buffer_resize(goals->cols, count * static_cast(u64, sizeof(u32))));
    core_memset(byte_buffer_mutable_data(goals->cols), 0xFF, byte_buffer_length(goals->cols));
    return STATUS_OK;
}

/**
 * read the stored goal display column for one selection index.
 *
 * @param goals non-null goal column store to inspect
 * @param index zero-based selection index
 * @return saved display column or GOAL_COL_NONE
 */
[[nodiscard]] u32 goal_cols_get(const GoalCols* goals, u64 index) {
    assert(goals != nullptr);
    if ((index + 1U) * static_cast(u64, sizeof(u32)) > byte_buffer_length(goals->cols)) {
        return GOAL_COL_NONE;
    }
    return reinterpret_cast(const u32*, byte_buffer_data(goals->cols))[index];
}

/**
 * return the byte offset of the last grapheme cell on a line.
 *
 * @param scan active buffer scanner
 * @param line line bounds to inspect
 * @return start of final grapheme, or line start when empty
 */
[[nodiscard]] static u64 last_cell_of(Scan* scan, ScanLine line) {
    if (line.content_end > line.start) {
        return scan_prev_boundary(scan, line.content_end);
    }
    return line.start;
}

/**
 * find the grapheme offset containing the requested display column on line.
 *
 * @param context motion context specifying tabstop and width mode
 * @param scan active buffer scanner
 * @param line target line bounds
 * @param goal desired display column
 * @return byte offset clamped to the final cell on the line
 */
[[nodiscard]] static u64 position_at_column(
    const MotionCtx* context,
    Scan* scan,
    ScanLine line,
    u64 goal
) {
    u64 column = 0U;
    u64 position = line.start;
    ScanUnit unit = { 0 };
    while (position < line.content_end && scan_unit_at(scan, position, &unit)) {
        const u64 width =
            scan_unit_width(scan, unit, column, context->tabstop, context->width_mode);
        if (column + width > goal) {
            return position;
        }
        column += width;
        position = unit.end;
    }
    return last_cell_of(scan, line);
}

/**
 * finalize a motion destination as either an extended or single-cell selection.
 *
 * @param scan active buffer scanner
 * @param spec motion specification holding extend flag
 * @param selection original snapped selection
 * @param cursor target block cursor offset
 * @return resulting selection
 */
[[nodiscard]] static Selection finish_cursor(
    Scan* scan,
    MotionSpec spec,
    Selection selection,
    u64 cursor
) {
    if (spec.extend) {
        return scan_place(scan, scan_extend_anchor(scan, selection), cursor);
    }
    return scan_cell(scan, cursor);
}

/**
 * apply a horizontal left or right grapheme motion.
 *
 * @param scan active buffer scanner
 * @param spec motion kind, count, and extend flag
 * @param selection original snapped selection
 * @return updated selection
 */
[[nodiscard]] static Selection move_horizontal(Scan* scan, MotionSpec spec, Selection selection) {
    u64 cursor = scan_cursor(scan, selection);
    for (u32 step = 0U; step < spec.count; step += 1U) {
        u64 next = 0U;
        if (spec.kind == MOTION_RIGHT) {
            next = scan_next_boundary(scan, cursor);
        } else {
            next = scan_prev_boundary(scan, cursor);
        }
        if (next == cursor) {
            break;
        }
        cursor = next;
    }
    return finish_cursor(scan, spec, selection, cursor);
}

/**
 * apply a vertical up or down motion while preserving the goal display column.
 *
 * @param run active motion context, scanner, and spec
 * @param selection original snapped selection
 * @param goal in-out stored goal display column for this selection
 * @return updated selection
 */
[[nodiscard]] static Selection move_vertical(const MotionRun* run, Selection selection, u32* goal) {
    const u64 cursor = scan_cursor(run->scan, selection);
    const u64 line = scan_line_of(run->scan, cursor);
    u64 goal_col = *goal;
    if (*goal == GOAL_COL_NONE) {
        ScanLine from = { 0 };
        scan_line_at(run->scan, line, &from);
        ScanSpan span = { .line_start = from.start, .position = cursor };
        goal_col = scan_column_of(run->scan, run->context->tabstop, run->context->width_mode, span);
    }
    u64 target = 0U;
    if (run->spec.kind == MOTION_DOWN) {
        target = min_u64(scan_last_line(run->scan), line + run->spec.count);
    } else {
        target = line - min_u64(line, run->spec.count);
    }
    ScanLine destination = { 0 };
    scan_line_at(run->scan, target, &destination);
    const u64 position = position_at_column(run->context, run->scan, destination, goal_col);
    *goal = narrow_u32(min_u64(goal_col, GOAL_COL_NONE - 1U));
    return finish_cursor(run->scan, run->spec, selection, position);
}

/**
 * apply a word or long-word motion to one selection.
 *
 * @param scan active buffer scanner
 * @param spec motion kind, count, and extend flag
 * @param selection original snapped selection
 * @return updated selection
 */
[[nodiscard]] static Selection move_word(Scan* scan, MotionSpec spec, Selection selection) {
    WordTarget target = WORD_NEXT_START;
    bool long_word = false;
    if (spec.kind == MOTION_WORD_NEXT_START || spec.kind == MOTION_LONG_WORD_NEXT_START) {
        target = WORD_NEXT_START;
        long_word = spec.kind == MOTION_LONG_WORD_NEXT_START;
    } else if (spec.kind == MOTION_WORD_NEXT_END || spec.kind == MOTION_LONG_WORD_NEXT_END) {
        target = WORD_NEXT_END;
        long_word = spec.kind == MOTION_LONG_WORD_NEXT_END;
    } else if (spec.kind == MOTION_WORD_PREV_START || spec.kind == MOTION_LONG_WORD_PREV_START) {
        target = WORD_PREV_START;
        long_word = spec.kind == MOTION_LONG_WORD_PREV_START;
    } else {
        assert(false);
    }
    Selection span = word_move(scan, target, long_word, selection, spec.count);
    if (!spec.extend) {
        if (span.anchor == span.head && span.head < scan->total) {
            span.head = scan_next_boundary(scan, span.head);
        }
        return span;
    }
    u64 cursor = span.head;
    if (span.anchor < span.head) {
        cursor = scan_prev_boundary(scan, span.head);
    }
    return scan_place(scan, scan_extend_anchor(scan, selection), cursor);
}

/**
 * test whether a scanned grapheme matches the target byte slice exactly.
 *
 * @param scan active buffer scanner
 * @param unit decoded grapheme unit
 * @param target target grapheme bytes
 * @return true when bytes match identically
 */
[[nodiscard]] static bool unit_matches(const Scan* scan, ScanUnit unit, ByteSlice target) {
    return unit.end - unit.start == target.len && slice_eq(scan_unit_bytes(scan, unit), target);
}

/**
 * search forward on a single line for the count-th matching grapheme.
 *
 * @param request scanner, line bounds, starting offset, target, and count
 * @param out_unit non-null output receiving the matched unit
 * @return true when found
 */
[[nodiscard]] static bool find_forward(const FindRequest* request, ScanUnit* out_unit) {
    u64 position = request->from;
    u32 remaining = request->count;
    while (position < request->line.content_end) {
        if (!scan_unit_at(request->scan, position, out_unit)) {
            break;
        }
        if (unit_matches(request->scan, *out_unit, request->target)) {
            remaining -= 1U;
            if (remaining == 0U) {
                return true;
            }
        }
        position = out_unit->end;
    }
    return false;
}

/**
 * search backward on a single line for the count-th matching grapheme.
 *
 * @param request scanner, line bounds, starting offset, target, and count
 * @param out_unit non-null output receiving the matched unit
 * @return true when found
 */
[[nodiscard]] static bool find_backward(const FindRequest* request, ScanUnit* out_unit) {
    u64 position = request->from;
    u32 remaining = request->count;
    while (position > request->line.start && scan_unit_before(request->scan, position, out_unit)) {
        if (unit_matches(request->scan, *out_unit, request->target)) {
            remaining -= 1U;
            if (remaining == 0U) {
                return true;
            }
        }
        position = out_unit->start;
    }
    return false;
}

/**
 * apply a single-line find or till character motion.
 *
 * @param scan active buffer scanner
 * @param spec motion kind, count, extend flag, and target grapheme
 * @param selection original snapped selection
 * @return updated selection, or selection unchanged when unmatched
 */
[[nodiscard]] static Selection move_find(Scan* scan, MotionSpec spec, Selection selection) {
    if (spec.target.len == 0U) {
        return selection;
    }
    const u64 cursor = scan_cursor(scan, selection);
    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, cursor), &line);
    ScanUnit match = { 0 };
    u64 target_cursor = cursor;
    if (spec.kind == MOTION_FIND_NEXT || spec.kind == MOTION_TILL_NEXT) {
        const FindRequest request = {
            .scan = scan,
            .line = line,
            .from = scan_next_boundary(scan, cursor),
            .target = spec.target,
            .count = spec.count,
        };
        if (!find_forward(&request, &match)) {
            return selection;
        }
        if (spec.kind == MOTION_FIND_NEXT) {
            target_cursor = match.start;
        } else {
            target_cursor = scan_prev_boundary(scan, match.start);
        }
    } else if (spec.kind == MOTION_FIND_PREV || spec.kind == MOTION_TILL_PREV) {
        const FindRequest request = {
            .scan = scan,
            .line = line,
            .from = cursor,
            .target = spec.target,
            .count = spec.count,
        };
        if (!find_backward(&request, &match)) {
            return selection;
        }
        if (spec.kind == MOTION_FIND_PREV) {
            target_cursor = match.start;
        } else {
            target_cursor = match.end;
        }
    } else {
        assert(false);
    }
    u64 anchor_cell = cursor;
    if (spec.extend) {
        anchor_cell = scan_extend_anchor(scan, selection);
    }
    return scan_place(scan, anchor_cell, target_cursor);
}

/**
 * select full line spans covering count lines from the selection start.
 *
 * @param scan active buffer scanner
 * @param spec motion specification holding count
 * @param selection original snapped selection
 * @return linewise selection covering the requested lines
 */
[[nodiscard]] static Selection select_line(Scan* scan, MotionSpec spec, Selection selection) {
    const u64 first = scan_line_of(scan, sel_start(selection));
    u64 last = first;
    if (!sel_is_empty(selection)) {
        last = scan_line_of(scan, sel_end(selection) - 1U);
    }
    const u64 start = scan_line_bound(scan, first);
    const u64 full_end = scan_line_bound(scan, last + 1U);
    const bool already_full =
        start < full_end && sel_start(selection) == start && sel_end(selection) == full_end;
    u64 reach = last + static_cast(u64, spec.count);
    if (already_full) {
        reach += 1U;
    }
    return (Selection){ .anchor = start, .head = scan_line_bound(scan, reach) };
}

/**
 * compute the fixed target byte offset for goto-line and goto-last-line motions.
 *
 * @param scan active buffer scanner
 * @param spec motion specification holding goto kind and 1-based line number
 * @return target line start byte offset
 */
[[nodiscard]] static u64 goto_fixed_line_start(Scan* scan, MotionSpec spec) {
    ScanLine line = { 0 };
    if (spec.kind == MOTION_GOTO_LINE) {
        scan_line_at(scan, min_u64(scan_last_line(scan), static_cast(u64, spec.count) - 1U), &line);
        return line.start;
    }
    const u64 last = scan_last_line(scan);
    scan_line_at(scan, last, &line);
    if (last > 0U && line.start == scan->total) {
        scan_line_at(scan, last - 1U, &line);
    }
    return line.start;
}

/**
 * apply a line navigation motion to one selection.
 *
 * @param run active motion context, scanner, spec, and precomputed fixed target
 * @param selection original snapped selection
 * @return updated selection
 */
[[nodiscard]] static Selection goto_line(const MotionRun* run, Selection selection) {
    const u64 cursor = scan_cursor(run->scan, selection);
    ScanLine line = { 0 };
    u64 position = cursor;
    if (run->spec.kind == MOTION_GOTO_LINE || run->spec.kind == MOTION_GOTO_LAST_LINE) {
        position = run->fixed_pos;
    } else if (run->spec.kind == MOTION_GOTO_LINE_START) {
        scan_line_at(run->scan, scan_line_of(run->scan, cursor), &line);
        position = line.start;
    } else if (run->spec.kind == MOTION_GOTO_LINE_END) {
        scan_line_at(run->scan, scan_line_of(run->scan, cursor), &line);
        position = last_cell_of(run->scan, line);
    } else if (run->spec.kind == MOTION_GOTO_FIRST_NONBLANK) {
        scan_line_at(run->scan, scan_line_of(run->scan, cursor), &line);
        position = last_cell_of(run->scan, line);
        u64 walk = line.start;
        ScanUnit unit = { 0 };
        while (walk < line.content_end && scan_unit_at(run->scan, walk, &unit)) {
            if (word_category(unit) != WORD_CAT_SPACE) {
                position = walk;
                break;
            }
            walk = unit.end;
        }
    } else {
        assert(false);
    }
    return finish_cursor(run->scan, run->spec, selection, position);
}

/**
 * dispatch a single motion step against one snapped selection.
 *
 * @param run active motion context, scanner, spec, and precomputed fixed target
 * @param selection original snapped selection
 * @param goal in-out stored goal display column
 * @return updated selection
 */
[[nodiscard]] static Selection apply_one(const MotionRun* run, Selection selection, u32* goal) {
    switch (run->spec.kind) {
    case MOTION_LEFT:
    case MOTION_RIGHT:
        return move_horizontal(run->scan, run->spec, selection);
    case MOTION_UP:
    case MOTION_DOWN:
        return move_vertical(run, selection, goal);
    case MOTION_WORD_NEXT_START:
    case MOTION_WORD_NEXT_END:
    case MOTION_WORD_PREV_START:
    case MOTION_LONG_WORD_NEXT_START:
    case MOTION_LONG_WORD_NEXT_END:
    case MOTION_LONG_WORD_PREV_START:
        return move_word(run->scan, run->spec, selection);
    case MOTION_FIND_NEXT:
    case MOTION_TILL_NEXT:
    case MOTION_FIND_PREV:
    case MOTION_TILL_PREV:
        return move_find(run->scan, run->spec, selection);
    case MOTION_SELECT_LINE:
        return select_line(run->scan, run->spec, selection);
    case MOTION_GOTO_LINE:
    case MOTION_GOTO_LAST_LINE:
    case MOTION_GOTO_LINE_START:
    case MOTION_GOTO_LINE_END:
    case MOTION_GOTO_FIRST_NONBLANK:
        return goto_line(run, selection);
    }
    return selection;
}

/**
 * compare two tagged selections by start, end, and original index.
 *
 * @param lhs pointer to first TaggedSelection
 * @param rhs pointer to second TaggedSelection
 * @return negative, zero, or positive ordering value for qsort
 */
[[nodiscard]] static i32 compare_tagged(const void* lhs, const void* rhs) {
    const TaggedSelection* left = reinterpret_cast(const TaggedSelection*, lhs);
    const TaggedSelection* right = reinterpret_cast(const TaggedSelection*, rhs);
    const u64 left_start = sel_start(left->selection);
    const u64 right_start = sel_start(right->selection);
    if (left_start != right_start) {
        if (left_start < right_start) {
            return -1;
        }
        return 1;
    }
    const u64 left_end = sel_end(left->selection);
    const u64 right_end = sel_end(right->selection);
    if (left_end != right_end) {
        if (left_end < right_end) {
            return -1;
        }
        return 1;
    }
    if (left->index != right->index) {
        if (left->index < right->index) {
            return -1;
        }
        return 1;
    }
    return 0;
}

/**
 * compact sorted goal columns to match merged selection groups.
 *
 * @param sorted sorted array of tagged selections
 * @param count number of entries in sorted
 * @param old_primary original primary index before sorting
 * @param goals output array receiving one goal column per merged group
 * @return number of merged groups written
 */
[[nodiscard]] static u64 compact_goals(
    const TaggedSelection* sorted,
    u64 count,
    u64 old_primary,
    u32* goals
) {
    u64 groups = 0U;
    u64 group_start = 0U;
    u64 group_end = 0U;
    for (u64 index = 0U; index < count; index += 1U) {
        const Selection current = sorted[index].selection;
        bool merges = false;
        if (index > 0U) {
            const bool point_group = group_start == group_end;
            merges = sel_start(current) < group_end
                     || (sel_start(current) == group_end && sel_is_empty(current) && point_group);
        }
        if (!merges) {
            goals[groups] = sorted[index].goal;
            groups += 1U;
            group_start = sel_start(current);
            group_end = sel_end(current);
        } else {
            group_end = max_u64(group_end, sel_end(current));
        }
        if (sorted[index].index == old_primary) {
            goals[groups - 1U] = sorted[index].goal;
        }
    }
    return groups;
}

/**
 * sort selections and keep their goal columns aligned through normalization.
 *
 * the selections have already moved, so without memory to align the goal columns they are still
 * sorted and the columns are cleared.
 *
 * @param set selection set to sort and normalize
 * @param goals goal column store synchronized with set
 * @return execution status; STATUS_OK on success or a normalization error
 */
[[nodiscard]] static ExecStatus finish_with_goals(SelectionSet* set, GoalCols* goals) {
    const u64 count = sel_set_count(set);
    ByteBuffer* scratch = nullptr;
    ExecStatus status = byte_buffer_create(goals->allocator, 0, &scratch);
    if (status == STATUS_OK) {
        status = byte_buffer_resize(scratch, count * static_cast(u64, sizeof(TaggedSelection)));
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(scratch);
        TRY(sel_set_normalize(set));
        return goal_cols_reset(goals, sel_set_count(set));
    }
    TaggedSelection* tagged = reinterpret_cast(TaggedSelection*, byte_buffer_mutable_data(scratch));
    u32* cols = reinterpret_cast(u32*, byte_buffer_mutable_data(goals->cols));
    const Selection* items = sel_set_items(set);
    for (u64 index = 0U; index < count; index += 1U) {
        tagged[index] = (TaggedSelection){
            .selection = items[index],
            .index = index,
            .goal = cols[index],
        };
    }
    qsort(tagged, static_cast(usize, count), sizeof(TaggedSelection), compare_tagged);
    Selection* out = sel_set_items_mut(set);
    const u64 old_primary = sel_set_primary_index(set);
    for (u64 index = 0U; index < count; index += 1U) {
        out[index] = tagged[index].selection;
        cols[index] = tagged[index].goal;
        if (tagged[index].index == old_primary) {
            sel_set_set_primary(set, index);
        }
    }
    status = sel_set_normalize(set);
    if (status == STATUS_OK && sel_set_count(set) != count) {
        const u64 groups = compact_goals(tagged, count, old_primary, cols);
        if (groups == sel_set_count(set)) {
            status = byte_buffer_resize(goals->cols, groups * static_cast(u64, sizeof(u32)));
        } else {
            status = goal_cols_reset(goals, sel_set_count(set));
        }
    }
    byte_buffer_destroy(scratch);
    return status;
}

/**
 * apply a motion to every selection in a set and re-normalize.
 *
 * @param context non-null motion context holding buffer, tabstop, and width mode
 * @param set non-null selection set updated in place
 * @param goals optional goal column store synchronized with set
 * @param spec motion kind, repeat count, extension mode, and find target
 * @return execution status; STATUS_OK on success or read/allocation error
 */
[[nodiscard]] ExecStatus motion_apply(
    const MotionCtx* context,
    SelectionSet* set,
    GoalCols* goals,
    MotionSpec spec
) {
    assert(context != nullptr);
    assert(set != nullptr);
    assert(spec.count >= 1U);
    assert(context->tabstop >= 1U);
    const u64 count = sel_set_count(set);
    const u64 want_bytes = count * static_cast(u64, sizeof(u32));
    if (goals != nullptr && byte_buffer_length(goals->cols) != want_bytes) {
        TRY(goal_cols_reset(goals, count));
    }
    const bool vertical = spec.kind == MOTION_UP || spec.kind == MOTION_DOWN;
    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    u64 fixed_pos = 0U;
    if (spec.kind == MOTION_GOTO_LINE || spec.kind == MOTION_GOTO_LAST_LINE) {
        fixed_pos = goto_fixed_line_start(&scan, spec);
    }
    const MotionRun run = {
        .context = context,
        .scan = &scan,
        .spec = spec,
        .fixed_pos = fixed_pos,
    };
    u32 scratch_goal = GOAL_COL_NONE;
    Selection* items = sel_set_items_mut(set);
    u32* goal_items = nullptr;
    if (goals != nullptr) {
        goal_items = reinterpret_cast(u32*, byte_buffer_mutable_data(goals->cols));
    }
    for (u64 index = 0U; index < count; index += 1U) {
        u32* goal = &scratch_goal;
        if (goal_items != nullptr) {
            goal = &goal_items[index];
        }
        if (!vertical) {
            *goal = GOAL_COL_NONE;
        }
        Selection current = items[index];
        current.anchor = scan_snap(&scan, current.anchor);
        current.head = scan_snap(&scan, current.head);
        items[index] = apply_one(&run, current, goal);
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
