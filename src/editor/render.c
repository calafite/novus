#include "editor/render.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/workspace.h"
#include "selection/cursor.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t STATUS_LINE_CAP = 1024;
constexpr uint64_t STATUS_PATH_MIN = 12;
constexpr uint64_t SPANS_PER_SELECTION = 3;

typedef struct {
    uint8_t data[STATUS_LINE_CAP];
    uint32_t len;
} StatusLine;

CursorShape render_cursor_shape(const Workspace* ws) {
    assert(ws != nullptr);
    switch (ws->mode) {
    case MODE_NORMAL:
    case MODE_SELECT:
        return CURSOR_BLOCK_STEADY;
    case MODE_INSERT:
    case MODE_COMMAND:
        return CURSOR_BAR_STEADY;
    }
    return CURSOR_BLOCK_STEADY;
}

static bool is_focused(const EditCtx* ed) {
    return view_id_eq(ed->view_id, ed->ws->focus);
}

static ExecStatus resolve_primary_cursor(
    const EditCtx* ed,
    Arena* frame,
    uint64_t* out_byte,
    CursorCell* out_cell,
    bool* out_has_cell
) {
    Selection primary = sel_set_primary(&ed->view->sel);
    if (ed->ws->mode == MODE_INSERT && is_focused(ed)) {
        *out_byte = min_u64(primary.head, buffer_total_bytes(ed->buf));
        *out_has_cell = false;
        return STATUS_OK;
    }
    ExecStatus st = sel_cursor_cell(ed->buf, frame, primary, out_cell);
    *out_byte = out_cell->start;
    *out_has_cell = true;
    return st;
}

typedef struct {
    LayoutSpan* spans;
    uint64_t count;
    uint64_t last_end;
} SpanList;

static void span_emit(SpanList* list, uint64_t start, uint64_t end, CellColor fg, CellColor bg) {
    bool was_empty = start == end;
    uint64_t clipped = max_u64(start, list->last_end);
    if (was_empty ? clipped != start : clipped >= end) {
        return;
    }
    list->spans[list->count] = (LayoutSpan){
        .start = clipped,
        .end = end,
        .fg = fg,
        .bg = bg,
        .attrs = 0,
    };
    list->count += 1U;
    list->last_end = end;
}

static uint64_t first_overlapping(const SelectionSet* set, uint64_t top) {
    const Selection* items = sel_set_items(set);
    uint64_t lo = 0;
    uint64_t hi = sel_set_count(set);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (sel_end(items[mid]) < top) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static ExecStatus visible_byte_bounds(const EditCtx* ed, uint64_t* out_top, uint64_t* out_bound) {
    uint64_t total = buffer_total_bytes(ed->buf);
    uint64_t line = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(
        ed->buf, min_u64(ed->view->anchor.top_line_byte, total), &line, &line_start
    );
    if (st != STATUS_OK) {
        return st;
    }
    *out_top = line_start;
    uint64_t end_line = line + editor_view_rows(ed);
    if (end_line >= buffer_line_count(ed->buf)) {
        *out_bound = total;
        return STATUS_OK;
    }
    return buffer_line_start(ed->buf, end_line, out_bound);
}

static ExecStatus build_spans(
    EditCtx* ed,
    Arena* frame,
    const CursorCell* primary_cell,
    SpanList* list
) {
    uint64_t top = 0;
    uint64_t bound = 0;
    ExecStatus st = visible_byte_bounds(ed, &top, &bound);
    if (st != STATUS_OK) {
        return st;
    }
    const Selection* items = sel_set_items(&ed->view->sel);
    uint64_t total = sel_set_count(&ed->view->sel);
    uint64_t first = first_overlapping(&ed->view->sel, top);
    uint64_t last = first;
    while (last < total && sel_start(items[last]) <= bound) {
        last += 1U;
    }
    void* raw = nullptr;
    st = arena_alloc(frame, (last - first) * SPANS_PER_SELECTION * (uint64_t)sizeof(LayoutSpan), 8,
                     &raw);
    if (st != STATUS_OK) {
        return st;
    }
    *list = (SpanList){ .spans = raw };
    const Theme* theme = &ed->ws->theme;
    for (uint64_t i = first; i < last; i += 1U) {
        bool primary = is_focused(ed) && i == ed->view->sel.primary;
        Selection sel = items[i];
        CellColor sel_fg = primary ? theme->selection_fg : theme->secondary_selection_fg;
        CellColor sel_bg = primary ? theme->selection_bg : theme->secondary_selection_bg;
        CellColor cur_fg = primary ? theme->cursor_fg : theme->secondary_cursor_fg;
        CellColor cur_bg = primary ? theme->cursor_bg : theme->secondary_cursor_bg;
        if (primary && ed->ws->mode == MODE_INSERT) {
            span_emit(list, sel_start(sel), sel_end(sel), sel_fg, sel_bg);
            continue;
        }
        CursorCell cell = { 0 };
        if (i == ed->view->sel.primary && primary_cell != nullptr) {
            cell = *primary_cell;
        } else {
            st = sel_cursor_cell(ed->buf, frame, sel, &cell);
            if (st != STATUS_OK) {
                return st;
            }
        }
        if (cell.start > sel_start(sel)) {
            span_emit(list, sel_start(sel), cell.start, sel_fg, sel_bg);
        }
        span_emit(list, cell.start, cell.end, cur_fg, cur_bg);
        if (sel_end(sel) > cell.end) {
            span_emit(list, cell.end, sel_end(sel), sel_fg, sel_bg);
        }
    }
    return STATUS_OK;
}

static void status_append(StatusLine* line, ByteSlice text) {
    uint64_t room = (uint64_t)STATUS_LINE_CAP - line->len;
    uint64_t take = min_u64(text.len, room);
    core_memcpy(line->data + line->len, text.ptr, take);
    line->len += u32_from_u64(take);
}

static void status_append_cstr(StatusLine* line, const char* text) {
    status_append(line, slice_from_cstr(text));
}

static void status_append_u64(StatusLine* line, uint64_t value) {
    uint8_t digits[20];
    uint32_t count = 0;
    do {
        digits[count] = u8_from_u64('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0);
    for (uint32_t i = count; i > 0; i -= 1U) {
        status_append(line, slice_from_parts(&digits[i - 1U], 1));
    }
}

static void status_append_path(StatusLine* line, const EditCtx* ed) {
    ByteSlice path = slice_from_parts(ed->buf->file_path.data, ed->buf->file_path.len);
    uint64_t budget = max_u64((uint64_t)ed->view->rect.w / 3U, STATUS_PATH_MIN);
    if (path.len <= budget) {
        status_append(line, path);
        return;
    }
    uint64_t skip = path.len - budget;
    while (skip < path.len && (path.ptr[skip] & 0xC0U) == 0x80U) {
        skip += 1U;
    }
    status_append_cstr(line, "...");
    status_append(line, slice_drop(path, skip));
}

static const char* mode_label(EditorMode mode) {
    switch (mode) {
    case MODE_NORMAL:
        return "NOR";
    case MODE_SELECT:
        return "SEL";
    case MODE_INSERT:
        return "INS";
    case MODE_COMMAND:
        return "CMD";
    }
    return "???";
}

static void status_append_pending(StatusLine* line, const EditCtx* ed) {
    if (ed->ws->count > 0) {
        status_append_u64(line, ed->ws->count);
    }
    if (ed->ws->reg_char != 0) {
        status_append_cstr(line, "\"");
        status_append(line, slice_from_parts(&ed->ws->reg_char, 1));
    }
    status_append(line, slice_from_parts(ed->ws->pending_keys, ed->ws->pending_len));
}

static ExecStatus build_status(const EditCtx* ed, uint64_t cursor_byte, StatusLine* line) {
    bool focused = is_focused(ed);
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(ed->buf, cursor_byte, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    uint64_t col = scan_column_of(
        &scan, ed->view->cfg.tabstop, ed->view->cfg.width_mode, line_start, cursor_byte
    );
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    status_append_cstr(line, " ");
    if (focused) {
        status_append_cstr(line, mode_label(ed->ws->mode));
        status_append_cstr(line, " ");
    }
    if (ed->buf->file_path.len == 0) {
        status_append_cstr(line, "[No Name]");
    } else {
        status_append_path(line, ed);
    }
    if (ws_buffer_dirty(ed->ws, ed->view->buffer)) {
        status_append_cstr(line, " [+]");
    }
    status_append_cstr(line, " | ");
    status_append_u64(line, line_idx + 1U);
    status_append_cstr(line, ":");
    status_append_u64(line, col + 1U);
    status_append_cstr(line, " | ");
    uint64_t sel_count = sel_set_count(&ed->view->sel);
    status_append_u64(line, sel_count);
    status_append_cstr(line, sel_count == 1 ? " sel" : " sels");
    if (!focused) {
        return STATUS_OK;
    }
    if (ed->ws->count > 0 || ed->ws->reg_char != 0 || ed->ws->pending != PENDING_NONE) {
        status_append_cstr(line, " | ");
        status_append_pending(line, ed);
    }
    if (!ed->view->cfg.wrap) {
        status_append_cstr(line, " | nowrap");
    }
    if (ed->ws->message_len > 0) {
        status_append_cstr(line, " | ");
        status_append(line, slice_from_parts(ed->ws->message, ed->ws->message_len));
    }
    return STATUS_OK;
}

static ExecStatus draw_status_row(const EditCtx* ed, CellGrid* grid, ByteSlice text) {
    bool focused = is_focused(ed);
    const Theme* theme = &ed->ws->theme;
    CellColor fg = focused ? theme->status_focused_fg : theme->status_unfocused_fg;
    CellColor bg = focused ? theme->status_focused_bg : theme->status_unfocused_bg;
    uint8_t attrs = focused ? theme->status_focused_attrs : theme->status_unfocused_attrs;
    ViewRect rect = ed->view->rect;
    uint16_t row = u16_from_u32((uint32_t)rect.y + rect.h - 1U);
    uint64_t col = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        off = next;
        if (token_is_control(tok)) {
            cluster = slice_from_cstr("?");
        }
        uint32_t width =
            token_is_control(tok) ? 1U : grapheme_width(cluster, ed->view->cfg.width_mode);
        if (width == 0) {
            continue;
        }
        width = min_u32(width, 2U);
        if (col + width > rect.w) {
            break;
        }
        ExecStatus st = cell_grid_put(
            grid,
            row,
            u16_from_u64((uint64_t)rect.x + col),
            cluster,
            u8_from_u32(width),
            fg,
            bg,
            attrs
        );
        if (st != STATUS_OK) {
            return st;
        }
        col += width;
    }
    ByteSlice space = slice_from_cstr(" ");
    for (uint32_t c = u32_from_u64(col); c < rect.w; c += 1U) {
        ExecStatus st =
            cell_grid_put(grid, row, u16_from_u32((uint32_t)rect.x + c), space, 1, fg, bg, attrs);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus render_view(
    Workspace* ws,
    ViewId id,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    View* view = ws_view(ws, id);
    if (!ws_view_visible(view)) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_buffer(ws, view->buffer);
    EditCtx ed = { .ws = ws, .view_id = id, .view = view, .slot = slot, .buf = &slot->buf };
    uint64_t cursor_byte = 0;
    CursorCell primary_cell = { 0 };
    bool have_primary_cell = false;
    ExecStatus st =
        resolve_primary_cursor(&ed, frame, &cursor_byte, &primary_cell, &have_primary_cell);
    if (st != STATUS_OK) {
        return st;
    }
    uint16_t text_rows = editor_view_rows(&ed);
    if (text_rows > 0) {
        LayoutEnv env = editor_layout_env(&ed);
        st = layout_ensure_cursor_visible(&env, text_rows, &view->anchor, cursor_byte);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList list = { 0 };
        st = build_spans(&ed, frame, have_primary_cell ? &primary_cell : nullptr, &list);
        if (st != STATUS_OK) {
            return st;
        }
        RenderCursor cursor = { 0 };
        st = layout_render_buffer_view_styled(
            &env, grid, editor_view_rect(&ed), &view->anchor, cursor_byte, list.spans, list.count,
            &cursor
        );
        if (st != STATUS_OK) {
            return st;
        }
        if (is_focused(&ed)) {
            *out_cursor = cursor;
        }
    }
    StatusLine line = { 0 };
    st = build_status(&ed, cursor_byte, &line);
    if (st != STATUS_OK) {
        return st;
    }
    return draw_status_row(&ed, grid, slice_from_parts(line.data, line.len));
}

static ExecStatus render_borders(const Workspace* ws, CellGrid* grid) {
    const Theme* theme = &ws->theme;
    CellColor border_bg = color_is_default(theme->border_bg) ? theme->bg : theme->border_bg;
    ByteSlice bar = slice_from_cstr("\xE2\x94\x82");
    for (uint32_t i = 1; i < ws->splits.bump_end; i += 1U) {
        if (!slab_is_live(&ws->splits, i)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(ws, (SplitId){ .raw = i });
        if (node->kind != SPLIT_VERTICAL || !node->has_border) {
            continue;
        }
        for (uint32_t row = 0; row < node->rect.h; row += 1U) {
            ExecStatus st = cell_grid_put(
                grid,
                u16_from_u32((uint32_t)node->rect.y + row),
                node->border_x,
                bar,
                1,
                theme->border_fg,
                border_bg,
                0
            );
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static uint64_t prompt_visual_cols(ByteSlice text, WidthMode width_mode) {
    uint64_t col = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        off = next;
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, width_mode);
        if (width == 0) {
            continue;
        }
        col += min_u32(width, 2U);
    }
    return col;
}

static ExecStatus render_command_bar(
    const Workspace* ws,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    uint16_t row = u16_from_u32((uint32_t)ws->rows - 1U);
    const Theme* theme = &ws->theme;
    CellColor fg = color_is_default(theme->command_fg) ? theme->fg : theme->command_fg;
    CellColor bg = color_is_default(theme->command_bg) ? theme->bg : theme->command_bg;
    ByteSlice space = slice_from_cstr(" ");
    for (uint16_t c = 0; c < ws->cols; c += 1U) {
        ExecStatus st = cell_grid_put(grid, row, c, space, 1, fg, bg, 0);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ExecStatus st = cell_grid_put(grid, row, 0, slice_from_cstr(":"), 1, fg, bg, 0);
    if (st != STATUS_OK) {
        return st;
    }
    if (ws->cols <= 1U) {
        *out_cursor = (RenderCursor){ .row = row, .col = 0, .visible = true };
        return STATUS_OK;
    }

    WidthMode width_mode = ws->options.layout.width_mode;
    ByteSlice full = slice_from_parts(ws->prompt.text.data, ws->prompt.text.len);
    uint64_t cur_bytes = min_u64(ws->prompt.cursor, full.len);
    uint64_t cursor_vis = prompt_visual_cols(slice_take(full, cur_bytes), width_mode);
    uint64_t text_avail = (uint64_t)ws->cols - 1U;
    uint64_t scroll_col = cursor_vis >= text_avail ? cursor_vis + 1U - text_avail : 0U;

    uint64_t vcol = 0;
    uint64_t off = 0;
    while (off < full.len) {
        uint64_t next = grapheme_next_break(full, off);
        ByteSlice cluster = slice_sub(full, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        off = next;
        if (token_is_control(tok)) {
            cluster = slice_from_cstr("?");
        }
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, width_mode);
        if (width == 0) {
            continue;
        }
        width = min_u32(width, 2U);
        if (vcol + width <= scroll_col) {
            vcol += width;
            continue;
        }
        if (vcol < scroll_col) {
            st = cell_grid_put(grid, row, 1, space, 1, fg, bg, 0);
            if (st != STATUS_OK) {
                return st;
            }
            vcol += width;
            continue;
        }
        uint64_t screen_col = 1U + (vcol - scroll_col);
        if (screen_col >= ws->cols) {
            break;
        }
        if (screen_col + width > ws->cols) {
            st = cell_grid_put(grid, row, u16_from_u64(screen_col), space, 1, fg, bg, 0);
            if (st != STATUS_OK) {
                return st;
            }
            break;
        }
        st = cell_grid_put(
            grid,
            row,
            u16_from_u64(screen_col),
            cluster,
            u8_from_u32(width),
            fg,
            bg,
            0
        );
        if (st != STATUS_OK) {
            return st;
        }
        vcol += width;
    }

    uint16_t prompt_col = u16_from_u64(min_u64(1U + (cursor_vis - scroll_col), text_avail));
    *out_cursor = (RenderCursor){ .row = row, .col = prompt_col, .visible = true };
    return STATUS_OK;
}

[[nodiscard]] ExecStatus render_workspace(
    Workspace* ws,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    assert(ws != nullptr);
    assert(grid != nullptr);
    assert(out_cursor != nullptr);
    assert(grid->rows == ws->rows && grid->cols == ws->cols);
    *out_cursor = (RenderCursor){ 0 };
    cell_grid_clear(grid);
    if (ws->rows == 0 || ws->cols == 0) {
        return STATUS_OK;
    }
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        ExecStatus st = render_view(ws, id, grid, frame, out_cursor);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ExecStatus st = render_borders(ws, grid);
    if (st != STATUS_OK) {
        return st;
    }
    if (ws->mode == MODE_COMMAND) {
        return render_command_bar(ws, grid, out_cursor);
    }
    return STATUS_OK;
}
