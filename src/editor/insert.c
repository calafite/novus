#include "editor/insert.h"

#include "buffer/buffer.h"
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

static ExecStatus align_ranges(EditCtx* ed, InsertEntry entry) {
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        Selection sel = items[i];
        switch (entry) {
        case INSERT_AT_START:
            items[i] = sel_from_range(sel_start(sel), sel_end(sel), false);
            break;
        case INSERT_AT_END:
            items[i] = sel_point(sel_end(sel));
            break;
        case INSERT_LINE_START: {
            ScanLine line = { 0 };
            scan_line_at(&scan, scan_line_of(&scan, scan_cursor(&scan, sel)), &line);
            uint64_t pos = line.start;
            ScanUnit unit = { 0 };
            while (pos < line.content_end && scan_unit_at(&scan, pos, &unit)
                   && (unit.cp == ' ' || unit.cp == '\t')) {
                pos = unit.end;
            }
            items[i] = sel_point(pos);
            break;
        }
        case INSERT_LINE_END: {
            ScanLine line = { 0 };
            scan_line_at(&scan, scan_line_of(&scan, scan_cursor(&scan, sel)), &line);
            items[i] = sel_point(line.content_end);
            break;
        }
        case INSERT_OPEN_BELOW:
        case INSERT_OPEN_ABOVE:
            assert(false);
            break;
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(&ed->view->sel);
}

static ExecStatus open_lines(EditCtx* ed, bool below, Arena* frame) {
    uint64_t count = sel_set_count(&ed->view->sel);
    void* raw_pos = nullptr;
    void* raw_text = nullptr;
    ExecStatus st = arena_alloc(frame, count * (uint64_t)sizeof(uint64_t), 8, &raw_pos);
    if (st == STATUS_OK) {
        st = arena_alloc(frame, count * (uint64_t)sizeof(ByteSlice), 8, &raw_text);
    }
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t* pos = raw_pos;
    ByteSlice* text = raw_text;
    uint64_t kept = 0;
    uint64_t primary = 0;
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const Selection* items = sel_set_items(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        Selection sel = items[i];
        uint64_t probe = sel_start(sel);
        if (below) {
            probe = sel_len(sel) > 0 ? sel_end(sel) - 1U : sel_end(sel);
        }
        ScanLine line = { 0 };
        scan_line_at(&scan, scan_line_of(&scan, probe), &line);
        uint64_t at = below ? line.content_end : line.start;
        bool crlf = line.end - line.content_end == 2U;
        if (kept > 0 && pos[kept - 1U] == at) {
            if (i == ed->view->sel.primary) {
                primary = kept - 1U;
            }
            continue;
        }
        if (i == ed->view->sel.primary) {
            primary = kept;
        }
        pos[kept] = at;
        text[kept] = crlf ? slice_from_parts(CRLF_TEXT, 2) : slice_from_parts(LF_TEXT, 1);
        kept += 1U;
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    SelectionSet points = { 0 };
    sel_set_init(&points);
    for (uint64_t i = 0; i < kept && st == STATUS_OK; i += 1U) {
        st = sel_set_push(&points, sel_point(pos[i]));
    }
    points.primary = primary;
    if (st == STATUS_OK) {
        ed_swap_set(ed, &points);
        SelLanding landing = below ? SEL_LAND_AFTER : SEL_LAND_BEFORE;
        st = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, landing }, text, kept);
    }
    sel_set_destroy(&points);
    return st;
}

[[nodiscard]] ExecStatus ins_enter(EditCtx* ed, InsertEntry entry, Arena* frame) {
    assert(!ed->slot->group_open);
    bool from_select = ed->ws->mode == MODE_SELECT;
    ExecStatus st = ed_group_begin(ed);
    if (st != STATUS_OK) {
        return st;
    }
    switch (entry) {
    case INSERT_AT_START:
    case INSERT_AT_END:
    case INSERT_LINE_START:
    case INSERT_LINE_END:
        st = align_ranges(ed, entry);
        break;
    case INSERT_OPEN_BELOW:
        st = open_lines(ed, true, frame);
        break;
    case INSERT_OPEN_ABOVE:
        st = open_lines(ed, false, frame);
        break;
    }
    if (st != STATUS_OK) {
        return st;
    }
    ed->ws->mode = MODE_INSERT;
    ed->ws->insert_from_select = from_select;
    return ed_reset_goals(ed);
}

void ins_resume(EditCtx* ed) {
    assert(ed->slot->group_open);
    ed->ws->mode = MODE_INSERT;
}

[[nodiscard]] ExecStatus ins_commit(EditCtx* ed) {
    if (!ed->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_commit(ed);
}

static ExecStatus ensure_open_group(EditCtx* ed) {
    if (ed->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_begin(ed);
}

[[nodiscard]] ExecStatus ins_text(EditCtx* ed, ByteSlice text) {
    assert(ed->ws->mode == MODE_INSERT);
    if (text.len == 0) {
        return STATUS_OK;
    }
    ExecStatus st = ensure_open_group(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, &text, 1);
}

[[nodiscard]] ExecStatus ins_tab(EditCtx* ed, Arena* frame) {
    if (!ws_buffer_expandtab(ed->ws, ed->slot)) {
        return ins_text(ed, slice_from_cstr("\t"));
    }
    uint32_t tabstop = ed->view->cfg.tabstop;
    uint32_t width = ws_buffer_indent_width(ed->ws, ed->slot, tabstop);
    uint64_t count = sel_set_count(&ed->view->sel);
    void* raw_text = nullptr;
    void* raw_spaces = nullptr;
    ExecStatus st = arena_alloc(frame, count * (uint64_t)sizeof(ByteSlice), 8, &raw_text);
    if (st == STATUS_OK) {
        st = arena_alloc(frame, width, 1, &raw_spaces);
    }
    if (st != STATUS_OK) {
        return st;
    }
    core_memset(raw_spaces, ' ', width);
    ByteSlice* text = raw_text;
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const Selection* items = sel_set_items(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        uint64_t line = 0;
        uint64_t line_start = 0;
        st = buffer_byte_to_line(ed->buf, items[i].head, &line, &line_start);
        if (st != STATUS_OK) {
            return st;
        }
        uint64_t col = scan_column_of(
            &scan, tabstop, ed->view->cfg.width_mode, line_start, items[i].head
        );
        text[i] = slice_from_parts(raw_spaces, width - (col % width));
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    st = ensure_open_group(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, text, count);
}

[[nodiscard]] ExecStatus ins_delete(EditCtx* ed, bool backward) {
    assert(ed->ws->mode == MODE_INSERT);
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    SelectionSet doomed = { 0 };
    sel_set_init(&doomed);
    const Selection* items = sel_set_items(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    uint64_t total = buffer_total_bytes(ed->buf);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1U) {
        uint64_t head = items[i].head;
        if (backward && head > 0 && head < total && autopair_enclosed(ed, head)) {
            st = sel_set_push(&doomed, sel_from_range(head - 1U, head + 1U, true));
        } else if (backward && head > 0) {
            st = sel_set_push(&doomed, sel_from_range(scan_prev_boundary(&scan, head), head, true));
        } else if (!backward && head < total) {
            st = sel_set_push(&doomed, sel_from_range(head, scan_next_boundary(&scan, head), true));
        }
    }
    if (st == STATUS_OK) {
        st = scan.status;
    }
    if (st == STATUS_OK) {
        st = sel_set_normalize(&doomed);
    }
    if (st == STATUS_OK && sel_set_count(&doomed) > 0) {
        st = ensure_open_group(ed);
        if (st == STATUS_OK) {
            st = ed_sweep_other(
                ed, &doomed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0
            );
        }
        if (st == STATUS_OK) {
            st = ed_changes_finish(ed, true, ASSOC_AFTER);
        }
    }
    sel_set_destroy(&doomed);
    return st;
}

static ExecStatus fix_vertical_landing(EditCtx* ed) {
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        uint64_t goal = goal_cols_get(&ed->view->goals, i);
        uint64_t pos = items[i].head;
        ScanLine line = { 0 };
        scan_line_at(&scan, scan_line_of(&scan, pos), &line);
        ScanUnit unit = { 0 };
        if (goal == GOAL_COL_NONE || pos >= line.content_end || !scan_unit_at(&scan, pos, &unit)
            || unit.end != line.content_end) {
            continue;
        }
        uint32_t tabstop = ed->view->cfg.tabstop;
        uint64_t col = scan_column_of(&scan, tabstop, ed->view->cfg.width_mode, line.start, pos);
        uint64_t width = scan_unit_width(&scan, unit, col, tabstop, ed->view->cfg.width_mode);
        if (goal >= col + width) {
            items[i] = sel_point(line.content_end);
        }
    }
    return scan.status;
}

static ExecStatus move_to_line_end(EditCtx* ed) {
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        ScanLine line = { 0 };
        scan_line_at(&scan, scan_line_of(&scan, scan_cursor(&scan, items[i])), &line);
        items[i] = sel_point(line.content_end);
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(&ed->view->sel);
}

[[nodiscard]] ExecStatus ins_move(EditCtx* ed, MotionKind kind) {
    assert(ed->ws->mode == MODE_INSERT);
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    if (kind == MOTION_GOTO_LINE_END) {
        return move_to_line_end(ed);
    }
    MotionCtx ctx = editor_motion_ctx(ed);
    MotionSpec spec = { .kind = kind, .count = 1, .extend = false, .target = slice_empty() };
    st = motion_apply(&ctx, &ed->view->sel, &ed->view->goals, spec);
    if (st != STATUS_OK) {
        return st;
    }
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        items[i] = sel_point(sel_start(items[i]));
    }
    if (kind == MOTION_UP || kind == MOTION_DOWN) {
        st = fix_vertical_landing(ed);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return sel_set_normalize(&ed->view->sel);
}

[[nodiscard]] ExecStatus ins_escape(EditCtx* ed) {
    assert(ed->ws->mode == MODE_INSERT);
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (!sel_is_empty(items[i])) {
            continue;
        }
        uint64_t pos = scan_snap(&scan, items[i].head);
        uint64_t line_start = scan_line_start_or_total(&scan, scan_line_of(&scan, pos));
        uint64_t prev = scan_prev_boundary(&scan, pos);
        if (pos > line_start) {
            items[i] = sel_from_range(prev, pos, true);
        } else {
            items[i] = scan_cell(&scan, pos);
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    ExecStatus st = sel_set_normalize(&ed->view->sel);
    if (st != STATUS_OK) {
        return st;
    }
    ed->ws->mode = MODE_NORMAL;
    ed->ws->insert_from_select = false;
    comp_close_popups(ed->ws);
    st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return ed_reset_goals(ed);
}
