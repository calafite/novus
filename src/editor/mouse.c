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

void hit_map_init(HitMap* map) {
    assert(map != nullptr);
    heap_buf_init(&map->regions);
}

void hit_map_destroy(HitMap* map) {
    assert(map != nullptr);
    heap_buf_destroy(&map->regions);
}

void hit_map_clear(HitMap* map) {
    assert(map != nullptr);
    map->regions.len = 0;
}

[[nodiscard]] ExecStatus hit_map_push(HitMap* map, ViewRect rect, HitKind kind, uint32_t index) {
    assert(map != nullptr);
    HitRegion region = { .rect = rect, .kind = kind, .index = index };
    return heap_buf_append(&map->regions, &region, (uint64_t)sizeof(region));
}

const HitRegion* hit_map_find(const HitMap* map, uint16_t col, uint16_t row) {
    assert(map != nullptr);
    uint64_t count = map->regions.len / (uint64_t)sizeof(HitRegion);
    const HitRegion* items = (const HitRegion*)map->regions.data;
    for (uint64_t i = count; i > 0; i -= 1U) {
        const HitRegion* region = &items[i - 1U];
        ViewRect r = region->rect;
        if (col >= r.x && (uint32_t)col < (uint32_t)r.x + r.w && row >= r.y
            && (uint32_t)row < (uint32_t)r.y + r.h) {
            return region;
        }
    }
    return nullptr;
}

void mouse_state_init(MouseState* mouse) {
    assert(mouse != nullptr);
    *mouse = (MouseState){ 0 };
    hit_map_init(&mouse->hits);
}

void mouse_state_destroy(MouseState* mouse) {
    assert(mouse != nullptr);
    hit_map_destroy(&mouse->hits);
}

static EditCtx ctx_for(Workspace* ws, ViewId id) {
    View* view = ws_view(ws, id);
    BufferSlot* slot = ws_buffer(ws, view->buffer);
    return (EditCtx){ .ws = ws, .view_id = id, .view = view, .slot = slot, .buf = &slot->buf };
}

static bool rect_has(ViewRect r, uint16_t col, uint16_t row) {
    return col >= r.x && (uint32_t)col < (uint32_t)r.x + r.w && row >= r.y
        && (uint32_t)row < (uint32_t)r.y + r.h;
}

static ViewId view_at(const Workspace* ws, uint16_t col, uint16_t row) {
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        const View* view = ws_view_const(ws, id);
        if (ws_view_visible(view) && rect_has(view->rect, col, row)) {
            return id;
        }
    }
    return VIEW_NULL;
}

static bool is_status_row(const View* view, uint16_t row) {
    return (uint32_t)row + 1U == (uint32_t)view->rect.y + view->rect.h;
}

static ExecStatus leave_insert_for_other_view(Workspace* ws, ViewId target) {
    if (ws->mode != MODE_INSERT || view_id_eq(target, ws->focus)) {
        return STATUS_OK;
    }
    EditCtx ed = editor_focus(ws);
    return ins_escape(&ed);
}

static ExecStatus focus_view(Workspace* ws, ViewId target) {
    ws->tree.focused = false;
    ExecStatus st = leave_insert_for_other_view(ws, target);
    if (st != STATUS_OK) {
        return st;
    }
    comp_close_popups(ws);
    if (!view_id_eq(target, ws->focus)) {
        ws_focus_view(ws, target);
    } else {
        ws_reset_command_state(ws);
    }
    return STATUS_OK;
}

static ExecStatus set_cursor(EditCtx* ed, Selection sel, bool add, bool as_cell) {
    SelectionSet* set = &ed->view->sel;
    ExecStatus st = STATUS_OK;
    if (add) {
        st = sel_set_push(set, sel);
        if (st == STATUS_OK) {
            sel_set_set_primary(set, sel_set_count(set) - 1U);
        }
    } else {
        st = sel_set_assign_single(set, sel);
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (ed->ws->mode == MODE_INSERT || !as_cell) {
        st = sel_set_normalize(set);
    } else {
        st = sel_collapse_to_cursor(ed->buf, set);
    }
    return st == STATUS_OK ? ed_reset_goals(ed) : st;
}

static Selection word_at(const Buffer* buf, uint64_t pos) {
    Scan scan = { 0 };
    scan_init(&scan, buf);
    pos = scan_snap(&scan, pos);
    ScanUnit unit = { 0 };
    if (!scan_unit_at(&scan, pos, &unit)) {
        return scan_cell(&scan, pos);
    }
    WordCat cat = word_category(unit);
    if (cat == WORD_CAT_EOL) {
        return scan_cell(&scan, pos);
    }
    uint64_t start = unit.start;
    uint64_t end = unit.end;
    ScanUnit other = { 0 };
    while (scan_unit_before(&scan, start, &other) && word_category(other) == cat) {
        start = other.start;
    }
    while (scan_unit_at(&scan, end, &other) && word_category(other) == cat) {
        end = other.end;
    }
    return sel_from_range(start, end, true);
}

static ExecStatus hit_byte(EditCtx* ed, uint16_t col, uint16_t row, uint64_t* out) {
    ViewRect rect = editor_view_rect(ed);
    LayoutEnv env = editor_layout_env(ed);
    uint16_t last_col = u16_from_u32((uint32_t)rect.x + rect.w - 1U);
    uint16_t last_row = u16_from_u32((uint32_t)rect.y + rect.h - 1U);
    uint16_t at_col = col < rect.x ? rect.x : (col > last_col ? last_col : col);
    uint16_t at_row = row < rect.y ? rect.y : (row > last_row ? last_row : row);
    return layout_hit_test(&env, rect, &ed->view->anchor, at_col, at_row, out);
}

static uint8_t count_click(MouseState* mouse, const InputEvent* ev, uint64_t now_ns) {
    uint16_t col = u16_from_u32(ev->param_a);
    uint16_t row = u16_from_u32(ev->param_b);
    bool repeat = mouse->clicks == 1U && now_ns >= mouse->last_press_ns
        && now_ns - mouse->last_press_ns <= MOUSE_DOUBLE_CLICK_NS && mouse->last_col == col
        && mouse->last_row == row;
    mouse->clicks = repeat ? 2U : 1U;
    mouse->last_press_ns = now_ns;
    mouse->last_col = col;
    mouse->last_row = row;
    return mouse->clicks;
}

static ExecStatus text_press(
    Workspace* ws,
    const InputEvent* ev,
    ViewId id,
    uint64_t now_ns
) {
    ExecStatus st = focus_view(ws, id);
    if (st != STATUS_OK) {
        return st;
    }
    EditCtx ed = editor_focus(ws);
    if (ws->mode == MODE_INSERT) {
        st = ins_commit(&ed);
        if (st != STATUS_OK) {
            return st;
        }
    }
    uint64_t byte = 0;
    st = hit_byte(&ed, u16_from_u32(ev->param_a), u16_from_u32(ev->param_b), &byte);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t clicks = count_click(&ws->mouse, ev, now_ns);
    bool add = (ev->mods & KEY_MOD_ALT) != 0;
    ws->mouse.drag = DRAG_TEXT;
    ws->mouse.drag_view = id.raw;
    ws->mouse.anchor = byte;
    if (clicks == 2U && ws->mode != MODE_INSERT) {
        ws->mouse.clicks = 0;
        return set_cursor(&ed, word_at(ed.buf, byte), add, false);
    }
    return set_cursor(&ed, sel_point(byte), add, true);
}

static ExecStatus scroll_view(Workspace* ws, ViewId id, int32_t rows, Arena* frame);

static ExecStatus text_drag(Workspace* ws, const InputEvent* ev, Arena* frame) {
    ViewId id = { .raw = ws->mouse.drag_view };
    if (!slab_is_live(&ws->views, id.raw) || !view_id_eq(id, ws->focus)) {
        ws->mouse.drag = DRAG_NONE;
        return STATUS_OK;
    }
    EditCtx ed = editor_focus(ws);
    ViewRect rect = editor_view_rect(&ed);
    uint16_t row = u16_from_u32(ev->param_b);
    if (row < rect.y) {
        ExecStatus st = scroll_view(ws, id, -1, frame);
        if (st != STATUS_OK) {
            return st;
        }
    } else if ((uint32_t)row >= (uint32_t)rect.y + rect.h) {
        ExecStatus st = scroll_view(ws, id, 1, frame);
        if (st != STATUS_OK) {
            return st;
        }
    }
    uint64_t byte = 0;
    ExecStatus st = hit_byte(&ed, u16_from_u32(ev->param_a), row, &byte);
    if (st != STATUS_OK) {
        return st;
    }
    if (ws->mode == MODE_INSERT) {
        uint64_t anchor = ws->mouse.anchor;
        return sel_set_assign_single(&ed.view->sel, sel_from_range(anchor, byte, byte >= anchor));
    }
    Scan scan = { 0 };
    scan_init(&scan, ed.buf);
    Selection sel = scan_place(&scan, scan_snap(&scan, ws->mouse.anchor), scan_snap(&scan, byte));
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    st = sel_set_assign_single(&ed.view->sel, sel);
    return st == STATUS_OK ? ed_reset_goals(&ed) : st;
}

static bool vertical_border_at(const Workspace* ws, uint16_t col, uint16_t row, SplitId* out) {
    for (uint32_t i = 1; i < ws->splits.bump_end; i += 1U) {
        if (!slab_is_live(&ws->splits, i)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(ws, (SplitId){ .raw = i });
        if (node->kind == SPLIT_VERTICAL && node->has_border && node->border_x == col
            && row >= node->rect.y && (uint32_t)row < (uint32_t)node->rect.y + node->rect.h) {
            *out = (SplitId){ .raw = i };
            return true;
        }
    }
    return false;
}

static bool horizontal_edge_at(const Workspace* ws, uint16_t col, uint16_t row, SplitId* out) {
    for (uint32_t i = 1; i < ws->splits.bump_end; i += 1U) {
        if (!slab_is_live(&ws->splits, i)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(ws, (SplitId){ .raw = i });
        if (node->kind != SPLIT_HORIZONTAL || node->rect.w == 0 || node->rect.h == 0) {
            continue;
        }
        const SplitNode* first = ws_split_node_const(ws, node->first);
        const SplitNode* second = ws_split_node_const(ws, node->second);
        bool split_shown = first->rect.h > 0 && second->rect.h > 0;
        uint32_t edge = (uint32_t)first->rect.y + first->rect.h;
        if (split_shown && edge > 0 && (uint32_t)row + 1U == edge && col >= node->rect.x
            && (uint32_t)col < (uint32_t)node->rect.x + node->rect.w) {
            *out = (SplitId){ .raw = i };
            return true;
        }
    }
    return false;
}

static void border_drag(Workspace* ws, uint16_t col, uint16_t row) {
    SplitId id = { .raw = ws->mouse.drag_split };
    if (!slab_is_live(&ws->splits, id.raw)) {
        ws->mouse.drag = DRAG_NONE;
        return;
    }
    SplitNode* node = ws_split_node(ws, id);
    uint32_t span = 0;
    uint32_t first = 0;
    if (ws->mouse.border_vertical) {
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
    uint32_t ratio = (first * WS_RATIO_DEN + span - 1U) / span;
    node->ratio = u16_from_u32(max_u32(1U, min_u32(ratio, BORDER_RATIO_MAX)));
    ws_relayout(ws);
}

static ExecStatus close_tab(Workspace* ws, BufferId id) {
    if (ws->mode == MODE_INSERT) {
        EditCtx ed = editor_focus(ws);
        ExecStatus st = ins_escape(&ed);
        if (st != STATUS_OK) {
            return st;
        }
    }
    bool armed = ws->mouse.armed_close == id.raw;
    ws->mouse.armed_close = 0;
    ExecStatus st = ws_close_buffer(ws, id, armed);
    if (st == STATUS_ERR_BUSY) {
        ws->mouse.armed_close = id.raw;
        ws_set_error(ws, "unsaved changes: click the close mark again to discard them");
        return STATUS_OK;
    }
    return st;
}

static ExecStatus tab_press(Workspace* ws, const HitRegion* hit) {
    BufferId id = { .raw = hit->index };
    if (!slab_is_live(&ws->buffers, id.raw)) {
        return STATUS_OK;
    }
    if (hit->kind == HIT_TAB_CLOSE) {
        return close_tab(ws, id);
    }
    ws->mouse.armed_close = 0;
    ws->tree.focused = false;
    ExecStatus st = leave_insert_for_other_view(ws, ws->focus);
    if (st == STATUS_OK && ws->mode == MODE_INSERT) {
        EditCtx ed = editor_focus(ws);
        st = ins_escape(&ed);
    }
    if (st != STATUS_OK) {
        return st;
    }
    comp_close_popups(ws);
    return ws_set_view_buffer(ws, ws->focus, id);
}

static ExecStatus diag_press(Workspace* ws, const HitRegion* hit) {
    ViewId id = { .raw = hit->index };
    if (!slab_is_live(&ws->views, id.raw)) {
        return STATUS_OK;
    }
    ExecStatus st = focus_view(ws, id);
    return st == STATUS_OK ? picker_open_diagnostics(ws) : st;
}

static ExecStatus popup_press(Workspace* ws, const HitRegion* hit, bool double_click) {
    if (hit->index >= comp_match_count(&ws->comp)) {
        return STATUS_OK;
    }
    ws->comp.selected = hit->index;
    return double_click ? comp_accept(ws) : STATUS_OK;
}

static ExecStatus press_overlay(
    Workspace* ws,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame,
    bool* out_handled
) {
    *out_handled = true;
    uint16_t col = u16_from_u32(ev->param_a);
    uint16_t row = u16_from_u32(ev->param_b);
    const HitRegion* hit = hit_map_find(&ws->mouse.hits, col, row);
    if (ws->mode == MODE_PICKER) {
        if (hit == nullptr || hit->kind != HIT_PICKER_ITEM) {
            return STATUS_OK;
        }
        bool second = count_click(&ws->mouse, ev, now_ns) == 2U;
        ws->mouse.clicks = second ? 0U : ws->mouse.clicks;
        return picker_click(ws, frame, hit->index, second);
    }
    if (ws->mode == MODE_COMMAND) {
        if (hit == nullptr || hit->kind != HIT_PROMPT_ITEM) {
            return STATUS_OK;
        }
        bool second = count_click(&ws->mouse, ev, now_ns) == 2U;
        ws->mouse.clicks = second ? 0U : ws->mouse.clicks;
        return ex_prompt_click_candidate(ws, frame, hit->index, second);
    }
    if (hit != nullptr && hit->kind == HIT_POPUP_ITEM && ws->comp.open) {
        bool second = count_click(&ws->mouse, ev, now_ns) == 2U;
        ws->mouse.clicks = second ? 0U : ws->mouse.clicks;
        return popup_press(ws, hit, second);
    }
    *out_handled = false;
    return STATUS_OK;
}

static ExecStatus press(Workspace* ws, const InputEvent* ev, uint64_t now_ns, Arena* frame) {
    bool handled = false;
    ExecStatus st = press_overlay(ws, ev, now_ns, frame, &handled);
    if (handled || st != STATUS_OK) {
        return st;
    }
    uint16_t col = u16_from_u32(ev->param_a);
    uint16_t row = u16_from_u32(ev->param_b);
    const HitRegion* hit = hit_map_find(&ws->mouse.hits, col, row);
    if (hit != nullptr && (hit->kind == HIT_TAB || hit->kind == HIT_TAB_CLOSE)) {
        return tab_press(ws, hit);
    }
    ws->mouse.armed_close = 0;
    if (hit != nullptr && hit->kind == HIT_STATUS_DIAG) {
        return diag_press(ws, hit);
    }
    uint32_t tree_index = 0;
    if (tree_view_row_at(ws, col, row, &tree_index)) {
        st = leave_insert_for_other_view(ws, ws->focus);
        if (st != STATUS_OK) {
            return st;
        }
        return tree_click(ws, frame, tree_index);
    }
    SplitId split = SPLIT_NULL;
    if (vertical_border_at(ws, col, row, &split)) {
        ws->mouse.drag = DRAG_BORDER;
        ws->mouse.drag_split = split.raw;
        ws->mouse.border_vertical = true;
        return STATUS_OK;
    }
    ViewId view = view_at(ws, col, row);
    if (view_id_is_null(view)) {
        return STATUS_OK;
    }
    if (is_status_row(ws_view_const(ws, view), row)) {
        if (horizontal_edge_at(ws, col, row, &split)) {
            ws->mouse.drag = DRAG_BORDER;
            ws->mouse.drag_split = split.raw;
            ws->mouse.border_vertical = false;
        }
        return focus_view(ws, view);
    }
    return text_press(ws, ev, view, now_ns);
}

typedef struct {
    uint64_t line_idx;
    uint64_t line_start;
    uint64_t row;
} AnchorPos;

static ExecStatus anchor_pos(const LayoutEnv* env, const ScrollAnchor* anchor, AnchorPos* out) {
    ExecStatus st = buffer_byte_to_line(
        env->buf, min_u64(anchor->top_line_byte, buffer_total_bytes(env->buf)), &out->line_idx,
        &out->line_start
    );
    out->row = env->cfg.wrap ? anchor->top_visual_row : 0U;
    return st;
}

static ExecStatus scroll_anchor_down(
    const LayoutEnv* env,
    ScrollAnchor* anchor,
    uint64_t rows
) {
    AnchorPos pos = { 0 };
    ExecStatus st = anchor_pos(env, anchor, &pos);
    uint64_t line_count = buffer_line_count(env->buf);
    while (st == STATUS_OK && rows > 0) {
        uint64_t in_line = env->cfg.wrap ? layout_count_visual_rows(env, pos.line_start) : 1U;
        uint64_t room = in_line > pos.row ? in_line - pos.row - 1U : 0U;
        if (rows <= room) {
            pos.row += rows;
            break;
        }
        if (pos.line_idx + 1U >= line_count) {
            pos.row = in_line - 1U;
            break;
        }
        rows -= room + 1U;
        pos.line_idx += 1U;
        pos.row = 0;
        st = buffer_line_start(env->buf, pos.line_idx, &pos.line_start);
    }
    anchor->top_line_byte = pos.line_start;
    anchor->top_visual_row = env->cfg.wrap ? pos.row : 0U;
    return st;
}

static ExecStatus scroll_anchor_up(const LayoutEnv* env, ScrollAnchor* anchor, uint64_t rows) {
    AnchorPos pos = { 0 };
    ExecStatus st = anchor_pos(env, anchor, &pos);
    while (st == STATUS_OK && rows > 0) {
        if (pos.row >= rows) {
            pos.row -= rows;
            break;
        }
        if (pos.line_idx == 0) {
            pos.row = 0;
            break;
        }
        rows -= pos.row + 1U;
        pos.line_idx -= 1U;
        st = buffer_line_start(env->buf, pos.line_idx, &pos.line_start);
        if (st == STATUS_OK) {
            uint64_t in_line = env->cfg.wrap ? layout_count_visual_rows(env, pos.line_start) : 1U;
            pos.row = in_line - 1U;
        }
    }
    anchor->top_line_byte = pos.line_start;
    anchor->top_visual_row = env->cfg.wrap ? pos.row : 0U;
    return st;
}

static bool anchor_before(const ScrollAnchor* a, const ScrollAnchor* b) {
    return a->top_line_byte < b->top_line_byte
        || (a->top_line_byte == b->top_line_byte && a->top_visual_row < b->top_visual_row);
}

static ExecStatus cursor_byte_of(const EditCtx* ed, Arena* frame, uint64_t* out) {
    Selection primary = sel_set_primary(&ed->view->sel);
    if (ed->ws->mode == MODE_INSERT && view_id_eq(ed->view_id, ed->ws->focus)) {
        *out = min_u64(primary.head, buffer_total_bytes(ed->buf));
        return STATUS_OK;
    }
    CursorCell cell = { 0 };
    ExecStatus st = sel_cursor_cell(ed->buf, frame, primary, &cell);
    *out = cell.start;
    return st;
}

static ExecStatus keep_cursor_in_view(EditCtx* ed, Arena* frame) {
    ViewRect rect = editor_view_rect(ed);
    LayoutEnv env = editor_layout_env(ed);
    uint64_t cursor = 0;
    ExecStatus st = cursor_byte_of(ed, frame, &cursor);
    if (st != STATUS_OK) {
        return st;
    }
    ScrollAnchor probe = ed->view->anchor;
    st = layout_ensure_cursor_visible(&env, rect.h, &probe, cursor);
    if (st != STATUS_OK) {
        return st;
    }
    const ScrollAnchor* anchor = &ed->view->anchor;
    if (probe.top_line_byte == anchor->top_line_byte
        && probe.top_visual_row == anchor->top_visual_row) {
        return STATUS_OK;
    }
    bool above = anchor_before(&probe, anchor);
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    st = buffer_byte_to_line(ed->buf, cursor, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    VisualPos at = layout_byte_to_visual(&env, line_start, cursor);
    uint16_t gutter = layout_gutter_width(ed->buf, &env.cfg, rect.w);
    uint64_t horiz = env.cfg.wrap ? 0U : anchor->horiz_col;
    uint64_t rel = at.col > horiz ? at.col - horiz : 0U;
    uint32_t text_cols = (uint32_t)rect.w - gutter;
    rel = min_u64(rel, text_cols > 0 ? text_cols - 1U : 0U);
    uint16_t x = u16_from_u32((uint32_t)rect.x + gutter + (uint32_t)rel);
    uint16_t y = above ? rect.y : u16_from_u32((uint32_t)rect.y + rect.h - 1U);
    uint64_t byte = 0;
    st = layout_hit_test(&env, rect, anchor, x, y, &byte);
    return st == STATUS_OK ? set_cursor(ed, sel_point(byte), false, true) : st;
}

static ExecStatus scroll_view(Workspace* ws, ViewId id, int32_t rows, Arena* frame) {
    EditCtx ed = ctx_for(ws, id);
    if (rows == 0 || ws_view_text_rect(ed.view).h == 0) {
        return STATUS_OK;
    }
    LayoutEnv env = editor_layout_env(&ed);
    ScrollAnchor next = ed.view->anchor;
    ExecStatus st = rows > 0 ? scroll_anchor_down(&env, &next, (uint64_t)rows)
                             : scroll_anchor_up(&env, &next, (uint64_t)-(int64_t)rows);
    if (st != STATUS_OK) {
        return st;
    }
    ed.view->anchor = next;
    return keep_cursor_in_view(&ed, frame);
}

static ExecStatus wheel(Workspace* ws, const InputEvent* ev, Arena* frame) {
    uint16_t col = u16_from_u32(ev->param_a);
    uint16_t row = u16_from_u32(ev->param_b);
    bool down = ev->mouse_action == MOUSE_WHEEL_DOWN;
    int32_t rows = down ? (int32_t)MOUSE_WHEEL_ROWS : -(int32_t)MOUSE_WHEEL_ROWS;
    if (ws->mode == MODE_PICKER) {
        const HitRegion* hit = hit_map_find(&ws->mouse.hits, col, row);
        if (hit != nullptr && hit->kind == HIT_PICKER_ITEM) {
            picker_wheel(ws, down);
        }
        return STATUS_OK;
    }
    if (ws->mode == MODE_COMMAND) {
        return STATUS_OK;
    }
    if (ws->tree_cols > 0 && col < ws->tree_cols) {
        tree_scroll_rows(ws, rows);
        return STATUS_OK;
    }
    ViewId id = view_at(ws, col, row);
    return view_id_is_null(id) ? STATUS_OK : scroll_view(ws, id, rows, frame);
}

[[nodiscard]] ExecStatus mouse_handle(
    Workspace* ws,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame
) {
    assert(ws != nullptr);
    assert(ev != nullptr);
    assert(ev->kind == INPUT_EVENT_MOUSE);
    if (!ws->options.ui.mouse || ev->param_a >= ws->cols || ev->param_b >= ws->rows) {
        return STATUS_OK;
    }
    uint16_t col = u16_from_u32(ev->param_a);
    uint16_t row = u16_from_u32(ev->param_b);
    switch (ev->mouse_action) {
    case MOUSE_PRESS:
        ws->mouse.drag = DRAG_NONE;
        if (ev->mouse_button != MOUSE_BUTTON_LEFT) {
            return STATUS_OK;
        }
        return press(ws, ev, now_ns, frame);
    case MOUSE_DRAG:
        if (ev->mouse_button != MOUSE_BUTTON_LEFT) {
            return STATUS_OK;
        }
        if (ws->mouse.drag == DRAG_TEXT) {
            return text_drag(ws, ev, frame);
        }
        if (ws->mouse.drag == DRAG_BORDER) {
            border_drag(ws, col, row);
        }
        return STATUS_OK;
    case MOUSE_RELEASE:
        ws->mouse.drag = DRAG_NONE;
        return STATUS_OK;
    case MOUSE_WHEEL_UP:
    case MOUSE_WHEEL_DOWN:
        return wheel(ws, ev, frame);
    case MOUSE_MOVE:
    case MOUSE_WHEEL_LEFT:
    case MOUSE_WHEEL_RIGHT:
        return STATUS_OK;
    }
    return STATUS_OK;
}
