#include "editor/render.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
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

CursorShape render_cursor_shape(const Editor* ed) {
    assert(ed != nullptr);
    switch (ed->mode) {
    case MODE_NORMAL:
    case MODE_SELECT:
        return CURSOR_BLOCK_STEADY;
    case MODE_INSERT:
        return CURSOR_BAR_STEADY;
    }
    return CURSOR_BLOCK_STEADY;
}

static ExecStatus primary_cursor_byte(const Editor* ed, Arena* frame, uint64_t* out) {
    Selection primary = sel_set_primary(&ed->sel);
    if (ed->mode == MODE_INSERT) {
        *out = min_u64(primary.head, buffer_total_bytes(&ed->buf));
        return STATUS_OK;
    }
    CursorCell cell = { 0 };
    ExecStatus st = sel_cursor_cell(&ed->buf, frame, primary, &cell);
    *out = cell.start;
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

static ExecStatus visible_byte_bounds(const Editor* ed, uint64_t* out_top, uint64_t* out_bound) {
    uint64_t total = buffer_total_bytes(&ed->buf);
    uint64_t line = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(
        &ed->buf, min_u64(ed->anchor.top_line_byte, total), &line, &line_start
    );
    if (st != STATUS_OK) {
        return st;
    }
    *out_top = line_start;
    uint64_t end_line = line + editor_view_rows(ed);
    if (end_line >= buffer_line_count(&ed->buf)) {
        *out_bound = total;
        return STATUS_OK;
    }
    return buffer_line_start(&ed->buf, end_line, out_bound);
}

static ExecStatus build_spans(Editor* ed, Arena* frame, SpanList* list) {
    uint64_t top = 0;
    uint64_t bound = 0;
    ExecStatus st = visible_byte_bounds(ed, &top, &bound);
    if (st != STATUS_OK) {
        return st;
    }
    const Selection* items = sel_set_items(&ed->sel);
    uint64_t total = sel_set_count(&ed->sel);
    uint64_t first = first_overlapping(&ed->sel, top);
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
    const Theme* theme = &ed->theme;
    for (uint64_t i = first; i < last; i += 1U) {
        bool primary = i == ed->sel.primary;
        Selection sel = items[i];
        CursorCell cell = { 0 };
        st = sel_cursor_cell(&ed->buf, frame, sel, &cell);
        if (st != STATUS_OK) {
            return st;
        }
        CellColor sel_fg = primary ? theme->selection_fg : theme->secondary_selection_fg;
        CellColor sel_bg = primary ? theme->selection_bg : theme->secondary_selection_bg;
        CellColor cur_fg = primary ? theme->cursor_fg : theme->secondary_cursor_fg;
        CellColor cur_bg = primary ? theme->cursor_bg : theme->secondary_cursor_bg;
        if (primary && ed->mode == MODE_INSERT) {
            span_emit(list, sel_start(sel), sel_end(sel), sel_fg, sel_bg);
            continue;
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

static void status_append_path(StatusLine* line, const Editor* ed) {
    ByteSlice path = slice_from_parts(ed->buf.file_path.data, ed->buf.file_path.len);
    uint64_t budget = max_u64((uint64_t)ed->cols / 3U, STATUS_PATH_MIN);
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
    }
    return "???";
}

static void status_append_pending(StatusLine* line, const Editor* ed) {
    if (ed->count > 0) {
        status_append_u64(line, ed->count);
    }
    if (ed->reg_char != 0) {
        status_append_cstr(line, "\"");
        status_append(line, slice_from_parts(&ed->reg_char, 1));
    }
    status_append(line, slice_from_parts(ed->pending_keys, ed->pending_len));
}

static ExecStatus build_status(
    const Editor* ed,
    uint64_t cursor_byte,
    StatusLine* line
) {
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(&ed->buf, cursor_byte, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    Scan scan = { 0 };
    scan_init(&scan, &ed->buf);
    uint64_t col = scan_column_of(&scan, ed->cfg.tabstop, ed->cfg.width_mode, line_start,
                                  cursor_byte);
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    status_append_cstr(line, " ");
    status_append_cstr(line, mode_label(ed->mode));
    status_append_cstr(line, " ");
    if (ed->buf.file_path.len == 0) {
        status_append_cstr(line, "[No Name]");
    } else {
        status_append_path(line, ed);
    }
    if (editor_is_dirty(ed)) {
        status_append_cstr(line, " [+]");
    }
    status_append_cstr(line, " | ");
    status_append_u64(line, line_idx + 1U);
    status_append_cstr(line, ":");
    status_append_u64(line, col + 1U);
    status_append_cstr(line, " | ");
    status_append_u64(line, sel_set_count(&ed->sel));
    status_append_cstr(line, sel_set_count(&ed->sel) == 1 ? " sel" : " sels");
    if (ed->count > 0 || ed->reg_char != 0 || ed->pending != PENDING_NONE) {
        status_append_cstr(line, " | ");
        status_append_pending(line, ed);
    }
    if (!ed->cfg.wrap) {
        status_append_cstr(line, " | nowrap");
    }
    if (ed->message_len > 0) {
        status_append_cstr(line, " | ");
        status_append(line, slice_from_parts(ed->message, ed->message_len));
    }
    return STATUS_OK;
}

static ExecStatus draw_status_row(const Editor* ed, CellGrid* grid, ByteSlice text) {
    uint16_t row = u16_from_u32((uint32_t)ed->rows - 1U);
    ByteSlice space = slice_from_cstr(" ");
    for (uint16_t col = 0; col < ed->cols; col += 1U) {
        ExecStatus st = cell_grid_put(
            grid, row, col, space, 1, color_default(), color_default(), CELL_ATTR_REVERSE
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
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
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, ed->cfg.width_mode);
        if (width == 0) {
            continue;
        }
        width = min_u32(width, 2U);
        if (col + width > ed->cols) {
            break;
        }
        ExecStatus st = cell_grid_put(
            grid,
            row,
            u16_from_u64(col),
            cluster,
            u8_from_u32(width),
            color_default(),
            color_default(),
            CELL_ATTR_REVERSE
        );
        if (st != STATUS_OK) {
            return st;
        }
        col += width;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus render_editor(
    Editor* ed,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    assert(ed != nullptr);
    assert(grid != nullptr);
    assert(out_cursor != nullptr);
    assert(grid->rows == ed->rows && grid->cols == ed->cols);
    *out_cursor = (RenderCursor){ 0 };
    if (ed->rows == 0 || ed->cols == 0) {
        return STATUS_OK;
    }
    uint64_t cursor_byte = 0;
    ExecStatus st = primary_cursor_byte(ed, frame, &cursor_byte);
    if (st != STATUS_OK) {
        return st;
    }
    if (editor_view_rows(ed) > 0) {
        LayoutEnv env = editor_layout_env(ed);
        st = layout_ensure_cursor_visible(&env, editor_view_rows(ed), &ed->anchor, cursor_byte);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList list = { 0 };
        st = build_spans(ed, frame, &list);
        if (st != STATUS_OK) {
            return st;
        }
        st = layout_render_buffer_view_styled(
            &env, grid, editor_view_rect(ed), &ed->anchor, cursor_byte, list.spans, list.count,
            out_cursor
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    StatusLine line = { 0 };
    st = build_status(ed, cursor_byte, &line);
    if (st != STATUS_OK) {
        return st;
    }
    return draw_status_row(ed, grid, slice_from_parts(line.data, line.len));
}
