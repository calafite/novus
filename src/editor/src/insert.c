/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
 */
#include "editor/insert.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/autopair.h"
#include "editor/complete.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "selection/edit.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

static const uint8_t LF_TEXT[] = { '\n' };
static const uint8_t CRLF_TEXT[] = { '\r', '\n' };

/**
 * finds the byte offset of the first non-blank character on the line
 * containing the given cursor offset.
 *
 * @param scan active buffer scanner, must not be null.
 * @param cursor byte offset within the target line.
 * @return byte offset of the first non-blank character, or line content end.
 */
[[nodiscard]] static uint64_t first_nonblank(Scan* scan, uint64_t cursor) {
    assert(scan != nullptr);

    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, cursor), &line);
    uint64_t offset = line.start;
    ScanUnit unit = { 0 };
    while (offset < line.content_end && scan_unit_at(scan, offset, &unit)
           && (unit.cp == ' ' || unit.cp == '\t')) {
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
[[nodiscard]] static uint64_t line_content_end(Scan* scan, uint64_t cursor) {
    assert(scan != nullptr);

    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, cursor), &line);
    return line.content_end;
}

/**
 * repositions every active selection according to an inline insert entry mode
 * and normalizes the resulting selection set.
 *
 * @param ed active edit context, must not be null.
 * @param entry inline insert entry mode; line-opening modes are invalid here.
 * @return success on completion, or a scan or normalization error.
 */
[[nodiscard]] static ExecStatus align_ranges(EditCtx* ed, InsertEntry entry) {
    assert(ed != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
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
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(ed->view->sel);
}

/**
 * computes the insertion byte offset and line break text for opening a new
 * line above or below one selection while preserving existing CRLF endings.
 *
 * @param scan active buffer scanner, must not be null.
 * @param selection target selection to open relative to.
 * @param below true to open below the selection, false to open above.
 * @param out_offset output insertion byte offset, must not be null.
 * @param out_text output newline byte slice, must not be null.
 */
static void open_line_target(
    Scan* scan,
    Selection selection,
    bool below,
    uint64_t* out_offset,
    ByteSlice* out_text
) {
    assert(scan != nullptr);
    assert(out_offset != nullptr);
    assert(out_text != nullptr);

    uint64_t probe = sel_start(selection);
    if (below) {
        probe = sel_len(selection) > 0 ? sel_end(selection) - 1U : sel_end(selection);
    }
    ScanLine line = { 0 };
    scan_line_at(scan, scan_line_of(scan, probe), &line);
    const bool is_crlf = line.end - line.content_end == 2U;
    *out_offset = below ? line.content_end : line.start;
    *out_text = is_crlf ? slice_from_parts(CRLF_TEXT, 2) : slice_from_parts(LF_TEXT, 1);
}

/**
 * deduplicates line-opening targets across sorted selections and tracks the
 * primary selection index in the compacted target list.
 *
 * @param ed active edit context, must not be null.
 * @param below true to open lines below, false to open above.
 * @param offsets preallocated array of at least selection count offsets, must not be null.
 * @param texts preallocated array of at least selection count slices, must not be null.
 * @param out_kept output number of unique insertion targets, must not be null.
 * @param out_primary output index of the primary target, must not be null.
 * @return success on completion, or a buffer scan error.
 */
[[nodiscard]] static ExecStatus plan_open_lines(
    const EditCtx* ed,
    bool below,
    uint64_t* offsets,
    ByteSlice* texts,
    uint64_t* out_kept,
    uint64_t* out_primary
) {
    assert(ed != nullptr);
    assert(offsets != nullptr);
    assert(texts != nullptr);
    assert(out_kept != nullptr);
    assert(out_primary != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const Selection* items = sel_set_items(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    uint64_t kept = 0;
    uint64_t primary = 0;

    for (uint64_t index = 0; index < count; index += 1U) {
        uint64_t target_offset = 0;
        ByteSlice newline = slice_empty();
        open_line_target(&scan, items[index], below, &target_offset, &newline);
        const bool duplicate = kept > 0 && offsets[kept - 1U] == target_offset;
        if (duplicate) {
            if (index == sel_set_primary_index(ed->view->sel)) {
                primary = kept - 1U;
            }
            continue;
        }
        if (index == sel_set_primary_index(ed->view->sel)) {
            primary = kept;
        }
        offsets[kept] = target_offset;
        texts[kept] = newline;
        kept += 1U;
    }

    *out_kept = kept;
    *out_primary = primary;
    return scan.status;
}

/**
 * opens a blank line above or below every unique line covered by the active
 * selections and lands cursors on the newly opened lines.
 *
 * @param ed active edit context, must not be null.
 * @param below true to open lines below, false to open above.
 * @param frame frame scratch arena for planning arrays, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] static ExecStatus open_lines(EditCtx* ed, bool below, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);

    const uint64_t count = sel_set_count(ed->view->sel);
    void* raw_offsets = nullptr;
    void* raw_texts = nullptr;
    ExecStatus status = arena_alloc(frame, count * (uint64_t)sizeof(uint64_t), 8, &raw_offsets);
    if (status == STATUS_OK) {
        status = arena_alloc(frame, count * (uint64_t)sizeof(ByteSlice), 8, &raw_texts);
    }
    if (status != STATUS_OK) {
        return status;
    }

    uint64_t* offsets = raw_offsets;
    ByteSlice* texts = raw_texts;
    uint64_t kept = 0;
    uint64_t primary = 0;
    status = plan_open_lines(ed, below, offsets, texts, &kept, &primary);
    if (status != STATUS_OK) {
        return status;
    }

    SelectionSet* points = nullptr;
    status = sel_set_create(allocator_heap(), &points);
    for (uint64_t index = 0; index < kept && status == STATUS_OK; index += 1U) {
        status = sel_set_push(points, sel_point(offsets[index]));
    }
    if (status == STATUS_OK && kept > 0U) {
        sel_set_set_primary(points, primary);
    }
    if (status == STATUS_OK) {
        ed_swap_set(ed, &points);
        const SelLanding landing = below ? SEL_LAND_AFTER : SEL_LAND_BEFORE;
        status = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, landing }, texts, kept);
    }
    sel_set_destroy(points);
    return status;
}

/**
 * opens an undo edit group on the buffer slot if one is not already open.
 *
 * @param ed active edit context, must not be null.
 * @return success when an edit group is open, or an undo initialization error.
 */
[[nodiscard]] static ExecStatus ensure_open_group(EditCtx* ed) {
    assert(ed != nullptr);

    if (ed->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_begin(ed);
}

/**
 * enters insert mode, begins an edit group, aligns or opens lines according to
 * the entry mode, and resets cursor goal columns.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param entry how insert mode is being entered.
 * @param frame frame scratch arena used for line opening allocations, must not be null.
 * @return success on completion, or an edit group, scan, or allocation error.
 */
[[nodiscard]] ExecStatus ins_enter(EditCtx* ed, InsertEntry entry, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);
    assert(!ed->slot->group_open);

    const bool from_select = ed->ws->mode == MODE_SELECT;
    ExecStatus status = ed_group_begin(ed);
    if (status != STATUS_OK) {
        return status;
    }
    switch (entry) {
    case INSERT_AT_START:
    case INSERT_AT_END:
    case INSERT_LINE_START:
    case INSERT_LINE_END:
        status = align_ranges(ed, entry);
        break;
    case INSERT_OPEN_BELOW:
        status = open_lines(ed, true, frame);
        break;
    case INSERT_OPEN_ABOVE:
        status = open_lines(ed, false, frame);
        break;
    }
    if (status != STATUS_OK) {
        return status;
    }
    ed->ws->mode = MODE_INSERT;
    ed->ws->insert_from_select = from_select;
    return ed_reset_goals(ed);
}

/**
 * switches back to insert mode while an undo edit group is already open.
 *
 * @param ed active edit context, must not be null with an open edit group.
 */
void ins_resume(EditCtx* ed) {
    assert(ed != nullptr);
    assert(ed->slot->group_open);

    ed->ws->mode = MODE_INSERT;
}

/**
 * commits the active buffer slot edit group if one is open.
 *
 * @param ed active edit context, must not be null.
 * @return success when already closed or committed, or an undo commit error.
 */
[[nodiscard]] ExecStatus ins_commit(EditCtx* ed) {
    assert(ed != nullptr);

    if (!ed->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_commit(ed);
}

/**
 * inserts raw text at every active insert cursor.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param text UTF-8 bytes to insert before each cursor.
 * @return success on completion, or an edit group or sweep error.
 */
[[nodiscard]] ExecStatus ins_text(EditCtx* ed, ByteSlice text) {
    assert(ed != nullptr);
    assert(ed->ws->mode == MODE_INSERT);

    if (text.len == 0) {
        return STATUS_OK;
    }
    const ExecStatus status = ensure_open_group(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, &text, 1);
}

/**
 * computes per-cursor space slices needed to reach the next tabstop when
 * expanding tabs.
 *
 * @param ed active edit context, must not be null.
 * @param spaces buffer of at least indent width ASCII spaces, must not be null.
 * @param width indentation stop width in columns.
 * @param texts output array of per-cursor slices, must not be null.
 * @return success on completion, or a buffer line or scan error.
 */
[[nodiscard]] static ExecStatus plan_tab_spaces(
    const EditCtx* ed,
    const uint8_t* spaces,
    uint32_t width,
    ByteSlice* texts
) {
    assert(ed != nullptr);
    assert(spaces != nullptr);
    assert(texts != nullptr);
    assert(width > 0);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const Selection* items = sel_set_items(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    const uint32_t tabstop = ed->view->cfg.tabstop;

    for (uint64_t index = 0; index < count; index += 1U) {
        uint64_t line = 0;
        uint64_t line_start = 0;
        const ExecStatus status =
            buffer_byte_to_line(ed->buf, items[index].head, &line, &line_start);
        if (status != STATUS_OK) {
            return status;
        }
        const uint64_t column =
            scan_column_of(&scan, tabstop, ed->view->cfg.width_mode, line_start, items[index].head);
        texts[index] = slice_from_parts(spaces, width - (column % width));
    }
    return scan.status;
}

/**
 * inserts a literal tab or spaces up to the next tabstop across every active
 * cursor according to buffer indentation options.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param frame frame scratch arena for computed space slices, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus ins_tab(EditCtx* ed, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);

    if (!ws_buffer_expandtab(ed->ws, ed->slot)) {
        return ins_text(ed, slice_from_cstr("\t"));
    }
    const uint32_t width = ws_buffer_indent_width(ed->ws, ed->slot, ed->view->cfg.tabstop);
    const uint64_t count = sel_set_count(ed->view->sel);
    void* raw_texts = nullptr;
    void* raw_spaces = nullptr;
    ExecStatus status = arena_alloc(frame, count * (uint64_t)sizeof(ByteSlice), 8, &raw_texts);
    if (status == STATUS_OK) {
        status = arena_alloc(frame, width, 1, &raw_spaces);
    }
    if (status != STATUS_OK) {
        return status;
    }
    core_memset(raw_spaces, ' ', width);

    ByteSlice* texts = raw_texts;
    status = plan_tab_spaces(ed, raw_spaces, width, texts);
    if (status != STATUS_OK) {
        return status;
    }
    status = ensure_open_group(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, texts, count);
}

/**
 * determines the byte range to remove for one cursor during insert-mode
 * backspace or forward delete.
 *
 * @param ed active edit context, must not be null.
 * @param scan active buffer scanner, must not be null.
 * @param head cursor byte offset.
 * @param total total byte length of the buffer.
 * @param backward true for backspace, false for forward delete.
 * @param out_range output deletion selection when present, must not be null.
 * @param out_found output flag indicating whether a deletable range exists, must not be null.
 */
static void delete_range_for(
    const EditCtx* ed,
    Scan* scan,
    uint64_t head,
    uint64_t total,
    bool backward,
    Selection* out_range,
    bool* out_found
) {
    assert(ed != nullptr);
    assert(scan != nullptr);
    assert(out_range != nullptr);
    assert(out_found != nullptr);

    if (!backward) {
        if (head >= total) {
            *out_found = false;
            return;
        }
        *out_range = sel_from_range(head, scan_next_boundary(scan, head), true);
        *out_found = true;
        return;
    }

    if (head == 0) {
        *out_found = false;
        return;
    }
    const bool enclosed = head < total && autopair_enclosed(ed, head);
    const uint64_t start = enclosed ? head - 1U : scan_prev_boundary(scan, head);
    const uint64_t end = enclosed ? head + 1U : head;
    *out_range = sel_from_range(start, end, true);
    *out_found = true;
}

/**
 * deletes one grapheme cluster before or after every active cursor, or deletes
 * both delimiters when backspacing directly between a matching automatic pair.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param backward true to delete before each cursor, false to delete forward.
 * @return success on completion, or a scan, selection, or edit sweep error.
 */
[[nodiscard]] ExecStatus ins_delete(EditCtx* ed, bool backward) {
    assert(ed != nullptr);
    assert(ed->ws->mode == MODE_INSERT);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    SelectionSet* ranges = nullptr;
    ExecStatus status = sel_set_create(allocator_heap(), &ranges);
    const Selection* items = sel_set_items(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    const uint64_t total = buffer_total_bytes(ed->buf);

    for (uint64_t index = 0; index < count && status == STATUS_OK; index += 1U) {
        Selection range = { 0 };
        bool found = false;
        delete_range_for(ed, &scan, items[index].head, total, backward, &range, &found);
        if (found) {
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
        status = ensure_open_group(ed);
        if (status == STATUS_OK) {
            status = ed_sweep_other(
                ed, ranges, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0
            );
        }
        if (status == STATUS_OK) {
            status = ed_changes_finish(ed, true, ASSOC_AFTER);
        }
    }
    sel_set_destroy(ranges);
    return status;
}

/**
 * advances vertical insert-mode landings onto the line content end when the
 * remembered goal column is at or past the last grapheme on that line.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a buffer scan error.
 */
[[nodiscard]] static ExecStatus fix_vertical_landing(EditCtx* ed) {
    assert(ed != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    const uint32_t tabstop = ed->view->cfg.tabstop;
    const WidthMode width_mode = ed->view->cfg.width_mode;

    for (uint64_t index = 0; index < count; index += 1U) {
        const uint64_t goal = goal_cols_get(&ed->view->goals, index);
        const uint64_t offset = items[index].head;
        ScanLine line = { 0 };
        scan_line_at(&scan, scan_line_of(&scan, offset), &line);
        ScanUnit unit = { 0 };
        const bool on_last_unit = goal != GOAL_COL_NONE && offset < line.content_end
                                  && scan_unit_at(&scan, offset, &unit)
                                  && unit.end == line.content_end;
        if (!on_last_unit) {
            continue;
        }
        const uint64_t column = scan_column_of(&scan, tabstop, width_mode, line.start, offset);
        const uint64_t width = scan_unit_width(&scan, unit, column, tabstop, width_mode);
        if (goal >= column + width) {
            items[index] = sel_point(line.content_end);
        }
    }
    return scan.status;
}

/**
 * moves every insert cursor to the content end of its current line.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a scan or normalization error.
 */
[[nodiscard]] static ExecStatus move_to_line_end(EditCtx* ed) {
    assert(ed != nullptr);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
        items[index] = sel_point(line_content_end(&scan, scan_cursor(&scan, items[index])));
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(ed->view->sel);
}

/**
 * commits any open insert edit group and moves every insert cursor using the
 * requested motion while keeping point cursors.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param kind motion kind to execute.
 * @return success on completion, or a commit, motion, or selection error.
 */
[[nodiscard]] ExecStatus ins_move(EditCtx* ed, MotionKind kind) {
    assert(ed != nullptr);
    assert(ed->ws->mode == MODE_INSERT);

    ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    if (kind == MOTION_GOTO_LINE_END) {
        return move_to_line_end(ed);
    }
    const MotionCtx motion_ctx = editor_motion_ctx(ed);
    const MotionSpec spec = { .kind = kind, .count = 1, .extend = false, .target = slice_empty() };
    status = motion_apply(&motion_ctx, ed->view->sel, &ed->view->goals, spec);
    if (status != STATUS_OK) {
        return status;
    }
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
        items[index] = sel_point(sel_start(items[index]));
    }
    if (kind == MOTION_UP || kind == MOTION_DOWN) {
        status = fix_vertical_landing(ed);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return sel_set_normalize(ed->view->sel);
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
    const uint64_t offset = scan_snap(scan, selection.head);
    const uint64_t line_start = scan_line_start_or_total(scan, scan_line_of(scan, offset));
    if (offset > line_start) {
        return sel_from_range(scan_prev_boundary(scan, offset), offset, true);
    }
    return scan_cell(scan, offset);
}

/**
 * leaves insert mode, converts empty point cursors back into single-cell
 * normal selections, closes completion popups, commits the open edit group, and
 * resets goal columns.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @return success on completion, or a scan, normalization, or commit error.
 */
[[nodiscard]] ExecStatus ins_escape(EditCtx* ed) {
    assert(ed != nullptr);
    assert(ed->ws->mode == MODE_INSERT);

    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(ed->view->sel);
    const uint64_t count = sel_set_count(ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
        items[index] = escape_selection(&scan, items[index]);
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    ExecStatus status = sel_set_normalize(ed->view->sel);
    if (status != STATUS_OK) {
        return status;
    }
    ed->ws->mode = MODE_NORMAL;
    ed->ws->insert_from_select = false;
    comp_close_popups(ed->ws);
    status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_reset_goals(ed);
}
