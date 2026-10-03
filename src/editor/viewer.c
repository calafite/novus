#include "editor/viewer.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t VIEWER_MMAP_THRESHOLD = 256ULL * 1024ULL;
constexpr uint64_t GRAPHEME_WINDOW = 256;
constexpr uint32_t STATUS_LINE_CAP = 1024;
constexpr uint64_t STATUS_PATH_MIN = 12;
constexpr uint32_t MAX_SCALAR = 0x10FFFFU;

typedef struct {
    ByteSlice bytes;
    uint64_t base;
} Window;

typedef struct {
    uint8_t data[STATUS_LINE_CAP];
    uint32_t len;
} StatusLine;

static void set_message(Viewer* v, const char* text) {
    ByteSlice src = slice_from_cstr(text);
    uint64_t len = min_u64(src.len, (uint64_t)VIEWER_MESSAGE_CAP);
    core_memcpy(v->message, src.ptr, len);
    v->message_len = u16_from_u64(len);
}

static uint16_t view_rows(const Viewer* v) {
    return v->rows > 0 ? (uint16_t)(v->rows - 1U) : 0U;
}

static ViewRect view_rect(const Viewer* v) {
    return (ViewRect){
        .x = 0,
        .y = 0,
        .w = v->cols > 0 ? v->cols : 1U,
        .h = view_rows(v) > 0 ? view_rows(v) : 1U,
    };
}

static LayoutEnv make_env(Viewer* v) {
    return layout_env_make(&v->cache, &v->buf, &v->cfg, view_rect(v));
}

ExecStatus viewer_open(
    Viewer* v,
    Arena* scratch,
    ByteSlice path,
    uint16_t rows,
    uint16_t cols
) {
    assert(v != nullptr);
    *v = (Viewer){ .rows = rows, .cols = cols };
    ExecStatus st = STATUS_OK;
    if (path.len == 0) {
        st = buffer_init_empty(&v->buf);
    } else {
        st = buffer_open_file(&v->buf, scratch, path, VIEWER_MMAP_THRESHOLD);
    }
    if (st != STATUS_OK) {
        return st;
    }
    layout_cache_init(&v->cache);
    heap_buf_init(&v->undo_steps);
    v->cfg = layout_config_default();
    return STATUS_OK;
}

void viewer_destroy(Viewer* v) {
    assert(v != nullptr);
    heap_buf_destroy(&v->undo_steps);
    layout_cache_destroy(&v->cache);
    buffer_destroy(&v->buf);
}

void viewer_resize(Viewer* v, uint16_t rows, uint16_t cols) {
    assert(v != nullptr);
    v->rows = rows;
    v->cols = cols;
    layout_cache_invalidate_all(&v->cache);
}

void viewer_set_width_mode(Viewer* v, WidthMode mode) {
    assert(v != nullptr);
    v->cfg.width_mode = mode;
    layout_cache_invalidate_all(&v->cache);
}

void viewer_toggle_wrap(Viewer* v) {
    assert(v != nullptr);
    v->cfg.wrap = !v->cfg.wrap;
    v->anchor.top_visual_row = 0;
    v->anchor.horiz_col = 0;
    v->want_col_valid = false;
    layout_cache_invalidate_all(&v->cache);
}

static ExecStatus read_window(const Viewer* v, Arena* frame, Window* out) {
    uint64_t total = buffer_total_bytes(&v->buf);
    uint64_t base = v->cursor > GRAPHEME_WINDOW ? v->cursor - GRAPHEME_WINDOW : 0;
    uint64_t end = min_u64(total, v->cursor + GRAPHEME_WINDOW);
    uint64_t len = end - base;
    void* raw = nullptr;
    if (len > 0) {
        ExecStatus st = arena_alloc(frame, len, 1, &raw);
        if (st != STATUS_OK) {
            return st;
        }
        st = buffer_read(&v->buf, base, len, raw);
        if (st != STATUS_OK) {
            return st;
        }
    }
    out->bytes = slice_from_parts(raw, len);
    out->base = base;
    return STATUS_OK;
}

static ExecStatus move_grapheme(Viewer* v, Arena* frame, bool forward) {
    Window win = { 0 };
    ExecStatus st = read_window(v, frame, &win);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t rel = v->cursor - win.base;
    if (forward) {
        v->cursor = win.base + grapheme_next_break(win.bytes, rel);
    } else {
        v->cursor = win.base + grapheme_prev_break(win.bytes, rel);
    }
    return STATUS_OK;
}

static ExecStatus snap_cursor(Viewer* v, Arena* frame) {
    v->cursor = min_u64(v->cursor, buffer_total_bytes(&v->buf));
    Window win = { 0 };
    ExecStatus st = read_window(v, frame, &win);
    if (st != STATUS_OK) {
        return st;
    }
    v->cursor = win.base + grapheme_snap_boundary_floor(win.bytes, v->cursor - win.base);
    return STATUS_OK;
}

static ExecStatus move_line_edge(Viewer* v, bool to_end) {
    uint64_t line = 0;
    uint64_t start = 0;
    ExecStatus st = buffer_byte_to_line(&v->buf, v->cursor, &line, &start);
    if (st != STATUS_OK) {
        return st;
    }
    if (!to_end) {
        v->cursor = start;
        return STATUS_OK;
    }
    uint64_t line_start = 0;
    uint64_t line_end = 0;
    st = buffer_line_range(&v->buf, line, &line_start, &line_end);
    if (st != STATUS_OK) {
        return st;
    }
    v->cursor = line_end;
    return STATUS_OK;
}

typedef struct {
    uint64_t line;
    uint64_t start;
    uint64_t row;
} VisualSpot;

static ExecStatus locate_cursor(Viewer* v, const LayoutEnv* env, VisualSpot* out) {
    ExecStatus st = buffer_byte_to_line(&v->buf, v->cursor, &out->line, &out->start);
    if (st != STATUS_OK) {
        return st;
    }
    VisualPos pos = layout_byte_to_visual(env, out->start, v->cursor);
    out->row = pos.row;
    if (!v->want_col_valid) {
        v->want_col = pos.col;
        v->want_col_valid = true;
    }
    return STATUS_OK;
}

static ExecStatus move_lines(Viewer* v, bool down) {
    LayoutEnv env = make_env(v);
    VisualSpot spot = { 0 };
    ExecStatus st = locate_cursor(v, &env, &spot);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t line_count = buffer_line_count(&v->buf);
    if (!down && spot.line == 0) {
        v->cursor = 0;
        return STATUS_OK;
    }
    if (down && spot.line + 1U >= line_count) {
        v->cursor = buffer_total_bytes(&v->buf);
        return STATUS_OK;
    }
    uint64_t target = down ? spot.line + 1U : spot.line - 1U;
    uint64_t target_start = 0;
    st = buffer_line_start(&v->buf, target, &target_start);
    if (st != STATUS_OK) {
        return st;
    }
    v->cursor = layout_visual_to_byte(&env, target_start, 0, v->want_col);
    return STATUS_OK;
}

static ExecStatus page_down(Viewer* v, uint64_t count) {
    LayoutEnv env = make_env(v);
    VisualSpot spot = { 0 };
    ExecStatus st = locate_cursor(v, &env, &spot);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t line_count = buffer_line_count(&v->buf);
    uint64_t remaining = count;
    for (;;) {
        uint64_t rows = layout_count_visual_rows(&env, spot.start);
        if (spot.row + remaining < rows) {
            spot.row += remaining;
            break;
        }
        remaining -= rows - spot.row;
        if (spot.line + 1U >= line_count) {
            spot.row = rows - 1U;
            break;
        }
        spot.line += 1U;
        st = buffer_line_start(&v->buf, spot.line, &spot.start);
        if (st != STATUS_OK) {
            return st;
        }
        spot.row = 0;
    }
    v->cursor = layout_visual_to_byte(&env, spot.start, spot.row, v->want_col);
    return STATUS_OK;
}

static ExecStatus page_up(Viewer* v, uint64_t count) {
    LayoutEnv env = make_env(v);
    VisualSpot spot = { 0 };
    ExecStatus st = locate_cursor(v, &env, &spot);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t remaining = count;
    for (;;) {
        if (remaining <= spot.row) {
            spot.row -= remaining;
            break;
        }
        remaining -= spot.row + 1U;
        if (spot.line == 0) {
            spot.row = 0;
            break;
        }
        spot.line -= 1U;
        st = buffer_line_start(&v->buf, spot.line, &spot.start);
        if (st != STATUS_OK) {
            return st;
        }
        spot.row = layout_count_visual_rows(&env, spot.start) - 1U;
    }
    v->cursor = layout_visual_to_byte(&env, spot.start, spot.row, v->want_col);
    return STATUS_OK;
}

static ExecStatus encode_cursor(uint64_t cursor, HeapBuf* blob) {
    SelectionSet set = { 0 };
    sel_set_init(&set);
    ExecStatus st = sel_set_push(&set, sel_point(cursor));
    if (st == STATUS_OK) {
        st = sel_set_encode(&set, blob);
    }
    sel_set_destroy(&set);
    return st;
}

static bool decode_cursor(const HeapBuf* blob, uint64_t* out_cursor) {
    SelectionSet set = { 0 };
    sel_set_init(&set);
    bool ok = sel_set_decode(&set, slice_from_parts(blob->data, blob->len)) == STATUS_OK
        && sel_set_count(&set) > 0;
    if (ok) {
        *out_cursor = sel_set_primary(&set).head;
    }
    sel_set_destroy(&set);
    return ok;
}

static ExecStatus apply_edit(
    Viewer* v,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins,
    uint64_t pre_cursor,
    uint64_t post_cursor
) {
    if (del_len == 0 && ins.len == 0) {
        return STATUS_OK;
    }
    HeapBuf pre = { 0 };
    HeapBuf post = { 0 };
    heap_buf_init(&pre);
    heap_buf_init(&post);
    UndoId id = UNDO_NULL;
    ExecStatus st = encode_cursor(pre_cursor, &pre);
    if (st == STATUS_OK) {
        st = encode_cursor(post_cursor, &post);
    }
    if (st == STATUS_OK) {
        st = buffer_apply_edit(
            &v->buf,
            pos,
            del_len,
            ins,
            slice_from_parts(pre.data, pre.len),
            slice_from_parts(post.data, post.len),
            &id
        );
    }
    heap_buf_destroy(&pre);
    heap_buf_destroy(&post);
    if (st != STATUS_OK) {
        return st;
    }
    const ChangeSet* changes = &undo_tree_get_const(&v->buf.undo, id)->changes;
    layout_cache_on_changes(&v->cache, &v->buf, changes);
    v->anchor.top_line_byte = change_map_pos(changes, v->anchor.top_line_byte, ASSOC_BEFORE);
    v->cursor = post_cursor;
    return STATUS_OK;
}

static ExecStatus insert_bytes(Viewer* v, ByteSlice text) {
    return apply_edit(v, v->cursor, 0, text, v->cursor, v->cursor + text.len);
}

static ExecStatus insert_codepoint(Viewer* v, uint32_t codepoint) {
    if (codepoint < 0x20U || (codepoint >= 0x7FU && codepoint <= 0x9FU)
        || (codepoint >= 0xD800U && codepoint <= 0xDFFFU) || codepoint > MAX_SCALAR) {
        return STATUS_OK;
    }
    uint8_t bytes[4];
    uint8_t len = utf8_encode(codepoint, bytes);
    return insert_bytes(v, slice_from_parts(bytes, len));
}

static ExecStatus delete_grapheme(Viewer* v, Arena* frame, bool forward) {
    uint64_t before = v->cursor;
    ExecStatus st = move_grapheme(v, frame, forward);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t lo = min_u64(before, v->cursor);
    uint64_t hi = max_u64(before, v->cursor);
    v->cursor = before;
    return apply_edit(v, lo, hi - lo, slice_empty(), before, lo);
}

static ExecStatus history_step(Viewer* v, Arena* frame, bool redo) {
    ExecStatus st = redo ? buffer_redo(&v->buf, &v->undo_steps)
                         : buffer_undo(&v->buf, &v->undo_steps);
    if (st == STATUS_ERR_NOT_FOUND) {
        set_message(v, redo ? "nothing to redo" : "nothing to undo");
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    const UndoStep* steps = (const UndoStep*)v->undo_steps.data;
    uint64_t count = v->undo_steps.len / (uint64_t)sizeof(UndoStep);
    v->cursor = undo_steps_map_pos(&v->buf.undo, steps, count, v->cursor, ASSOC_BEFORE);
    if (count > 0) {
        const UndoStep* last = &steps[count - 1U];
        const UndoNode* node = undo_tree_get_const(&v->buf.undo, last->node_id);
        const HeapBuf* sel = last->is_inverse ? &node->pre_sel : &node->post_sel;
        uint64_t restored = 0;
        if (decode_cursor(sel, &restored)) {
            v->cursor = restored;
        }
    }
    v->anchor.top_line_byte =
        undo_steps_map_pos(&v->buf.undo, steps, count, v->anchor.top_line_byte, ASSOC_BEFORE);
    layout_cache_invalidate_all(&v->cache);
    return snap_cursor(v, frame);
}

static void report_save(Viewer* v, ExecStatus st, bool forced) {
    switch (st) {
    case STATUS_OK:
        set_message(v, "saved");
        break;
    case STATUS_ERR_CONFLICT:
        set_message(v, "file changed on disk: Ctrl-S again to overwrite");
        v->save_armed = !forced;
        break;
    case STATUS_ERR_INVALID:
        set_message(v, "save failed: no usable file name");
        break;
    case STATUS_ERR_NOT_FOUND:
        set_message(v, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        set_message(v, "save failed: out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        set_message(v, "save failed: I/O error");
        break;
    }
}

static void save_buffer(Viewer* v, Arena* frame, bool forced) {
    ExecStatus st = buffer_save(&v->buf, frame, slice_empty(), forced);
    report_save(v, st, forced);
}

static void request_quit(Viewer* v, bool was_armed) {
    if (!buffer_is_dirty(&v->buf) || was_armed) {
        v->quit_requested = true;
        return;
    }
    v->quit_armed = true;
    set_message(v, "unsaved changes: Ctrl-Q again to quit");
}

static ExecStatus handle_ctrl_key(
    Viewer* v,
    uint32_t key,
    Arena* frame,
    bool quit_was,
    bool save_was
) {
    switch (key) {
    case 'q':
        request_quit(v, quit_was);
        return STATUS_OK;
    case 's':
        save_buffer(v, frame, save_was);
        return STATUS_OK;
    case 'z':
        return history_step(v, frame, false);
    case 'y':
        return history_step(v, frame, true);
    default:
        return STATUS_OK;
    }
}

static bool is_vertical(KeyCode code) {
    return code == KEY_UP || code == KEY_DOWN || code == KEY_PAGE_UP || code == KEY_PAGE_DOWN;
}

static ExecStatus handle_nav_key(Viewer* v, KeyCode code, Arena* frame) {
    switch (code) {
    case KEY_LEFT:
        return move_grapheme(v, frame, false);
    case KEY_RIGHT:
        return move_grapheme(v, frame, true);
    case KEY_UP:
        return move_lines(v, false);
    case KEY_DOWN:
        return move_lines(v, true);
    case KEY_HOME:
        return move_line_edge(v, false);
    case KEY_END:
        return move_line_edge(v, true);
    case KEY_PAGE_UP:
        return page_up(v, max_u64(view_rows(v), 1U));
    case KEY_PAGE_DOWN:
        return page_down(v, max_u64(view_rows(v), 1U));
    case KEY_CODEPOINT:
    case KEY_ESC:
    case KEY_ENTER:
    case KEY_TAB:
    case KEY_BACKSPACE:
    case KEY_DELETE:
    case KEY_INSERT:
    case KEY_F1:
    case KEY_F2:
    case KEY_F3:
    case KEY_F4:
    case KEY_F5:
    case KEY_F6:
    case KEY_F7:
    case KEY_F8:
    case KEY_F9:
    case KEY_F10:
    case KEY_F11:
    case KEY_F12:
        return STATUS_OK;
    }
    return STATUS_OK;
}

static ExecStatus handle_key(Viewer* v, const InputEvent* ev, Arena* frame) {
    bool quit_was = v->quit_armed;
    bool save_was = v->save_armed;
    v->quit_armed = false;
    v->save_armed = false;
    v->message_len = 0;
    if (!is_vertical(ev->code)) {
        v->want_col_valid = false;
    }

    constexpr uint8_t BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    switch (ev->code) {
    case KEY_CODEPOINT:
        if ((ev->mods & KEY_MOD_CTRL) != 0) {
            return handle_ctrl_key(v, ev->codepoint, frame, quit_was, save_was);
        }
        if ((ev->mods & BLOCKING_MODS) != 0) {
            return STATUS_OK;
        }
        return insert_codepoint(v, ev->codepoint);
    case KEY_ENTER:
        return insert_bytes(v, slice_from_cstr("\n"));
    case KEY_TAB:
        return insert_bytes(v, slice_from_cstr("\t"));
    case KEY_BACKSPACE:
        return delete_grapheme(v, frame, false);
    case KEY_DELETE:
        return delete_grapheme(v, frame, true);
    case KEY_F2:
        viewer_toggle_wrap(v);
        return STATUS_OK;
    case KEY_ESC:
    case KEY_INSERT:
    case KEY_UP:
    case KEY_DOWN:
    case KEY_LEFT:
    case KEY_RIGHT:
    case KEY_HOME:
    case KEY_END:
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN:
    case KEY_F1:
    case KEY_F3:
    case KEY_F4:
    case KEY_F5:
    case KEY_F6:
    case KEY_F7:
    case KEY_F8:
    case KEY_F9:
    case KEY_F10:
    case KEY_F11:
    case KEY_F12:
        return handle_nav_key(v, ev->code, frame);
    }
    return STATUS_OK;
}

ExecStatus viewer_handle_event(Viewer* v, const InputEvent* ev, Arena* frame) {
    assert(v != nullptr);
    assert(ev != nullptr);
    assert(frame != nullptr);
    ExecStatus st = STATUS_OK;
    switch (ev->kind) {
    case INPUT_EVENT_KEY:
        st = handle_key(v, ev, frame);
        break;
    case INPUT_EVENT_PASTE_CHUNK:
        v->want_col_valid = false;
        st = insert_bytes(v, ev->data);
        break;
    case INPUT_EVENT_PASTE_START:
    case INPUT_EVENT_PASTE_END:
    case INPUT_EVENT_KITTY_CAPS:
    case INPUT_EVENT_DA1:
    case INPUT_EVENT_DEC_MODE_REPORT:
    case INPUT_EVENT_CURSOR_POS:
    case INPUT_EVENT_OSC52_CLIPBOARD:
        break;
    }
    return st;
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

static void status_append_path(StatusLine* line, const Viewer* v) {
    ByteSlice path = slice_from_parts(v->buf.file_path.data, v->buf.file_path.len);
    uint64_t budget = max_u64((uint64_t)v->cols / 3U, STATUS_PATH_MIN);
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

static ExecStatus build_status(const Viewer* v, StatusLine* line) {
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(&v->buf, v->cursor, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    status_append_cstr(line, " ");
    if (v->buf.file_path.len == 0) {
        status_append_cstr(line, "[No Name]");
    } else {
        status_append_path(line, v);
    }
    if (buffer_is_dirty(&v->buf)) {
        status_append_cstr(line, " [+]");
    }
    status_append_cstr(line, " | ");
    status_append_u64(line, line_idx + 1U);
    status_append_cstr(line, ":");
    status_append_u64(line, v->cursor - line_start + 1U);
    status_append_cstr(line, v->cfg.wrap ? " | wrap" : " | nowrap");
    if (v->message_len > 0) {
        status_append_cstr(line, " | ");
        status_append(line, slice_from_parts(v->message, v->message_len));
    }
    return STATUS_OK;
}

static ExecStatus draw_status_row(const Viewer* v, CellGrid* grid, ByteSlice text) {
    uint16_t row = u16_from_u32((uint32_t)v->rows - 1U);
    ByteSlice space = slice_from_cstr(" ");
    for (uint16_t col = 0; col < v->cols; col += 1U) {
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
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, v->cfg.width_mode);
        if (width == 0) {
            continue;
        }
        width = min_u32(width, 2U);
        if (col + width > v->cols) {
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

ExecStatus viewer_render(Viewer* v, CellGrid* grid, RenderCursor* out_cursor) {
    assert(v != nullptr);
    assert(grid != nullptr);
    assert(out_cursor != nullptr);
    assert(grid->rows == v->rows && grid->cols == v->cols);
    *out_cursor = (RenderCursor){ 0 };
    if (v->rows == 0 || v->cols == 0) {
        return STATUS_OK;
    }
    ExecStatus st = STATUS_OK;
    if (view_rows(v) > 0) {
        LayoutEnv env = make_env(v);
        st = layout_ensure_cursor_visible(&env, view_rows(v), &v->anchor, v->cursor);
        if (st != STATUS_OK) {
            return st;
        }
        ViewRect rect = view_rect(v);
        st = layout_render_buffer_view(&env, grid, rect, &v->anchor, v->cursor, out_cursor);
        if (st != STATUS_OK) {
            return st;
        }
    }
    StatusLine line = { 0 };
    st = build_status(v, &line);
    if (st != STATUS_OK) {
        return st;
    }
    return draw_status_row(v, grid, slice_from_parts(line.data, line.len));
}
