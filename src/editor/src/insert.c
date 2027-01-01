/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2027-01-01
 */
#include "insert.h"
#include "workspace_internal.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "autopair.h"
#include "complete.h"
#include "edit_ops.h"
#include "editor.h"
#include "selection/edit.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"

#include <assert.h>

static const u8 LF_TEXT[] = { '\n' };
static const u8 CRLF_TEXT[] = { '\r', '\n' };
static constexpr u64 PROBE_BYTES = 128;

typedef struct {
    u64 offset;
    ByteSlice text;
} OpenLineTarget;

typedef struct {
    u64* offsets;
    ByteSlice* texts;
    u64 kept;
    u64 primary;
} OpenLinePlan;

typedef struct {
    u64 head;
    u64 total;
    bool backward;
} DeleteProbe;

typedef struct {
    u64 head;
    u64 walk;
    u64 column;
} ColumnCarry;

/**
 * reports whether a unicode scalar is a horizontal space or tab blank character.
 *
 * @param codepoint scalar value to test.
 * @return true for ASCII space or horizontal tab.
 */
[[nodiscard]] static bool is_blank_codepoint(u32 codepoint) {
    if (codepoint == ' ') {
        return true;
    }
    return codepoint == '\t';
}

/**
 * finds the byte offset of the first non-blank character on the line
 * containing the given cursor offset.
 *
 * @param scan active buffer scanner, must not be null.
 * @param cursor byte offset within the target line.
 * @return byte offset of the first non-blank character, or line content end.
 */
[[nodiscard]] static u64 first_nonblank(Scan* scan, u64 cursor) {
    assert(scan != nullptr);

    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, cursor), &line);
    u64 offset = line.start;
    ScanUnit unit = { 0 };
    while (offset < line.content_end) {
        if (!scan_unit_at(scan, offset, &unit)) {
            break;
        }
        if (!is_blank_codepoint(unit.cp)) {
            break;
        }
        offset = unit.end;
    }
    return offset;
}

/**
 * returns the exclusive byte offset before any trailing newline on the line
 * containing the given cursor offset.
 *
 * @param scan active buffer scanner, must not be null.
 * @param cursor byte offset within the target line.
 * @return line content end byte offset.
 */
[[nodiscard]] static u64 line_content_end(Scan* scan, u64 cursor) {
    assert(scan != nullptr);

    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, cursor), &line);
    return line.content_end;
}

/**
 * repositions every selection of a set according to an inline insert entry mode
 * and normalizes the resulting selection set.
 *
 * @param context active edit context, must not be null.
 * @param set copy of the view's selections, updated in place.
 * @param entry inline insert entry mode; line-opening modes are invalid here.
 * @return success on completion, or a scan or normalization error.
 */
[[nodiscard]] static ExecStatus align_ranges(
    const EditCtx* context,
    SelectionSet* set,
    InsertEntry entry
) {
    assert(context != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    Selection* items = sel_set_items_mut(set);
    const u64 count = sel_set_count(set);
    for (u64 index = 0; index < count; index += 1U) {
        const Selection selection = items[index];
        switch (entry) {
        case INSERT_AT_START:
            items[index] = sel_from_range(sel_start(selection), sel_end(selection), false);
            break;
        case INSERT_AT_END:
            items[index] = sel_point(sel_end(selection));
            break;
        case INSERT_LINE_START:
            items[index] = sel_point(first_nonblank(&scan, scan_cursor(&scan, selection)));
            break;
        case INSERT_LINE_END:
            items[index] = sel_point(line_content_end(&scan, scan_cursor(&scan, selection)));
            break;
        case INSERT_OPEN_BELOW:
        case INSERT_OPEN_ABOVE:
            assert(false);
            break;
        }
    }
    TRY(scan.status);
    return sel_set_normalize(set);
}

/**
 * enters insert mode at the cursors an inline insert entry mode asks for. the view is left alone
 * when that fails.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param entry inline insert entry mode; line-opening modes are invalid here.
 * @return success on completion, or a scan, allocation, or edit group error.
 */
[[nodiscard]] static ExecStatus enter_aligned(EditCtx* context, InsertEntry entry) {
    assert(context != nullptr);

    SelectionSet* aligned = nullptr;
    TRY(sel_set_clone(context->ws->allocator, context->view->sel, &aligned));
    ExecStatus status = align_ranges(context, aligned, entry);
    if (status == STATUS_OK) {
        status = ed_group_begin(context);
    }
    if (status == STATUS_OK) {
        ed_swap_set(context, &aligned);
        context->ws->modal.mode = MODE_INSERT;
        status = ed_reset_goals(context);
    }
    sel_set_destroy(aligned);
    return status;
}

/**
 * computes the insertion byte offset and line break text for opening a new
 * line above or below one selection while preserving existing CRLF endings.
 *
 * @param scan active buffer scanner, must not be null.
 * @param selection target selection to open relative to.
 * @param below true to open below the selection, false to open above.
 * @return target insertion byte offset and newline byte slice.
 */
[[nodiscard]] static OpenLineTarget open_line_target(Scan* scan, Selection selection, bool below) {
    assert(scan != nullptr);

    u64 probe = sel_start(selection);
    if (below) {
        if (sel_len(selection) > 0) {
            probe = sel_end(selection) - 1U;
        } else {
            probe = sel_end(selection);
        }
    }
    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, probe), &line);
    OpenLineTarget target = { .offset = line.start, .text = slice_from_parts(LF_TEXT, 1) };
    if (below) {
        target.offset = line.content_end;
    }
    if (line.end - line.content_end == 2U) {
        target.text = slice_from_parts(CRLF_TEXT, 2);
    }
    return target;
}

/**
 * deduplicates line-opening targets across sorted selections and tracks the
 * primary selection index in the compacted target list.
 *
 * @param context active edit context, must not be null.
 * @param below true to open lines below, false to open above.
 * @param plan preallocated target arrays and output counts, must not be null.
 * @return success on completion, or a buffer scan error.
 */
[[nodiscard]] static ExecStatus plan_open_lines(
    const EditCtx* context,
    bool below,
    OpenLinePlan* plan
) {
    assert(context != nullptr);
    assert(plan != nullptr);
    assert(plan->offsets != nullptr);
    assert(plan->texts != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    const Selection* items = sel_set_items(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    const u64 primary_index = sel_set_primary_index(context->view->sel);
    u64 kept = 0;
    u64 primary = 0;

    for (u64 index = 0; index < count; index += 1U) {
        OpenLineTarget target = open_line_target(&scan, items[index], below);
        const bool duplicate = kept > 0 && plan->offsets[kept - 1U] == target.offset;
        if (duplicate) {
            if (index == primary_index) {
                primary = kept - 1U;
            }
            continue;
        }
        if (index == primary_index) {
            primary = kept;
        }
        plan->offsets[kept] = target.offset;
        plan->texts[kept] = target.text;
        kept += 1U;
    }

    plan->kept = kept;
    plan->primary = primary;
    return scan.status;
}

/**
 * opens a blank line above or below every unique line covered by the active
 * selections and lands cursors on the newly opened lines.
 *
 * @param context active edit context, must not be null.
 * @param below true to open lines below, false to open above.
 * @param frame frame scratch arena for planning arrays, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] static ExecStatus open_lines(EditCtx* context, bool below, Arena* frame) {
    assert(context != nullptr);
    assert(frame != nullptr);

    const u64 count = sel_set_count(context->view->sel);
    OpenLinePlan plan = { 0 };
    TRY(arena_array(frame, u64, count, &plan.offsets));
    TRY(arena_array(frame, ByteSlice, count, &plan.texts));
    TRY(plan_open_lines(context, below, &plan));

    SelectionSet* points = nullptr;
    ExecStatus status = sel_set_create(context->ws->allocator, &points);
    for (u64 index = 0; index < plan.kept && status == STATUS_OK; index += 1U) {
        status = sel_set_push(points, sel_point(plan.offsets[index]));
    }
    if (status == STATUS_OK && plan.kept > 0U) {
        sel_set_set_primary(points, plan.primary);
    }
    if (status == STATUS_OK) {
        EdBatch batch = {
            .set = points,
            .spec = { SEL_EDIT_INSERT_BEFORE, SEL_LAND_BEFORE },
            .texts = plan.texts,
            .text_count = plan.kept,
        };
        if (below) {
            batch.spec.landing = SEL_LAND_AFTER;
        }
        status = ed_batch_open(context, &batch);
    }
    sel_set_destroy(points);
    return status;
}

/**
 * opens an undo edit group on the buffer slot if one is not already open.
 *
 * @param context active edit context, must not be null.
 * @return success when an edit group is open, or an undo initialization error.
 */
[[nodiscard]] static ExecStatus ensure_open_group(EditCtx* context) {
    assert(context != nullptr);

    if (context->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_begin(context);
}

/**
 * enters insert mode, begins an edit group, aligns or opens lines according to
 * the entry mode, and resets cursor goal columns.
 *
 * @param context active edit context, must not be null and must not have an open edit group.
 * @param entry how insert mode is being entered.
 * @param frame frame scratch arena used for line opening allocations, must not be null.
 * @return success on completion, or an edit group, scan, or allocation error.
 */
[[nodiscard]] ExecStatus ins_enter(EditCtx* context, InsertEntry entry, Arena* frame) {
    assert(context != nullptr);
    assert(frame != nullptr);
    assert(!context->slot->group_open);

    const bool from_select = context->ws->modal.mode == MODE_SELECT;
    ExecStatus status = STATUS_OK;
    switch (entry) {
    case INSERT_AT_START:
    case INSERT_AT_END:
    case INSERT_LINE_START:
    case INSERT_LINE_END:
        status = enter_aligned(context, entry);
        break;
    case INSERT_OPEN_BELOW:
        status = open_lines(context, true, frame);
        break;
    case INSERT_OPEN_ABOVE:
        status = open_lines(context, false, frame);
        break;
    }
    context->ws->modal.insert_from_select = from_select && context->ws->modal.mode == MODE_INSERT;
    return status;
}

/**
 * commits the active buffer slot edit group if one is open.
 *
 * @param context active edit context, must not be null.
 * @return success when already closed or committed, or an undo commit error.
 */
[[nodiscard]] ExecStatus ins_commit(EditCtx* context) {
    assert(context != nullptr);

    if (!context->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_commit(context);
}

/**
 * inserts raw text at every active insert cursor.
 *
 * @param context active edit context in insert mode, must not be null.
 * @param text UTF-8 bytes to insert before each cursor.
 * @return success on completion, or an edit group or sweep error.
 */
[[nodiscard]] ExecStatus ins_text(EditCtx* context, ByteSlice text) {
    assert(context != nullptr);
    assert(context->ws->modal.mode == MODE_INSERT);

    if (text.len == 0) {
        return STATUS_OK;
    }
    TRY(ensure_open_group(context));
    return ed_sweep(context, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, &text, 1);
}

/**
 * restarts the carried column when a line feed lies between the carried cursor and an offset.
 *
 * reads backward only as far as the carried cursor, so a run of ascending cursors reads each byte
 * once. the indexed line lookup would instead count every line before the offset inside its
 * piece, which is far too slow to repeat for each cursor.
 *
 * @param buffer active buffer, must not be null.
 * @param offset byte offset inside the text or at its end, not before the carried cursor.
 * @param carry previous cursor state, moved to the start of the offset's line when that is later.
 * @return success on completion, or a buffer read error.
 */
[[nodiscard]] static ExecStatus carry_to_line(
    const Buffer* buffer,
    u64 offset,
    ColumnCarry* carry
) {
    assert(buffer != nullptr);
    assert(carry != nullptr);
    assert(carry->head <= offset);

    u8 probe[PROBE_BYTES];
    u64 end = offset;
    while (end > carry->head) {
        const u64 length = min_u64(end - carry->head, PROBE_BYTES);
        TRY(buffer_read(buffer, end - length, length, probe));
        for (u64 index = length; index > 0; index -= 1U) {
            if (probe[index - 1U] == '\n') {
                carry->walk = end - length + index;
                carry->column = 0;
                return STATUS_OK;
            }
        }
        end -= length;
    }
    return STATUS_OK;
}

/**
 * computes the display column of a cursor, resuming from the previous cursor on the same line.
 *
 * the carried position is always a unit boundary reached from the line start, so resuming there
 * visits the same units as a walk over the whole line.
 *
 * @param context active edit context, must not be null.
 * @param scan active buffer scanner, must not be null.
 * @param head cursor offset, at or after the carried cursor.
 * @param carry state left by the previous cursor, updated for this one.
 * @return display column of the cursor.
 */
[[nodiscard]] static u64 carried_column(
    const EditCtx* context,
    Scan* scan,
    u64 head,
    ColumnCarry* carry
) {
    assert(context != nullptr);
    assert(scan != nullptr);
    assert(carry != nullptr);

    ScanUnit unit = { 0 };
    while (carry->walk < head && scan_unit_at(scan, carry->walk, &unit)) {
        const u64 width = scan_unit_width(
            scan, unit, carry->column, context->view->cfg.tabstop, context->view->cfg.width_mode
        );
        if (unit.end > head) {
            return carry->column + width;
        }
        carry->column += width;
        carry->walk = unit.end;
    }
    return carry->column;
}

/**
 * computes per-cursor space slices needed to reach the next tabstop when
 * expanding tabs.
 *
 * @param context active edit context, must not be null.
 * @param spaces buffer of at least indent width ASCII spaces, must not be null.
 * @param width indentation stop width in columns.
 * @param texts output array of per-cursor slices, must not be null.
 * @return success on completion, or a buffer read or scan error.
 */
[[nodiscard]] static ExecStatus plan_tab_spaces(
    const EditCtx* context,
    const u8* spaces,
    u32 width,
    ByteSlice* texts
) {
    assert(context != nullptr);
    assert(spaces != nullptr);
    assert(texts != nullptr);
    assert(width > 0);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    const Selection* items = sel_set_items(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    ColumnCarry carry = { 0 };

    for (u64 index = 0; index < count; index += 1U) {
        const u64 head = items[index].head;
        if (head < carry.head) {
            carry = (ColumnCarry){ 0 };
        }
        TRY(carry_to_line(context->buf, head, &carry));
        carry.head = head;
        const u64 column = carried_column(context, &scan, head, &carry);
        texts[index] = slice_from_parts(spaces, width - (column % width));
    }
    return scan.status;
}

/**
 * inserts a literal tab or spaces up to the next tabstop across every active
 * cursor according to buffer indentation options.
 *
 * @param context active edit context in insert mode, must not be null.
 * @param frame frame scratch arena for computed space slices, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus ins_tab(EditCtx* context, Arena* frame) {
    assert(context != nullptr);
    assert(frame != nullptr);

    if (!ws_buffer_expandtab(context->ws, context->slot)) {
        return ins_text(context, slice_from_cstr("\t"));
    }
    const u32 width = ws_indent_width(context->ws, context->slot, context->view->cfg.tabstop);
    const u64 count = sel_set_count(context->view->sel);
    ByteSlice* texts = nullptr;
    u8* spaces = nullptr;
    TRY(arena_array(frame, ByteSlice, count, &texts));
    TRY(arena_array(frame, u8, width, &spaces));
    core_memset(spaces, ' ', width);

    TRY(plan_tab_spaces(context, spaces, width, texts));
    TRY(ensure_open_group(context));
    return ed_sweep(context, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, texts, count);
}

/**
 * determines the byte range to remove for one cursor during insert-mode
 * backspace or forward delete.
 *
 * @param context active edit context, must not be null.
 * @param scan active buffer scanner, must not be null.
 * @param probe cursor offset, buffer length, and direction parameters.
 * @param out_range output deletion selection when present, must not be null.
 * @return true when a deletable range exists, false at buffer boundaries.
 */
[[nodiscard]] static bool delete_range_for(
    const EditCtx* context,
    Scan* scan,
    DeleteProbe probe,
    Selection* out_range
) {
    assert(context != nullptr);
    assert(scan != nullptr);
    assert(out_range != nullptr);

    if (!probe.backward) {
        if (probe.head >= probe.total) {
            return false;
        }
        *out_range = sel_from_range(probe.head, scan_next_boundary(scan, probe.head), true);
        return true;
    }

    if (probe.head == 0) {
        return false;
    }
    u64 start = scan_prev_boundary(scan, probe.head);
    u64 end = probe.head;
    if (probe.head < probe.total && autopair_enclosed(context, probe.head)) {
        start = probe.head - 1U;
        end = probe.head + 1U;
    }
    *out_range = sel_from_range(start, end, true);
    return true;
}

/**
 * deletes one grapheme cluster before or after every active cursor, or deletes
 * both delimiters when backspacing directly between a matching automatic pair.
 *
 * @param context active edit context in insert mode, must not be null.
 * @param backward true to delete before each cursor, false to delete forward.
 * @return success on completion, or a scan, selection, or edit sweep error.
 */
[[nodiscard]] ExecStatus ins_delete(EditCtx* context, bool backward) {
    assert(context != nullptr);
    assert(context->ws->modal.mode == MODE_INSERT);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    SelectionSet* ranges = nullptr;
    ExecStatus status = sel_set_create(context->ws->allocator, &ranges);
    const Selection* items = sel_set_items(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    const u64 total = buffer_total_bytes(context->buf);

    for (u64 index = 0; index < count && status == STATUS_OK; index += 1U) {
        Selection range = { 0 };
        DeleteProbe probe = { .head = items[index].head, .total = total, .backward = backward };
        if (delete_range_for(context, &scan, probe, &range)) {
            status = sel_set_push(ranges, range);
        }
    }
    if (status == STATUS_OK) {
        status = scan.status;
    }
    if (status == STATUS_OK) {
        status = sel_set_normalize(ranges);
    }
    if (status == STATUS_OK && sel_set_count(ranges) > 0) {
        status = ensure_open_group(context);
        if (status == STATUS_OK) {
            status = ed_sweep_other(
                context, ranges, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0
            );
            const ExecStatus finished = ed_changes_finish(context, true, ASSOC_AFTER);
            if (status == STATUS_OK) {
                status = finished;
            }
        }
    }
    sel_set_destroy(ranges);
    return status;
}

/**
 * advances vertical insert-mode landings onto the line content end when the
 * remembered goal column is at or past the last grapheme on that line.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or a buffer scan error.
 */
[[nodiscard]] static ExecStatus fix_vertical_landing(EditCtx* context) {
    assert(context != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    Selection* items = sel_set_items_mut(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    const u32 tabstop = context->view->cfg.tabstop;
    const WidthMode width_mode = context->view->cfg.width_mode;

    for (u64 index = 0; index < count; index += 1U) {
        const u64 goal = goal_cols_get(&context->view->goals, index);
        const u64 offset = items[index].head;
        ScanLine line = { 0 };
        scan_line_at(&scan, scan_line_of(&scan, offset), &line);
        if (goal == GOAL_COL_NONE || offset >= line.content_end) {
            continue;
        }
        ScanUnit unit = { 0 };
        if (!scan_unit_at(&scan, offset, &unit) || unit.end != line.content_end) {
            continue;
        }
        ScanSpan span = { .line_start = line.start, .position = offset };
        const u64 column = scan_column_of(&scan, tabstop, width_mode, span);
        const u64 width = scan_unit_width(&scan, unit, column, tabstop, width_mode);
        if (goal >= column + width) {
            items[index] = sel_point(line.content_end);
        }
    }
    return scan.status;
}

/**
 * moves every insert cursor to the content end of its current line.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or a scan or normalization error.
 */
[[nodiscard]] static ExecStatus move_to_line_end(EditCtx* context) {
    assert(context != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    Selection* items = sel_set_items_mut(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        items[index] = sel_point(line_content_end(&scan, scan_cursor(&scan, items[index])));
    }
    TRY(scan.status);
    return sel_set_normalize(context->view->sel);
}

/**
 * commits any open insert edit group and moves every insert cursor using the
 * requested motion while keeping point cursors.
 *
 * @param context active edit context in insert mode, must not be null.
 * @param kind motion kind to execute.
 * @return success on completion, or a commit, motion, or selection error.
 */
[[nodiscard]] ExecStatus ins_move(EditCtx* context, MotionKind kind) {
    assert(context != nullptr);
    assert(context->ws->modal.mode == MODE_INSERT);

    TRY(ins_commit(context));
    if (kind == MOTION_GOTO_LINE_END) {
        return move_to_line_end(context);
    }
    const MotionCtx motion_ctx = editor_motion_ctx(context);
    const MotionSpec spec = { .kind = kind, .count = 1, .extend = false, .target = slice_empty() };
    TRY(motion_apply(&motion_ctx, context->view->sel, &context->view->goals, spec));
    Selection* items = sel_set_items_mut(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        items[index] = sel_point(sel_start(items[index]));
    }
    if (kind == MOTION_UP || kind == MOTION_DOWN) {
        TRY(fix_vertical_landing(context));
    }
    return sel_set_normalize(context->view->sel);
}

/**
 * converts an empty insert-mode point cursor into the single-cell normal
 * selection preceding it on the same line, or the cell at line start.
 *
 * @param scan active buffer scanner, must not be null.
 * @param selection insert-mode selection to convert.
 * @return converted normal-mode selection.
 */
[[nodiscard]] static Selection escape_selection(Scan* scan, Selection selection) {
    assert(scan != nullptr);

    if (!sel_is_empty(selection)) {
        return selection;
    }
    const u64 offset = scan_snap(scan, selection.head);
    const u64 line_start = scan_line_bound(scan, scan_line_of(scan, offset));
    if (offset > line_start) {
        return sel_from_range(scan_prev_boundary(scan, offset), offset, true);
    }
    return scan_cell(scan, offset);
}

/**
 * leaves insert mode, converts empty point cursors back into single-cell
 * normal selections, closes completion popups, commits the open edit group, and
 * resets goal columns. insert mode stays active when the commit fails.
 *
 * @param context active edit context in insert mode, must not be null.
 * @return success on completion, or a scan, normalization, or commit error.
 */
[[nodiscard]] ExecStatus ins_escape(EditCtx* context) {
    assert(context != nullptr);
    assert(context->ws->modal.mode == MODE_INSERT);

    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    Selection* items = sel_set_items_mut(context->view->sel);
    const u64 count = sel_set_count(context->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        items[index] = escape_selection(&scan, items[index]);
    }
    TRY(scan.status);
    TRY(sel_set_normalize(context->view->sel));
    context->ws->modal.mode = MODE_NORMAL;
    context->ws->modal.insert_from_select = false;
    comp_close_popups(context->ws);
    const ExecStatus status = ins_commit(context);
    if (status != STATUS_OK) {
        context->ws->modal.mode = MODE_INSERT;
        return status;
    }
    return ed_reset_goals(context);
}
