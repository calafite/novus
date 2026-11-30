#include "editor/command.h"

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/insert.h"
#include "editor/registers.h"
#include "selection/cursor.h"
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
#include <stdint.h>

[[nodiscard]] ExecStatus cmd_motion(
    EditCtx* ed,
    MotionKind kind,
    uint32_t count,
    ByteSlice target
) {
    MotionCtx ctx = editor_motion_ctx(ed);
    MotionSpec spec = {
        .kind = kind,
        .count = max_u32(count, 1U),
        .extend = ed->ws->mode == MODE_SELECT,
        .target = target,
    };
    return motion_apply(&ctx, &ed->view->sel, &ed->view->goals, spec);
}

typedef struct {
    uint64_t line;
    uint64_t start;
    uint64_t row;
} RowPos;

static ExecStatus rows_down(const LayoutEnv* env, const Buffer* buf, RowPos* pos, uint64_t count) {
    uint64_t remaining = count;
    uint64_t line_count = buffer_line_count(buf);
    for (;;) {
        uint64_t rows = layout_count_visual_rows(env, pos->start);
        uint64_t avail = rows - 1U - pos->row;
        if (remaining <= avail) {
            pos->row += remaining;
            return STATUS_OK;
        }
        remaining -= avail + 1U;
        if (pos->line + 1U >= line_count) {
            pos->row = rows - 1U;
            return STATUS_OK;
        }
        pos->line += 1U;
        pos->row = 0;
        ExecStatus st = buffer_line_start(buf, pos->line, &pos->start);
        if (st != STATUS_OK) {
            return st;
        }
    }
}

static ExecStatus rows_up(const LayoutEnv* env, const Buffer* buf, RowPos* pos, uint64_t count) {
    uint64_t remaining = count;
    for (;;) {
        if (remaining <= pos->row) {
            pos->row -= remaining;
            return STATUS_OK;
        }
        remaining -= pos->row + 1U;
        if (pos->line == 0) {
            pos->row = 0;
            return STATUS_OK;
        }
        pos->line -= 1U;
        ExecStatus st = buffer_line_start(buf, pos->line, &pos->start);
        if (st != STATUS_OK) {
            return st;
        }
        pos->row = layout_count_visual_rows(env, pos->start) - 1U;
    }
}

[[nodiscard]] ExecStatus cmd_visual_rows(EditCtx* ed, bool down, uint32_t count) {
    LayoutEnv env = editor_layout_env(ed);
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    bool extend = ed->ws->mode == MODE_SELECT;
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t total = sel_set_count(&ed->view->sel);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; i < total && st == STATUS_OK; i += 1U) {
        uint64_t cursor = scan_cursor(&scan, items[i]);
        RowPos pos = { 0 };
        st = buffer_byte_to_line(ed->buf, cursor, &pos.line, &pos.start);
        if (st != STATUS_OK) {
            break;
        }
        VisualPos vp = layout_byte_to_visual(&env, pos.start, cursor);
        pos.row = vp.row;
        uint64_t steps = max_u32(count, 1U);
        st = down ? rows_down(&env, ed->buf, &pos, steps) : rows_up(&env, ed->buf, &pos, steps);
        if (st != STATUS_OK) {
            break;
        }
        uint64_t target = layout_visual_to_byte(&env, pos.start, pos.row, vp.col);
        ScanLine line = { 0 };
        scan_line_at(&scan, pos.line, &line);
        if (target >= line.content_end && line.content_end > line.start) {
            target = scan_prev_boundary(&scan, line.content_end);
        }
        target = scan_snap(&scan, target);
        if (extend) {
            items[i] = scan_place(&scan, scan_extend_anchor(&scan, items[i]), target);
        } else {
            items[i] = scan_cell(&scan, target);
        }
    }
    if (st == STATUS_OK) {
        st = scan.status;
    }
    if (st == STATUS_OK) {
        st = sel_set_normalize(&ed->view->sel);
    }
    if (st == STATUS_OK) {
        st = ed_reset_goals(ed);
    }
    return st;
}

[[nodiscard]] ExecStatus cmd_select_all(EditCtx* ed) {
    ExecStatus st = sel_select_all(ed->buf, &ed->view->sel);
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

[[nodiscard]] ExecStatus cmd_collapse(EditCtx* ed) {
    ExecStatus st = sel_collapse_to_cursor(ed->buf, &ed->view->sel);
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

[[nodiscard]] ExecStatus cmd_keep_primary(EditCtx* ed) {
    ExecStatus st = sel_keep_primary(&ed->view->sel);
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

[[nodiscard]] ExecStatus cmd_flip(EditCtx* ed) {
    return sel_flip(&ed->view->sel);
}

[[nodiscard]] ExecStatus cmd_copy_lines(EditCtx* ed, bool down, uint32_t count) {
    MotionCtx ctx = editor_motion_ctx(ed);
    ExecStatus st = sel_copy_to_line(
        &ctx, &ed->view->sel, down ? SEL_COPY_DOWN : SEL_COPY_UP, max_u32(count, 1U)
    );
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

[[nodiscard]] ExecStatus cmd_match_bracket(EditCtx* ed) {
    ExecStatus st = textobj_match_bracket(ed->buf, &ed->view->sel, ed->ws->mode == MODE_SELECT);
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

[[nodiscard]] ExecStatus cmd_textobj(EditCtx* ed, uint32_t key, bool around, uint32_t count) {
    TextObjSpec spec = { 0 };
    if (!textobj_spec_from_char(key, &spec)) {
        ws_set_message(ed->ws, "unknown text object");
        return STATUS_OK;
    }
    spec.around = around;
    spec.count = max_u32(count, 1U);
    ExecStatus st = textobj_select(ed->buf, &ed->view->sel, spec);
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

static ExecStatus finish_surround(EditCtx* ed, UndoId before, UndoId after, ExecStatus st) {
    if (st == STATUS_ERR_NOT_FOUND) {
        ws_set_message(ed->ws, "no surrounding pair");
        return STATUS_OK;
    }
    if (st == STATUS_ERR_INVALID) {
        ws_set_message(ed->ws, "surround needs an ASCII bracket or quote");
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (undo_id_eq(before, after)) {
        change_set_clear(&ed->ws->changes);
    } else {
        const UndoNode* node = undo_tree_get_const(&ed->buf->undo, after);
        st = change_set_clone(&node->changes, &ed->ws->changes);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return ed_changes_finish(ed, false, ASSOC_AFTER);
}

[[nodiscard]] ExecStatus cmd_surround_add(EditCtx* ed, uint32_t key) {
    assert(!ed->slot->group_open);
    UndoId before = ed->buf->undo.current;
    UndoId after = before;
    ExecStatus st = surround_add(ed->buf, &ed->view->sel, key, &after);
    return finish_surround(ed, before, after, st);
}

[[nodiscard]] ExecStatus cmd_surround_delete(EditCtx* ed, uint32_t key) {
    assert(!ed->slot->group_open);
    UndoId before = ed->buf->undo.current;
    UndoId after = before;
    ExecStatus st = surround_delete(ed->buf, &ed->view->sel, key, &after);
    return finish_surround(ed, before, after, st);
}

[[nodiscard]] ExecStatus cmd_surround_replace(EditCtx* ed, uint32_t from_key, uint32_t to_key) {
    assert(!ed->slot->group_open);
    UndoId before = ed->buf->undo.current;
    UndoId after = before;
    ExecStatus st = surround_replace(ed->buf, &ed->view->sel, from_key, to_key, &after);
    return finish_surround(ed, before, after, st);
}

static ExecStatus gather_selected_text(const EditCtx* ed, RegSlot* slot) {
    HeapBuf tmp = { 0 };
    heap_buf_init(&tmp);
    const Selection* items = sel_set_items(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1U) {
        uint64_t len = sel_len(items[i]);
        st = heap_buf_resize(&tmp, len);
        if (st == STATUS_OK && len > 0) {
            st = buffer_read(ed->buf, sel_start(items[i]), len, tmp.data);
        }
        if (st == STATUS_OK) {
            st = reg_slot_push(slot, slice_from_parts(tmp.data, len));
        }
    }
    heap_buf_destroy(&tmp);
    return st;
}

static ExecStatus emit_clipboard(EditCtx* ed, const RegSlot* slot) {
    HeapBuf joined = { 0 };
    HeapBuf seq = { 0 };
    heap_buf_init(&joined);
    heap_buf_init(&seq);
    ExecStatus st = STATUS_OK;
    uint64_t count = reg_slot_count(slot);
    for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1U) {
        ByteSlice value = reg_slot_value(slot, i);
        st = heap_buf_append(&joined, value.ptr, value.len);
        if (st == STATUS_OK && i + 1U < count) {
            st = heap_buf_append(&joined, "\n", 1);
        }
    }
    if (st == STATUS_OK) {
        st = osc52_build_copy(slice_from_parts(joined.data, joined.len), &seq);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&ed->ws->output, seq.data, seq.len);
    }
    heap_buf_destroy(&joined);
    heap_buf_destroy(&seq);
    return st;
}

static ExecStatus store_yank(EditCtx* ed, RegSlot* slot) {
    ExecStatus st = STATUS_OK;
    if (reg_id_eq(ed->ws->reg, REG_CLIPBOARD)) {
        st = emit_clipboard(ed, slot);
        if (st != STATUS_OK) {
            return st;
        }
    }
    reg_commit(&ed->ws->regs, ed->ws->reg, slot);
    return STATUS_OK;
}

static ExecStatus yank_selections(EditCtx* ed) {
    RegSlot slot = { 0 };
    reg_slot_init(&slot);
    ExecStatus st = gather_selected_text(ed, &slot);
    if (st == STATUS_OK) {
        st = store_yank(ed, &slot);
    }
    reg_slot_destroy(&slot);
    return st;
}

[[nodiscard]] ExecStatus cmd_yank(EditCtx* ed) {
    ExecStatus st = yank_selections(ed);
    if (st == STATUS_OK) {
        ws_set_message(ed->ws, sel_set_count(&ed->view->sel) == 1 ? "yanked 1 selection"
                                                            : "yanked selections");
    }
    return st;
}

[[nodiscard]] ExecStatus cmd_delete(EditCtx* ed) {
    ExecStatus st = yank_selections(ed);
    if (st == STATUS_OK) {
        st = ed_group_begin(ed);
    }
    if (st == STATUS_OK) {
        st = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0);
    }
    if (st == STATUS_OK) {
        st = sel_collapse_to_cursor(ed->buf, &ed->view->sel);
    }
    if (st == STATUS_OK) {
        st = ed_group_commit(ed);
    }
    return st;
}

[[nodiscard]] ExecStatus cmd_change(EditCtx* ed) {
    ExecStatus st = yank_selections(ed);
    if (st == STATUS_OK) {
        st = ed_group_begin(ed);
    }
    if (st == STATUS_OK) {
        st = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0);
    }
    if (st == STATUS_OK) {
        ins_resume(ed);
    }
    return st;
}

static ExecStatus cells_for_empty(EditCtx* ed) {
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    Selection* items = sel_set_items_mut(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (sel_is_empty(items[i])) {
            items[i] = scan_cell(&scan, scan_snap(&scan, items[i].head));
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(&ed->view->sel);
}

static bool ends_with_newline(ByteSlice value) {
    return value.len > 0 && value.ptr[value.len - 1U] == '\n';
}

typedef struct {
    uint64_t* pos;
    ByteSlice* text;
    uint64_t count;
    uint64_t primary;
} PastePlan;

static ExecStatus plan_paste(
    EditCtx* ed,
    bool after,
    Arena* frame,
    PastePlan* plan
) {
    uint64_t sels = sel_set_count(&ed->view->sel);
    uint64_t values = reg_count(&ed->ws->regs, ed->ws->reg);
    void* raw_pos = nullptr;
    void* raw_text = nullptr;
    ExecStatus st = arena_alloc(frame, sels * (uint64_t)sizeof(uint64_t), 8, &raw_pos);
    if (st != STATUS_OK) {
        return st;
    }
    st = arena_alloc(frame, sels * (uint64_t)sizeof(ByteSlice), 8, &raw_text);
    if (st != STATUS_OK) {
        return st;
    }
    plan->pos = raw_pos;
    plan->text = raw_text;
    plan->count = 0;
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    const Selection* items = sel_set_items(&ed->view->sel);
    for (uint64_t i = 0; i < sels && st == STATUS_OK; i += 1U) {
        ByteSlice value = reg_value(&ed->ws->regs, ed->ws->reg, values == sels ? i : 0);
        uint64_t pos = after ? sel_end(items[i]) : sel_start(items[i]);
        if (ends_with_newline(value)) {
            uint64_t probe = after && sel_len(items[i]) > 0 ? pos - 1U : pos;
            ScanLine line = { 0 };
            scan_line_at(&scan, scan_line_of(&scan, probe), &line);
            pos = after ? line.end : line.start;
            if (after && line.end == line.content_end) {
                void* joined = nullptr;
                st = arena_alloc(frame, value.len, 1, &joined);
                if (st != STATUS_OK) {
                    break;
                }
                uint8_t* bytes = joined;
                bytes[0] = '\n';
                core_memcpy(bytes + 1, value.ptr, value.len - 1U);
                value = slice_from_parts(bytes, value.len);
            }
        }
        if (plan->count > 0) {
            pos = max_u64(pos, plan->pos[plan->count - 1U]);
        }
        if (plan->count > 0 && plan->pos[plan->count - 1U] == pos) {
            if (i == ed->view->sel.primary) {
                plan->primary = plan->count - 1U;
            }
            continue;
        }
        if (i == ed->view->sel.primary) {
            plan->primary = plan->count;
        }
        plan->pos[plan->count] = pos;
        plan->text[plan->count] = value;
        plan->count += 1U;
    }
    return st == STATUS_OK ? scan.status : st;
}

[[nodiscard]] ExecStatus cmd_paste(EditCtx* ed, bool after, Arena* frame) {
    if (reg_count(&ed->ws->regs, ed->ws->reg) == 0) {
        ws_set_message(ed->ws, "register is empty");
        return STATUS_OK;
    }
    PastePlan plan = { 0 };
    ExecStatus st = plan_paste(ed, after, frame, &plan);
    if (st != STATUS_OK) {
        return st;
    }
    SelectionSet points = { 0 };
    sel_set_init(&points);
    for (uint64_t i = 0; i < plan.count && st == STATUS_OK; i += 1U) {
        st = sel_set_push(&points, sel_point(plan.pos[i]));
    }
    points.primary = plan.primary;
    if (st == STATUS_OK) {
        st = ed_group_begin(ed);
    }
    if (st == STATUS_OK) {
        st = ed_sweep_other(
            ed,
            &points,
            (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_COVER },
            plan.text,
            plan.count
        );
    }
    if (st == STATUS_OK) {
        ed_swap_set(ed, &points);
        st = ed_changes_finish(ed, false, ASSOC_AFTER);
    }
    sel_set_destroy(&points);
    if (st == STATUS_OK) {
        st = cells_for_empty(ed);
    }
    if (st == STATUS_OK) {
        st = ed_group_commit(ed);
    }
    return st;
}

static ExecStatus build_replacements(
    EditCtx* ed,
    ByteSlice replacement,
    RegSlot* texts
) {
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    HeapBuf tmp = { 0 };
    heap_buf_init(&tmp);
    const Selection* items = sel_set_items(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1U) {
        tmp.len = 0;
        uint64_t end = sel_end(items[i]);
        uint64_t pos = sel_start(items[i]);
        ScanUnit unit = { 0 };
        while (st == STATUS_OK && pos < end && scan_unit_at(&scan, pos, &unit)) {
            ByteSlice keep = replacement;
            if (scan_unit_is_eol(unit)) {
                keep = scan_unit_bytes(&scan, unit);
            }
            st = heap_buf_append(&tmp, keep.ptr, keep.len);
            pos = unit.end;
        }
        if (st == STATUS_OK) {
            st = reg_slot_push(texts, slice_from_parts(tmp.data, tmp.len));
        }
    }
    heap_buf_destroy(&tmp);
    return st == STATUS_OK ? scan.status : st;
}

[[nodiscard]] ExecStatus cmd_replace(EditCtx* ed, ByteSlice replacement, Arena* frame) {
    RegSlot texts = { 0 };
    reg_slot_init(&texts);
    ExecStatus st = build_replacements(ed, replacement, &texts);
    uint64_t count = sel_set_count(&ed->view->sel);
    ByteSlice* slices = nullptr;
    if (st == STATUS_OK) {
        void* raw = nullptr;
        st = arena_alloc(frame, count * (uint64_t)sizeof(ByteSlice), 8, &raw);
        slices = raw;
    }
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        slices[i] = reg_slot_value(&texts, i);
    }
    if (st == STATUS_OK) {
        st = ed_group_begin(ed);
    }
    if (st == STATUS_OK) {
        st = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, slices, count);
    }
    if (st == STATUS_OK) {
        st = ed_group_commit(ed);
    }
    reg_slot_destroy(&texts);
    return st;
}

constexpr uint64_t INDENT_TEXT_CAP = 4096;

static ExecStatus collect_line_edits(
    EditCtx* ed,
    bool dedent,
    uint32_t count,
    SelectionSet* edits,
    HeapBuf* overshoot
) {
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    uint32_t tabstop = ed->view->cfg.tabstop;
    uint64_t allowed = (uint64_t)count * ws_buffer_indent_width(ed->ws, ed->slot, tabstop);
    const Selection* items = sel_set_items(&ed->view->sel);
    uint64_t total = sel_set_count(&ed->view->sel);
    uint64_t next_line = 0;
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; i < total && st == STATUS_OK; i += 1U) {
        uint64_t first = scan_line_of(&scan, sel_start(items[i]));
        uint64_t last = first;
        if (sel_len(items[i]) > 0) {
            last = scan_line_of(&scan, sel_end(items[i]) - 1U);
        }
        for (uint64_t line_idx = max_u64(first, next_line); line_idx <= last; line_idx += 1U) {
            ScanLine line = { 0 };
            scan_line_at(&scan, line_idx, &line);
            if (!dedent) {
                if (line.content_end > line.start) {
                    st = sel_set_push(edits, sel_point(line.start));
                }
            } else {
                uint64_t col = 0;
                uint64_t pos = line.start;
                uint8_t byte = 0;
                uint8_t over = 0;
                while (pos < line.content_end && scan_byte(&scan, pos, &byte)) {
                    uint64_t advance = byte == ' ' ? 1U : tabstop - (col % tabstop);
                    if (byte != ' ' && byte != '\t') {
                        break;
                    }
                    if (col + advance > allowed) {
                        if (byte == '\t' && col < allowed) {
                            over = u8_from_u64(col + advance - allowed);
                            pos += 1U;
                        }
                        break;
                    }
                    col += advance;
                    pos += 1U;
                }
                if (pos > line.start) {
                    st = sel_set_push(edits, sel_from_range(line.start, pos, true));
                    if (st == STATUS_OK) {
                        st = heap_buf_append(overshoot, &over, 1);
                    }
                }
            }
            if (st != STATUS_OK) {
                break;
            }
        }
        next_line = max_u64(next_line, last + 1U);
    }
    return st == STATUS_OK ? scan.status : st;
}

[[nodiscard]] ExecStatus cmd_indent(EditCtx* ed, bool dedent, uint32_t count, Arena* frame) {
    count = max_u32(count, 1U);
    SelectionSet edits = { 0 };
    HeapBuf overshoot = { 0 };
    sel_set_init(&edits);
    heap_buf_init(&overshoot);
    ExecStatus st = collect_line_edits(ed, dedent, count, &edits, &overshoot);
    if (st == STATUS_OK && sel_set_count(&edits) == 0) {
        sel_set_destroy(&edits);
        heap_buf_destroy(&overshoot);
        return STATUS_OK;
    }
    ByteSlice text = slice_empty();
    ByteSlice* dedent_texts = nullptr;
    uint64_t dedent_count = 0;
    if (st == STATUS_OK && dedent) {
        dedent_count = sel_set_count(&edits);
        bool any = false;
        for (uint64_t i = 0; i < dedent_count; i += 1U) {
            any = any || overshoot.data[i] > 0;
        }
        void* raw_texts = nullptr;
        void* raw_spaces = nullptr;
        if (any) {
            st = arena_alloc(frame, dedent_count * (uint64_t)sizeof(ByteSlice), 8, &raw_texts);
        }
        if (any && st == STATUS_OK) {
            st = arena_alloc(frame, 256, 1, &raw_spaces);
        }
        if (any && st == STATUS_OK) {
            core_memset(raw_spaces, ' ', 256);
            dedent_texts = raw_texts;
            for (uint64_t i = 0; i < dedent_count; i += 1U) {
                dedent_texts[i] = slice_from_parts(raw_spaces, overshoot.data[i]);
            }
        }
    }
    if (st == STATUS_OK && !dedent) {
        bool expand = ws_buffer_expandtab(ed->ws, ed->slot);
        uint32_t tabstop = ed->view->cfg.tabstop;
        uint64_t unit = expand ? ws_buffer_indent_width(ed->ws, ed->slot, tabstop) : 1U;
        uint64_t len = min_u64(unit * count, INDENT_TEXT_CAP);
        void* raw = nullptr;
        st = arena_alloc(frame, len, 1, &raw);
        if (st == STATUS_OK) {
            core_memset(raw, expand ? 0x20U : 0x09U, len);
            text = slice_from_parts(raw, len);
        }
    }
    if (st == STATUS_OK) {
        st = ed_group_begin(ed);
    }
    if (st == STATUS_OK) {
        SelEditSpec spec = dedent ? (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }
                                  : (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP };
        if (dedent) {
            uint64_t n = dedent_texts != nullptr ? dedent_count : 0U;
            st = ed_sweep_other(ed, &edits, spec, dedent_texts, n);
        } else {
            st = ed_sweep_other(ed, &edits, spec, &text, 1U);
        }
    }
    if (st == STATUS_OK) {
        st = ed_changes_finish(ed, true, ASSOC_AFTER);
    }
    sel_set_destroy(&edits);
    heap_buf_destroy(&overshoot);
    if (st == STATUS_OK) {
        st = cells_for_empty(ed);
    }
    if (st == STATUS_OK) {
        st = ed_group_commit(ed);
    }
    return st;
}

[[nodiscard]] ExecStatus cmd_history(EditCtx* ed, bool redo, uint32_t count) {
    return ed_history(ed, redo, max_u32(count, 1U));
}
