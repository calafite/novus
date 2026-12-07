#include "editor/popup.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"
#include "editor/complete.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/keymap.h"
#include "editor/workspace.h"
#include "lsp/ui.h"
#include "ui/icons.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t HOVER_ROWS_MAX = 12;
constexpr uint32_t HOVER_COLS_MAX = 80;
constexpr uint32_t COMP_COLS_MAX = 60;
constexpr uint32_t COMP_LABEL_COLS_MAX = 36;
constexpr uint32_t PROMPT_POPUP_COLS_MIN = 16;

static const IconId KIND_ICONS[] = {
    ICON_COMP_TEXT,     ICON_COMP_TEXT,     ICON_COMP_FUNCTION, ICON_COMP_FUNCTION,
    ICON_COMP_FUNCTION, ICON_COMP_FIELD,    ICON_COMP_VARIABLE, ICON_COMP_CLASS,
    ICON_COMP_CLASS,    ICON_COMP_MODULE,   ICON_COMP_FIELD,    ICON_COMP_CONSTANT,
    ICON_COMP_VARIABLE, ICON_COMP_CLASS,    ICON_COMP_KEYWORD,  ICON_COMP_KEYWORD,
    ICON_COMP_TEXT,     ICON_FILE_GENERIC,  ICON_COMP_TEXT,     ICON_FOLDER_CLOSED,
    ICON_COMP_CONSTANT, ICON_COMP_CONSTANT, ICON_COMP_CLASS,    ICON_COMP_FUNCTION,
    ICON_COMP_KEYWORD,  ICON_COMP_CLASS,
};

static uint32_t line_count(const HeapBuf* text) {
    uint32_t lines = 1;
    for (uint64_t i = 0; i < text->len; i += 1U) {
        lines += text->data[i] == '\n' ? 1U : 0U;
    }
    return lines;
}

static bool is_plain(const KeyChord* chord, KeyCode code) {
    return chord->code == code && chord->mods == 0;
}

static bool is_ctrl(const KeyChord* chord, uint32_t letter) {
    return chord->code == KEY_CODEPOINT && chord->mods == KEY_MOD_CTRL
        && chord->codepoint == letter;
}

static bool hover_key(Workspace* ws, const KeyChord* chord) {
    LspHover* hover = &ws->lspui.hover;
    uint32_t lines = line_count(&hover->text);
    uint32_t page = HOVER_ROWS_MAX / 2U;
    uint32_t last = lines > HOVER_ROWS_MAX ? lines - HOVER_ROWS_MAX : 0U;
    if (chord->code == KEY_ESC) {
        lsp_ui_close_hover(&ws->lspui);
        return true;
    }
    if (is_plain(chord, KEY_DOWN)) {
        hover->scroll = min_u32(hover->scroll + 1U, last);
    } else if (is_plain(chord, KEY_UP)) {
        hover->scroll = hover->scroll > 0 ? hover->scroll - 1U : 0U;
    } else if (is_plain(chord, KEY_PAGE_DOWN) || is_ctrl(chord, 'd')) {
        hover->scroll = min_u32(hover->scroll + page, last);
    } else if (is_plain(chord, KEY_PAGE_UP) || is_ctrl(chord, 'u')) {
        hover->scroll = hover->scroll > page ? hover->scroll - page : 0U;
    } else {
        lsp_ui_close_hover(&ws->lspui);
        return false;
    }
    return true;
}

static bool completion_key(EditCtx* ed, const KeyChord* chord, ExecStatus* st) {
    Workspace* ws = ed->ws;
    *st = STATUS_OK;
    if (chord->code == KEY_ESC) {
        comp_close(ws);
    } else if (is_ctrl(chord, 'n') || is_plain(chord, KEY_DOWN)) {
        comp_move(ws, true);
    } else if (is_ctrl(chord, 'p') || is_plain(chord, KEY_UP)) {
        comp_move(ws, false);
    } else if (is_plain(chord, KEY_TAB) || is_plain(chord, KEY_ENTER)) {
        if (comp_match_count(&ws->comp) == 0) {
            comp_close(ws);
            return false;
        }
        *st = comp_accept(ws);
    } else {
        return false;
    }
    return true;
}

bool popup_key(EditCtx* ed, const KeyChord* chord, ExecStatus* st) {
    Workspace* ws = ed->ws;
    *st = STATUS_OK;
    if (ws->lspui.hover.open && hover_key(ws, chord)) {
        return true;
    }
    if (ws->mode != MODE_INSERT && ws->lspui.sig.open) {
        lsp_ui_close_signature(&ws->lspui);
        if (chord->code == KEY_ESC) {
            return true;
        }
    }
    if (ws->mode == MODE_INSERT && ws->comp.open) {
        return completion_key(ed, chord, st);
    }
    return false;
}

typedef struct {
    CellGrid* grid;
    CellColor fg;
    CellColor bg;
    WidthMode width_mode;
} Pen;

static uint32_t put_text(
    const Pen* pen,
    uint16_t row,
    uint16_t col,
    uint32_t max_cols,
    ByteSlice text,
    CellColor fg,
    uint8_t attrs,
    ExecStatus* st
) {
    uint32_t used = 0;
    uint64_t off = 0;
    while (*st == STATUS_OK && off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        bool control = tok.is_raw_byte || tok.codepoint < 0x20U || tok.codepoint == 0x7FU;
        if (control) {
            cluster = slice_from_cstr("?");
        }
        uint32_t w = control ? 1U : min_u32(grapheme_width(cluster, pen->width_mode), 2U);
        off = next;
        if (w == 0) {
            continue;
        }
        if (used + w > max_cols) {
            break;
        }
        *st = cell_grid_put(
            pen->grid, row, u16_from_u32((uint32_t)col + used), cluster, u8_from_u32(w), fg,
            pen->bg, attrs
        );
        used += w;
    }
    return used;
}

static ExecStatus fill_row(const Pen* pen, uint16_t row, uint16_t col, uint32_t width) {
    ExecStatus st = STATUS_OK;
    for (uint32_t c = 0; st == STATUS_OK && c < width; c += 1U) {
        st = cell_grid_put(
            pen->grid, row, u16_from_u32((uint32_t)col + c), slice_from_cstr(" "), 1, pen->fg,
            pen->bg, 0
        );
    }
    return st;
}

static uint32_t text_cols(const Pen* pen, ByteSlice text) {
    uint32_t cols = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        bool control = tok.is_raw_byte || tok.codepoint < 0x20U || tok.codepoint == 0x7FU;
        cols += control ? 1U : min_u32(grapheme_width(cluster, pen->width_mode), 2U);
        off = next;
    }
    return cols;
}

typedef struct {
    uint16_t row;
    uint16_t col;
} Anchor;

/* The first row for a box of height rows: below the cursor line when it fits, else above. */
static bool place_rows(const CellGrid* grid, uint16_t cursor_row, uint32_t rows, uint16_t* out) {
    if ((uint32_t)cursor_row + 1U + rows <= grid->rows) {
        *out = u16_from_u32((uint32_t)cursor_row + 1U);
        return true;
    }
    if ((uint32_t)cursor_row >= rows) {
        *out = u16_from_u32((uint32_t)cursor_row - rows);
        return true;
    }
    return false;
}

static uint16_t place_col(const CellGrid* grid, uint16_t want, uint32_t width) {
    if ((uint32_t)want + width <= grid->cols) {
        return want;
    }
    return grid->cols > width ? u16_from_u32((uint32_t)grid->cols - width) : 0U;
}

static ExecStatus render_hover(const Workspace* ws, const Pen* pen, RenderCursor cursor) {
    const LspHover* hover = &ws->lspui.hover;
    ByteSlice text = slice_from_parts(hover->text.data, hover->text.len);
    uint32_t lines = line_count(&hover->text);
    uint32_t rows = min_u32(lines, HOVER_ROWS_MAX);
    uint32_t width = 0;
    uint64_t pos = 0;
    uint32_t line_no = 0;
    while (pos <= text.len) {
        uint64_t eol = text.len;
        (void)slice_find_byte(slice_drop(text, pos), '\n', &eol);
        uint64_t end = eol == text.len ? text.len : pos + eol;
        if (line_no >= hover->scroll && line_no < hover->scroll + rows) {
            width = max_u32(width, text_cols(pen, slice_sub(text, pos, end)));
        }
        line_no += 1U;
        pos = end + 1U;
    }
    width = min_u32(width + 2U, min_u32(HOVER_COLS_MAX, pen->grid->cols));
    uint16_t top = 0;
    if (!place_rows(pen->grid, cursor.row, rows, &top)) {
        return STATUS_OK;
    }
    uint16_t left = place_col(pen->grid, cursor.col, width);
    pos = 0;
    line_no = 0;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && pos <= text.len && line_no < hover->scroll + rows) {
        uint64_t eol = text.len;
        (void)slice_find_byte(slice_drop(text, pos), '\n', &eol);
        uint64_t end = eol == text.len ? text.len : pos + eol;
        if (line_no >= hover->scroll) {
            uint16_t row = u16_from_u32((uint32_t)top + (line_no - hover->scroll));
            st = fill_row(pen, row, left, width);
            if (st == STATUS_OK) {
                (void)put_text(
                    pen, row, u16_from_u32((uint32_t)left + 1U), width - 2U,
                    slice_sub(text, pos, end), pen->fg, 0, &st
                );
            }
        }
        line_no += 1U;
        pos = end + 1U;
    }
    return st;
}

typedef struct {
    ByteSlice label;
    ByteSlice detail;
    IconId icon;
} PopupRow;

typedef struct {
    uint16_t top;
    uint16_t left;
    uint32_t width;
    uint32_t total;
    uint32_t scroll;
    uint32_t selected;
    HitMap* hits;
    HitKind hit_kind;
    bool nerd;
} PopupBox;

static ExecStatus put_icon(const Pen* pen, uint16_t row, uint16_t col, IconId icon, bool nerd) {
    ByteSlice text = icon_text(icon, nerd);
    if (nerd) {
        return cell_grid_put(pen->grid, row, col, text, 1, pen->fg, pen->bg, 0);
    }
    ExecStatus st = STATUS_OK;
    (void)put_text(pen, row, col, 2, text, pen->fg, 0, &st);
    return st;
}

static ExecStatus draw_scrollbar(
    const Workspace* ws,
    const Pen* pen,
    const PopupBox* box,
    uint32_t rows
) {
    if (box->total <= rows) {
        return STATUS_OK;
    }
    uint32_t thumb = max_u32(1U, rows * rows / box->total);
    uint32_t span = rows - thumb;
    uint32_t last_scroll = box->total - rows;
    uint32_t thumb_top = span == 0 ? 0U : (uint32_t)((uint64_t)box->scroll * span / last_scroll);
    uint16_t col = u16_from_u32((uint32_t)box->left + box->width - 1U);
    ExecStatus st = STATUS_OK;
    for (uint32_t r = 0; st == STATUS_OK && r < rows; r += 1U) {
        bool on_thumb = r >= thumb_top && r < thumb_top + thumb;
        Pen cell = *pen;
        cell.fg = on_thumb ? ws->theme.picker_match_fg : ws->theme.picker_border_fg;
        ByteSlice glyph = icon_text(on_thumb ? ICON_SCROLL_THUMB : ICON_SCROLL_TRACK, box->nerd);
        st = cell_grid_put(
            pen->grid, u16_from_u32((uint32_t)box->top + r), col, glyph, 1, cell.fg, cell.bg, 0
        );
    }
    return st;
}

static ExecStatus draw_rows(
    const Workspace* ws,
    const Pen* pen,
    const PopupBox* box,
    const PopupRow* rows,
    uint32_t count
) {
    bool bar = box->total > count;
    uint32_t inner = box->width - 3U - (bar ? 1U : 0U);
    ExecStatus st = STATUS_OK;
    for (uint32_t r = 0; st == STATUS_OK && r < count; r += 1U) {
        bool selected = box->scroll + r == box->selected;
        Pen row_pen = *pen;
        row_pen.fg = selected ? ws->theme.picker_sel_fg : ws->theme.picker_fg;
        row_pen.bg = selected ? ws->theme.picker_sel_bg : ws->theme.picker_bg;
        uint16_t row = u16_from_u32((uint32_t)box->top + r);
        st = fill_row(&row_pen, row, box->left, box->width);
        if (st == STATUS_OK) {
            ViewRect cells = { .x = box->left, .y = row, .w = u16_from_u32(box->width), .h = 1 };
            st = hit_map_push(box->hits, cells, box->hit_kind, box->scroll + r);
        }
        if (st == STATUS_OK) {
            st = put_icon(&row_pen, row, u16_from_u32((uint32_t)box->left + 1U), rows[r].icon,
                          box->nerd);
        }
        uint32_t used = 0;
        if (st == STATUS_OK) {
            used = put_text(
                &row_pen, row, u16_from_u32((uint32_t)box->left + 3U),
                min_u32(COMP_LABEL_COLS_MAX, inner), rows[r].label, row_pen.fg, 0, &st
            );
        }
        if (st == STATUS_OK && rows[r].detail.len > 0 && used + 4U < inner) {
            uint32_t at = 3U + used + 1U;
            (void)put_text(
                &row_pen, row, u16_from_u32((uint32_t)box->left + at), inner - used - 1U,
                rows[r].detail, row_pen.fg, CELL_ATTR_DIM, &st
            );
        }
    }
    return st == STATUS_OK ? draw_scrollbar(ws, pen, box, count) : st;
}

static IconId item_icon(const CompState* comp, const CompItem* item, bool nerd) {
    switch (item->source) {
    case COMP_SRC_WORD:
        return ICON_COMP_TEXT;
    case COMP_SRC_PATH:
        if ((item->flags & COMP_FLAG_DIR) != 0) {
            return ICON_FOLDER_CLOSED;
        }
        return nerd ? icon_for_path(comp_string(comp, item->filter_off, item->filter_len))
                    : ICON_FILE_GENERIC;
    case COMP_SRC_LSP:
        return item->kind < sizeof(KIND_ICONS) / sizeof(KIND_ICONS[0]) ? KIND_ICONS[item->kind]
                                                                       : ICON_COMP_TEXT;
    }
    return ICON_COMP_TEXT;
}

static ExecStatus render_completion(
    const Workspace* ws,
    const Pen* pen,
    RenderCursor cursor,
    HitMap* hits
) {
    const CompState* comp = &ws->comp;
    uint64_t total = comp_match_count(comp);
    uint32_t count = u32_from_u64(min_u64(total, COMP_ROWS));
    uint16_t top = 0;
    if (count == 0 || !place_rows(pen->grid, cursor.row, count, &top)) {
        return STATUS_OK;
    }
    uint32_t width = min_u32(COMP_COLS_MAX, pen->grid->cols);
    if (width < 8U) {
        return STATUS_OK;
    }
    bool nerd = ws->options.ui.icons;
    PopupBox box = {
        .top = top,
        .left = place_col(pen->grid, cursor.col, width),
        .width = width,
        .total = u32_from_u64(total),
        .scroll = comp->scroll,
        .selected = comp->selected,
        .hits = hits,
        .hit_kind = HIT_POPUP_ITEM,
        .nerd = nerd,
    };
    PopupRow rows[COMP_ROWS];
    const CompItem* items = comp_items(comp);
    const CompMatch* matches = comp_matches(comp);
    for (uint32_t r = 0; r < count; r += 1U) {
        const CompItem* item = &items[matches[comp->scroll + r].item];
        rows[r] = (PopupRow){
            .label = comp_string(comp, item->label_off, item->label_len),
            .detail = comp_string(comp, item->detail_off, item->detail_len),
            .icon = item_icon(comp, item, nerd),
        };
    }
    return draw_rows(ws, pen, &box, rows, count);
}

static ExecStatus render_signature(const Workspace* ws, const Pen* pen, RenderCursor cursor) {
    const LspSignature* sig = &ws->lspui.sig;
    ByteSlice text = slice_from_parts(sig->text.data, sig->text.len);
    uint32_t width = min_u32(text_cols(pen, text) + 2U, pen->grid->cols);
    uint16_t row = cursor.row > 0 ? u16_from_u32((uint32_t)cursor.row - 1U)
                                  : u16_from_u32((uint32_t)cursor.row + 1U);
    if (row >= pen->grid->rows) {
        return STATUS_OK;
    }
    uint16_t left = place_col(pen->grid, cursor.col, width);
    ExecStatus st = fill_row(pen, row, left, width);
    uint32_t hl_s = min_u32(sig->hl_start, u32_from_u64(text.len));
    uint32_t hl_e = min_u32(max_u32(sig->hl_end, hl_s), u32_from_u64(text.len));
    uint32_t col = 1;
    ByteSlice parts[3] = {
        slice_take(text, hl_s),
        slice_sub(text, hl_s, hl_e),
        slice_drop(text, hl_e),
    };
    for (uint32_t i = 0; st == STATUS_OK && i < 3U; i += 1U) {
        bool hot = i == 1U;
        col += put_text(
            pen, row, u16_from_u32((uint32_t)left + col), width > col ? width - col - 1U : 0U,
            parts[i], hot ? ws->theme.picker_match_fg : pen->fg,
            hot ? (uint8_t)(CELL_ATTR_BOLD | CELL_ATTR_UNDERLINE) : 0U, &st
        );
    }
    return st;
}

static ByteSlice prompt_candidate(const HeapBuf* cands, uint32_t index) {
    uint64_t off = 0;
    for (uint32_t i = 0;; i += 1U) {
        uint32_t len = 0;
        core_memcpy(&len, cands->data + off, (uint64_t)sizeof(len));
        off += sizeof(len);
        if (i == index) {
            return slice_from_parts(cands->data + off, len);
        }
        off += len;
    }
}

static IconId prompt_icon(ByteSlice text, bool command, bool nerd) {
    if (command) {
        return ICON_COMP_FUNCTION;
    }
    if (text.len > 0 && text.ptr[text.len - 1U] == '/') {
        return ICON_FOLDER_CLOSED;
    }
    uint64_t dot = 0;
    bool has_dot = slice_find_byte(text, '.', &dot) && dot > 0;
    bool has_slash = slice_find_byte(text, '/', &dot);
    if (has_dot || has_slash) {
        return nerd ? icon_for_path(text) : ICON_FILE_GENERIC;
    }
    return ICON_COMP_TEXT;
}

[[nodiscard]] ExecStatus popup_render_prompt(const Workspace* ws, CellGrid* grid, HitMap* hits) {
    if (!ex_prompt_popup_visible(ws) || grid->rows < 2U) {
        return STATUS_OK;
    }
    uint32_t total = ws->prompt.cand_count;
    uint32_t prompt_row = (uint32_t)grid->rows - 1U;
    uint32_t count = min_u32(min_u32(total, COMP_ROWS), prompt_row);
    uint32_t selected = ws->prompt.completing ? ws->prompt.match_idx : UINT32_MAX;
    uint32_t scroll = selected != UINT32_MAX && selected >= count ? selected + 1U - count : 0U;
    Pen pen = {
        .grid = grid,
        .fg = ws->theme.picker_fg,
        .bg = ws->theme.picker_bg,
        .width_mode = ws_focused_view_const(ws)->cfg.width_mode,
    };
    bool nerd = ws->options.ui.icons;
    ByteSlice typed = slice_from_parts(ws->prompt.text.data, ws->prompt.cand_token);
    bool command = true;
    for (uint64_t i = 0; i < typed.len; i += 1U) {
        command = command && (typed.ptr[i] == ' ' || typed.ptr[i] == '\t' || typed.ptr[i] == ':');
    }
    PopupRow rows[COMP_ROWS];
    uint32_t widest = 0;
    for (uint32_t r = 0; r < count; r += 1U) {
        ByteSlice text = prompt_candidate(&ws->prompt.cands, scroll + r);
        rows[r] = (PopupRow){ .label = text, .icon = prompt_icon(text, command, nerd) };
        widest = max_u32(widest, text_cols(&pen, text));
    }
    bool bar = total > count;
    uint32_t width = widest + 4U + (bar ? 1U : 0U);
    width = min_u32(max_u32(width, PROMPT_POPUP_COLS_MIN), min_u32(COMP_COLS_MAX, grid->cols));
    if (width < 8U) {
        return STATUS_OK;
    }
    PopupBox box = {
        .top = u16_from_u32(prompt_row - count),
        .left = place_col(grid, u16_from_u32(min_u32(1U + ws->prompt.cand_token, UINT16_MAX)),
                          width),
        .width = width,
        .total = total,
        .scroll = scroll,
        .selected = selected,
        .hits = hits,
        .hit_kind = HIT_PROMPT_ITEM,
        .nerd = nerd,
    };
    return draw_rows(ws, &pen, &box, rows, count);
}

[[nodiscard]] ExecStatus popup_render(
    const Workspace* ws,
    CellGrid* grid,
    RenderCursor cursor,
    HitMap* hits
) {
    if (!cursor.visible || ws->mode == MODE_PICKER || ws->mode == MODE_COMMAND) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(ws);
    Pen pen = {
        .grid = grid,
        .fg = ws->theme.picker_fg,
        .bg = ws->theme.picker_bg,
        .width_mode = view->cfg.width_mode,
    };
    ExecStatus st = STATUS_OK;
    if (ws->lspui.sig.open) {
        st = render_signature(ws, &pen, cursor);
    }
    if (st == STATUS_OK && ws->comp.open && ws->mode == MODE_INSERT) {
        st = render_completion(ws, &pen, cursor, hits);
    }
    if (st == STATUS_OK && ws->lspui.hover.open) {
        st = render_hover(ws, &pen, cursor);
    }
    return st;
}
