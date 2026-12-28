/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-12
 */

#include "editor/popup.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"
#include "editor/complete.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/keymap.h"
#include "editor/registers.h"
#include "editor/workspace.h"
#include "lsp/markup.h"
#include "lsp/ui.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"
#include "ui/icons.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t HOVER_ROWS_MAX = 12;
constexpr uint32_t HOVER_COLS_MAX = LSP_HOVER_WRAP_COLS + 2U;
constexpr uint32_t COMP_COLS_MAX = 60;
constexpr uint32_t COMP_LABEL_COLS_MAX = 36;
constexpr uint32_t PROMPT_POPUP_COLS_MIN = 16;
constexpr uint32_t WK_CHORD_MAX = 24;
constexpr uint32_t WK_KEY_COLS_MAX = 14;
constexpr uint32_t WK_DESC_COLS_MAX = 44;
constexpr uint32_t WK_REG_PREVIEW_BYTES = 128;
constexpr uint32_t WK_COLS_MAX = 3;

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
            pen->grid, (CellPutSpec){
                           .row = row,
                           .column = u16_from_u32((uint32_t)col + used),
                           .cluster = cluster,
                           .width = u8_from_u32(w),
                           .style = { .foreground = fg, .background = pen->bg, .attrs = attrs },
                       }
        );
        used += w;
    }
    return used;
}

static ExecStatus fill_row(const Pen* pen, uint16_t row, uint16_t col, uint32_t width) {
    ExecStatus st = STATUS_OK;
    for (uint32_t c = 0; st == STATUS_OK && c < width; c += 1U) {
        st = cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = row,
                           .column = u16_from_u32((uint32_t)col + c),
                           .cluster = slice_from_cstr(" "),
                           .width = 1,
                           .style = { .foreground = pen->fg, .background = pen->bg, .attrs = 0U },
                       }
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

/* the first row for a box of height rows: below the cursor line when it fits, else above. */
static bool place_rows(const CellGrid* grid, uint16_t cursor_row, uint32_t rows, uint16_t* out) {
    if ((uint32_t)cursor_row + 1U + rows <= cell_grid_rows(grid)) {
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
    uint16_t cols = cell_grid_cols(grid);
    if ((uint32_t)want + width <= cols) {
        return want;
    }
    return cols > width ? u16_from_u32((uint32_t)cols - width) : 0U;
}

/* cell colour and attributes for the markup style bits of one hover run. */
static void hover_look(
    const Workspace* ws,
    const Pen* pen,
    uint8_t style,
    CellColor* fg,
    uint8_t* attrs
) {
    *fg = pen->fg;
    *attrs = 0;
    bool syntax = (style & MARKUP_TOKEN_PRESENT) != 0;
    if (!syntax && (style & MARKUP_BOLD) != 0) {
        *attrs |= CELL_ATTR_BOLD;
    }
    if (!syntax && (style & MARKUP_ITALIC) != 0) {
        *attrs |= CELL_ATTR_ITALIC;
    }
    if (!syntax && (style & MARKUP_HEADING) != 0) {
        *attrs |= CELL_ATTR_BOLD | CELL_ATTR_UNDERLINE;
    }
    if (!syntax && (style & MARKUP_CODE) != 0) {
        *fg = theme_role_color(ws->theme, THEME_ROLE_PICKER_MATCH_FG);
    }
    TokenKind kind = markup_token_kind(style);
    if (kind != TOKEN_PLAIN) {
        *fg = theme_token_color(ws->theme, kind);
    }
}

/*
 * draws one hover line, split into runs of equal style, clipped to max_cols columns. styles holds
 * one style byte for each byte of text.
 */
[[nodiscard]] static ExecStatus put_styled(
    const Workspace* ws,
    const Pen* pen,
    uint16_t row,
    uint16_t col,
    uint32_t max_cols,
    ByteSlice text,
    ByteSlice styles
) {
    assert(text.len == styles.len);
    ExecStatus st = STATUS_OK;
    uint32_t used = 0;
    uint64_t start = 0;
    while (st == STATUS_OK && start < text.len && used < max_cols) {
        uint64_t end = start + 1U;
        while (end < text.len && styles.ptr[end] == styles.ptr[start]) {
            end += 1U;
        }
        CellColor fg = pen->fg;
        uint8_t attrs = 0;
        hover_look(ws, pen, styles.ptr[start], &fg, &attrs);
        used += put_text(
            pen, row, u16_from_u32((uint32_t)col + used), max_cols - used,
            slice_sub(text, start, end), fg, attrs, &st
        );
        start = end;
    }
    return st;
}

static ExecStatus render_hover(const Workspace* ws, const Pen* pen, RenderCursor cursor) {
    const LspHover* hover = &ws->lspui.hover;
    ByteSlice text = slice_from_parts(hover->text.data, hover->text.len);
    ByteSlice styles = slice_from_parts(hover->styles.data, hover->styles.len);
    assert(text.len == styles.len);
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
    width = min_u32(width + 2U, min_u32(HOVER_COLS_MAX, cell_grid_cols(pen->grid)));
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
                st = put_styled(
                    ws, pen, row, u16_from_u32((uint32_t)left + 1U), width - 2U,
                    slice_sub(text, pos, end), slice_sub(styles, pos, end)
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
        return cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = row,
                           .column = col,
                           .cluster = text,
                           .width = 1,
                           .style = { .foreground = pen->fg, .background = pen->bg, .attrs = 0U },
                       }
        );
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
        cell.fg = theme_role_color(
            ws->theme, on_thumb ? THEME_ROLE_PICKER_MATCH_FG : THEME_ROLE_PICKER_BORDER_FG
        );
        ByteSlice glyph = icon_text(on_thumb ? ICON_SCROLL_THUMB : ICON_SCROLL_TRACK, box->nerd);
        st = cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = u16_from_u32((uint32_t)box->top + r),
                           .column = col,
                           .cluster = glyph,
                           .width = 1,
                           .style = { .foreground = cell.fg, .background = cell.bg, .attrs = 0U },
                       }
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
        row_pen.fg =
            theme_role_color(ws->theme, selected ? THEME_ROLE_PICKER_SEL_FG : THEME_ROLE_PICKER_FG);
        row_pen.bg =
            theme_role_color(ws->theme, selected ? THEME_ROLE_PICKER_SEL_BG : THEME_ROLE_PICKER_BG);
        uint16_t row = u16_from_u32((uint32_t)box->top + r);
        st = fill_row(&row_pen, row, box->left, box->width);
        if (st == STATUS_OK) {
            ViewRect cells = { .x = box->left, .y = row, .w = u16_from_u32(box->width), .h = 1 };
            st = hit_map_push(box->hits, cells, box->hit_kind, box->scroll + r);
        }
        if (st == STATUS_OK) {
            st = put_icon(
                &row_pen, row, u16_from_u32((uint32_t)box->left + 1U), rows[r].icon, box->nerd
            );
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
    uint32_t width = min_u32(COMP_COLS_MAX, cell_grid_cols(pen->grid));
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
    uint32_t width = min_u32(text_cols(pen, text) + 2U, cell_grid_cols(pen->grid));
    uint16_t row = cursor.row > 0 ? u16_from_u32((uint32_t)cursor.row - 1U)
                                  : u16_from_u32((uint32_t)cursor.row + 1U);
    if (row >= cell_grid_rows(pen->grid)) {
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
            parts[i], hot ? theme_role_color(ws->theme, THEME_ROLE_PICKER_MATCH_FG) : pen->fg,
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
    uint16_t grid_rows = cell_grid_rows(grid);
    uint16_t grid_cols = cell_grid_cols(grid);
    if (!ex_prompt_popup_visible(ws) || grid_rows < 2U) {
        return STATUS_OK;
    }
    uint32_t total = ws->prompt.cand_count;
    uint32_t prompt_row = (uint32_t)grid_rows - 1U;
    uint32_t count = min_u32(min_u32(total, COMP_ROWS), prompt_row);
    uint32_t selected = ws->prompt.completing ? ws->prompt.match_idx : UINT32_MAX;
    uint32_t scroll = selected != UINT32_MAX && selected >= count ? selected + 1U - count : 0U;
    Pen pen = {
        .grid = grid,
        .fg = theme_role_color(ws->theme, THEME_ROLE_PICKER_FG),
        .bg = theme_role_color(ws->theme, THEME_ROLE_PICKER_BG),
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
    width = min_u32(max_u32(width, PROMPT_POPUP_COLS_MIN), min_u32(COMP_COLS_MAX, grid_cols));
    if (width < 8U) {
        return STATUS_OK;
    }
    PopupBox box = {
        .top = u16_from_u32(prompt_row - count),
        .left =
            place_col(grid, u16_from_u32(min_u32(1U + ws->prompt.cand_token, UINT16_MAX)), width),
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
        .fg = theme_role_color(ws->theme, THEME_ROLE_PICKER_FG),
        .bg = theme_role_color(ws->theme, THEME_ROLE_PICKER_BG),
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

typedef struct {
    ByteSlice key;
    ByteSlice desc;
    KeyChord chord;
    Action action;
    bool combined;
} WhichKeyEntry;

static uint32_t put_text_ellipsis(
    const Pen* pen,
    uint16_t row,
    uint16_t col,
    uint32_t max_cols,
    ByteSlice text,
    CellColor fg,
    uint8_t attrs,
    ExecStatus* st
) {
    if (max_cols == 0 || *st != STATUS_OK) {
        return 0;
    }
    if (text_cols(pen, text) <= max_cols) {
        return put_text(pen, row, col, max_cols, text, fg, attrs, st);
    }
    ByteSlice dots = slice_from_cstr("\xE2\x80\xA6");
    if (max_cols == 1U) {
        *st = cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = row,
                           .column = col,
                           .cluster = dots,
                           .width = 1,
                           .style = { .foreground = fg, .background = pen->bg, .attrs = attrs },
                       }
        );
        return 1U;
    }
    uint32_t used = put_text(pen, row, col, max_cols - 1U, text, fg, attrs, st);
    if (*st == STATUS_OK) {
        *st = cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = row,
                           .column = u16_from_u32((uint32_t)col + used),
                           .cluster = dots,
                           .width = 1,
                           .style = { .foreground = fg, .background = pen->bg, .attrs = attrs },
                       }
        );
        used += 1U;
    }
    return used;
}

static bool which_key_prefix_info(PendingKind kind, KeymapId* out_map, ByteSlice* out_title) {
    switch (kind) {
    case PENDING_GOTO:
        *out_map = KEYMAP_GOTO;
        *out_title = slice_from_cstr("goto");
        return true;
    case PENDING_MATCH:
        *out_map = KEYMAP_MATCH;
        *out_title = slice_from_cstr("match");
        return true;
    case PENDING_SPACE:
        *out_map = KEYMAP_SPACE;
        *out_title = slice_from_cstr("space");
        return true;
    case PENDING_WINDOW:
        *out_map = KEYMAP_WINDOW;
        *out_title = slice_from_cstr("window");
        return true;
    case PENDING_NEXT:
        *out_map = KEYMAP_NEXT;
        *out_title = slice_from_cstr("next");
        return true;
    case PENDING_PREV:
        *out_map = KEYMAP_PREV;
        *out_title = slice_from_cstr("prev");
        return true;
    case PENDING_NONE:
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
    case PENDING_REPLACE:
    case PENDING_REGISTER:
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
    case PENDING_SURROUND_ADD:
    case PENDING_SURROUND_DELETE:
    case PENDING_SURROUND_REPLACE_FROM:
    case PENDING_SURROUND_REPLACE_TO:
        return false;
    }
    return false;
}

static ExecStatus format_binding_desc(
    const Keymap* km,
    const KeyBinding* b,
    Arena* scratch,
    ByteSlice* out
) {
    if (b->action != ACT_EX_COMMAND) {
        *out = keymap_action_desc(b->action);
        return STATUS_OK;
    }
    ByteSlice cmd = keymap_binding_command(km, b);
    if (cmd.len > 0 && cmd.ptr[0] == ':') {
        *out = cmd;
        return STATUS_OK;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, cmd.len + 1U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = raw;
    dst[0] = ':';
    if (cmd.len > 0) {
        core_memcpy(dst + 1U, cmd.ptr, cmd.len);
    }
    *out = slice_from_parts(dst, cmd.len + 1U);
    return STATUS_OK;
}

static ExecStatus format_chord_pair(KeyChord plain, Arena* scratch, ByteSlice* out) {
    uint8_t buf[WK_CHORD_MAX * 2U + 4U];
    uint32_t len = keymap_format_chord(plain, buf, WK_CHORD_MAX);
    ByteSlice sep = slice_from_cstr("/C-");
    if (len + sep.len <= (uint32_t)sizeof(buf)) {
        core_memcpy(buf + len, sep.ptr, sep.len);
        len += u32_from_u64(sep.len);
    }
    len += keymap_format_chord(plain, buf + len, (uint32_t)sizeof(buf) - len);
    return arena_copy_slice(scratch, slice_from_parts(buf, len), out);
}

static bool same_binding_target(const WhichKeyEntry* a, const KeyBinding* b, ByteSlice b_desc) {
    if (a->action != b->action) {
        return false;
    }
    if (b->action == ACT_EX_COMMAND) {
        return slice_eq(a->desc, b_desc);
    }
    return true;
}

static ExecStatus collect_prefix_entries(
    const Workspace* ws,
    KeymapId map,
    Arena* scratch,
    WhichKeyEntry** out_entries,
    uint32_t* out_count
) {
    *out_entries = nullptr;
    *out_count = 0;
    uint64_t total = keymap_count(&ws->keymap);
    uint32_t cap = 0;
    for (uint64_t i = 0; i < total; i += 1U) {
        KeyBinding b = { 0 };
        if (keymap_binding_at(&ws->keymap, i, &b) && b.map == map && b.action != ACT_NONE) {
            cap += 1U;
        }
    }
    if (cap == 0) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, (uint64_t)cap * (uint64_t)sizeof(WhichKeyEntry), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    WhichKeyEntry* entries = raw;
    uint32_t count = 0;
    for (uint64_t i = 0; i < total; i += 1U) {
        KeyBinding b = { 0 };
        if (!keymap_binding_at(&ws->keymap, i, &b) || b.map != map || b.action == ACT_NONE) {
            continue;
        }
        ByteSlice desc = slice_empty();
        st = format_binding_desc(&ws->keymap, &b, scratch, &desc);
        if (st != STATUS_OK) {
            return st;
        }
        uint32_t dup = UINT32_MAX;
        for (uint32_t j = 0; j < count; j += 1U) {
            if (same_binding_target(&entries[j], &b, desc)) {
                dup = j;
                break;
            }
        }
        if (dup != UINT32_MAX) {
            WhichKeyEntry* existing = &entries[dup];
            bool same_cp = !existing->combined && existing->chord.code == KEY_CODEPOINT
                           && b.chord.code == KEY_CODEPOINT
                           && existing->chord.codepoint == b.chord.codepoint;
            if (same_cp && existing->chord.mods == 0 && b.chord.mods == KEY_MOD_CTRL) {
                st = format_chord_pair(existing->chord, scratch, &existing->key);
                existing->combined = true;
            } else if (same_cp && existing->chord.mods == KEY_MOD_CTRL && b.chord.mods == 0) {
                st = format_chord_pair(b.chord, scratch, &existing->key);
                existing->chord = b.chord;
                existing->combined = true;
            } else if (!existing->combined && existing->chord.mods != 0 && b.chord.mods == 0) {
                uint8_t buf[WK_CHORD_MAX];
                uint32_t n = keymap_format_chord(b.chord, buf, WK_CHORD_MAX);
                st = arena_copy_slice(scratch, slice_from_parts(buf, n), &existing->key);
                existing->chord = b.chord;
            }
            if (st != STATUS_OK) {
                return st;
            }
            continue;
        }
        uint8_t buf[WK_CHORD_MAX];
        uint32_t n = keymap_format_chord(b.chord, buf, WK_CHORD_MAX);
        ByteSlice key = slice_empty();
        st = arena_copy_slice(scratch, slice_from_parts(buf, n), &key);
        if (st != STATUS_OK) {
            return st;
        }
        entries[count] = (WhichKeyEntry){
            .key = key,
            .desc = desc,
            .chord = b.chord,
            .action = b.action,
            .combined = false,
        };
        count += 1U;
    }
    *out_entries = entries;
    *out_count = count;
    return STATUS_OK;
}

static ExecStatus escape_reg_preview(ByteSlice raw, Arena* scratch, ByteSlice* out) {
    uint8_t buf[WK_REG_PREVIEW_BYTES];
    uint32_t len = 0;
    uint64_t off = 0;
    while (off < raw.len && len < WK_REG_PREVIEW_BYTES) {
        TextToken tok = { 0 };
        bool ok = utf8_decode_next(raw, off, &tok);
        assert(ok);
        (void)ok;
        if (tok.is_raw_byte) {
            buf[len] = '?';
            len += 1U;
        } else if (tok.codepoint == '\n' || tok.codepoint == '\t' || tok.codepoint == '\r') {
            if (len + 2U > WK_REG_PREVIEW_BYTES) {
                break;
            }
            buf[len] = '\\';
            buf[len + 1U] = tok.codepoint == '\n' ? 'n' : (tok.codepoint == '\t' ? 't' : 'r');
            len += 2U;
        } else if (tok.codepoint < 0x20U || tok.codepoint == 0x7FU) {
            buf[len] = '?';
            len += 1U;
        } else {
            if (len + tok.byte_len > WK_REG_PREVIEW_BYTES) {
                break;
            }
            core_memcpy(buf + len, raw.ptr + off, tok.byte_len);
            len += tok.byte_len;
        }
        off += tok.byte_len;
    }
    return arena_copy_slice(scratch, slice_from_parts(buf, len), out);
}

static ExecStatus collect_register_entries(
    const Workspace* ws,
    Arena* scratch,
    WhichKeyEntry** out_entries,
    uint32_t* out_count
) {
    *out_entries = nullptr;
    *out_count = 0;
    void* raw = nullptr;
    ExecStatus st =
        arena_alloc(scratch, (uint64_t)REG_COUNT * (uint64_t)sizeof(WhichKeyEntry), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    WhichKeyEntry* entries = raw;
    RegId order[REG_COUNT];
    order[0] = REG_DEFAULT;
    order[1] = REG_CLIPBOARD;
    order[2] = REG_SEARCH;
    for (uint8_t i = 1U; i <= 26U; i += 1U) {
        order[2U + i] = (RegId){ .raw = i };
    }
    uint32_t count = 0;
    for (uint32_t i = 0; i < REG_COUNT; i += 1U) {
        RegId id = order[i];
        if (!reg_is_populated(&ws->regs, id)) {
            continue;
        }
        uint8_t ch = reg_to_char(id);
        ByteSlice key = slice_empty();
        st = arena_copy_slice(scratch, slice_from_parts(&ch, 1U), &key);
        if (st != STATUS_OK) {
            return st;
        }
        ByteSlice desc = slice_empty();
        st = escape_reg_preview(reg_slot_preview(&ws->regs, id), scratch, &desc);
        if (st != STATUS_OK) {
            return st;
        }
        entries[count] = (WhichKeyEntry){ .key = key, .desc = desc };
        count += 1U;
    }
    *out_entries = entries;
    *out_count = count;
    return STATUS_OK;
}

static ExecStatus draw_box_hline(
    CellGrid* grid,
    uint16_t row,
    uint16_t box_x,
    uint32_t box_w,
    const char* left,
    const char* right,
    CellColor fg,
    CellColor bg
) {
    ByteSlice hbar = slice_from_cstr("\xE2\x94\x80");
    CellStyle style = { .foreground = fg, .background = bg, .attrs = 0U };
    ExecStatus st = cell_grid_put(
        grid, (CellPutSpec){
                  .row = row,
                  .column = box_x,
                  .cluster = slice_from_cstr(left),
                  .width = 1,
                  .style = style,
              }
    );
    for (uint32_t c = 1U; st == STATUS_OK && c + 1U < box_w; c += 1U) {
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)box_x + c),
                      .cluster = hbar,
                      .width = 1,
                      .style = style,
                  }
        );
    }
    if (st == STATUS_OK) {
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)box_x + box_w - 1U),
                      .cluster = slice_from_cstr(right),
                      .width = 1,
                      .style = style,
                  }
        );
    }
    return st;
}

static uint32_t choose_which_key_cols(uint32_t count, uint32_t max_rows, uint32_t avail_w) {
    uint32_t min_cols = 1U;
    if (count > max_rows) {
        min_cols = min_u32((count + max_rows - 1U) / max_rows, WK_COLS_MAX);
    }
    if (count > 12U && avail_w >= 86U) {
        return WK_COLS_MAX;
    }
    if (count > 6U && avail_w >= 54U && min_cols < 2U) {
        return 2U;
    }
    return min_cols;
}

static ExecStatus render_which_key_box(
    const Workspace* ws,
    const Pen* pen,
    ByteSlice title,
    const WhichKeyEntry* entries,
    uint32_t count,
    ByteSlice empty_hint
) {
    uint16_t grid_rows = cell_grid_rows(pen->grid);
    uint16_t grid_cols = cell_grid_cols(pen->grid);
    uint32_t reserved = ws->reserved_rows;
    uint32_t bottom_limit = grid_rows > reserved + 1U ? (uint32_t)grid_rows - reserved - 1U : 0U;
    uint32_t top_limit = ws->top_rows < bottom_limit ? (uint32_t)ws->top_rows : 0U;
    uint32_t avail_h = bottom_limit > top_limit ? bottom_limit - top_limit : 0U;
    uint32_t margin_x = grid_cols >= 44U ? 1U : 0U;
    uint32_t avail_w = grid_cols > margin_x * 2U ? (uint32_t)grid_cols - margin_x * 2U : 0U;
    if (avail_h < 3U || avail_w < 10U) {
        return STATUS_OK;
    }
    if (count == 0 && empty_hint.len == 0) {
        return STATUS_OK;
    }

    uint32_t title_cols = text_cols(pen, title);
    uint32_t min_box_w = min_u32(avail_w, max_u32(title_cols + 6U, 16U));
    uint32_t max_rows = avail_h - 2U;
    uint32_t num_cols = 1U;
    uint32_t rows_n = 1U;
    uint32_t max_key = 0;
    uint32_t col_w = 0;
    uint32_t box_w = min_box_w;

    if (count == 0) {
        uint32_t hint_cols = text_cols(pen, empty_hint);
        box_w = min_u32(avail_w, max_u32(min_box_w, hint_cols + 4U));
    } else {
        uint32_t max_desc = 0;
        for (uint32_t i = 0; i < count; i += 1U) {
            max_key = max_u32(max_key, min_u32(text_cols(pen, entries[i].key), WK_KEY_COLS_MAX));
            max_desc =
                max_u32(max_desc, min_u32(text_cols(pen, entries[i].desc), WK_DESC_COLS_MAX));
        }
        num_cols = choose_which_key_cols(count, max_rows, avail_w);
        rows_n = min_u32((count + num_cols - 1U) / num_cols, max_rows);
        uint32_t overhead = 4U + (num_cols - 1U) * 2U;
        uint32_t max_cw = avail_w > overhead ? (avail_w - overhead) / num_cols : 1U;
        uint32_t nat_cw = max_key + 2U + max_desc;
        col_w = min_u32(nat_cw, max_cw);
        box_w = min_u32(avail_w, max_u32(min_box_w, overhead + num_cols * col_w));
    }

    uint32_t box_h = rows_n + 2U;
    uint16_t box_y = u16_from_u32(bottom_limit - box_h);
    uint16_t right_edge = u16_from_u32((uint32_t)grid_cols - margin_x);
    uint16_t box_x = right_edge >= box_w ? u16_from_u32((uint32_t)right_edge - box_w) : 0U;

    CellColor border_fg = theme_role_color(ws->theme, THEME_ROLE_PICKER_BORDER_FG);
    CellColor key_fg = theme_role_color(ws->theme, THEME_ROLE_PICKER_MATCH_FG);
    CellColor vbar_fg = border_fg;
    ByteSlice vbar = slice_from_cstr("\xE2\x94\x82");
    ByteSlice space = slice_from_cstr(" ");

    ExecStatus st = draw_box_hline(
        pen->grid, box_y, box_x, box_w, "\xE2\x94\x8C", "\xE2\x94\x90", border_fg, pen->bg
    );
    if (st == STATUS_OK && box_w >= 6U && title.len > 0) {
        CellStyle key_style = { .foreground = key_fg, .background = pen->bg, .attrs = 0U };
        st = cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = box_y,
                           .column = u16_from_u32((uint32_t)box_x + 2U),
                           .cluster = space,
                           .width = 1,
                           .style = key_style,
                       }
        );
        uint32_t used = put_text(
            pen, box_y, u16_from_u32((uint32_t)box_x + 3U), box_w - 6U, title, key_fg,
            CELL_ATTR_BOLD, &st
        );
        if (st == STATUS_OK && 3U + used + 1U < box_w) {
            st = cell_grid_put(
                pen->grid, (CellPutSpec){
                               .row = box_y,
                               .column = u16_from_u32((uint32_t)box_x + 3U + used),
                               .cluster = space,
                               .width = 1,
                               .style = key_style,
                           }
            );
        }
    }

    CellStyle vbar_style = { .foreground = vbar_fg, .background = pen->bg, .attrs = 0U };
    for (uint32_t r = 0; st == STATUS_OK && r < rows_n; r += 1U) {
        uint16_t row = u16_from_u32((uint32_t)box_y + 1U + r);
        st = cell_grid_put(
            pen->grid, (CellPutSpec){
                           .row = row,
                           .column = box_x,
                           .cluster = vbar,
                           .width = 1,
                           .style = vbar_style,
                       }
        );
        if (st == STATUS_OK) {
            st = fill_row(pen, row, u16_from_u32((uint32_t)box_x + 1U), box_w - 2U);
        }
        if (st == STATUS_OK && count == 0) {
            (void)put_text_ellipsis(
                pen, row, u16_from_u32((uint32_t)box_x + 2U), box_w - 4U, empty_hint, pen->fg,
                CELL_ATTR_DIM, &st
            );
        }
        for (uint32_t c = 0; st == STATUS_OK && count > 0 && c < num_cols; c += 1U) {
            uint32_t idx = r * num_cols + c;
            if (idx >= count) {
                break;
            }
            uint16_t cx = u16_from_u32((uint32_t)box_x + 2U + c * (col_w + 2U));
            (void)put_text_ellipsis(
                pen, row, cx, min_u32(max_key, col_w), entries[idx].key, key_fg, CELL_ATTR_BOLD, &st
            );
            uint32_t desc_off = max_key + 2U;
            if (st == STATUS_OK && col_w > desc_off) {
                (void)put_text_ellipsis(
                    pen, row, u16_from_u32((uint32_t)cx + desc_off), col_w - desc_off,
                    entries[idx].desc, pen->fg, 0, &st
                );
            }
        }
        if (st == STATUS_OK) {
            st = cell_grid_put(
                pen->grid, (CellPutSpec){
                               .row = row,
                               .column = u16_from_u32((uint32_t)box_x + box_w - 1U),
                               .cluster = vbar,
                               .width = 1,
                               .style = vbar_style,
                           }
            );
        }
    }

    if (st == STATUS_OK) {
        st = draw_box_hline(
            pen->grid, u16_from_u32((uint32_t)box_y + box_h - 1U), box_x, box_w, "\xE2\x94\x94",
            "\xE2\x94\x98", border_fg, pen->bg
        );
    }
    return st;
}

[[nodiscard]] ExecStatus popup_render_which_key(
    const Workspace* ws,
    CellGrid* grid,
    Arena* scratch
) {
    assert(ws != nullptr);
    assert(grid != nullptr);
    assert(scratch != nullptr);
    if (!ws->options.ui.which_key || ws->tree.focused || ws->lspui.hover.open) {
        return STATUS_OK;
    }
    if (ws->mode != MODE_NORMAL && ws->mode != MODE_SELECT) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(ws);
    Pen pen = {
        .grid = grid,
        .fg = theme_role_color(ws->theme, THEME_ROLE_PICKER_FG),
        .bg = theme_role_color(ws->theme, THEME_ROLE_PICKER_BG),
        .width_mode = view->cfg.width_mode,
    };
    ArenaMark mark = arena_mark(scratch);
    WhichKeyEntry* entries = nullptr;
    uint32_t count = 0;
    ExecStatus st = STATUS_OK;
    if (ws->pending == PENDING_REGISTER) {
        st = collect_register_entries(ws, scratch, &entries, &count);
        if (st == STATUS_OK) {
            st = render_which_key_box(
                ws, &pen, slice_from_cstr("registers"), entries, count,
                slice_from_cstr("(no registers populated)")
            );
        }
        arena_rewind(scratch, mark);
        return st;
    }
    KeymapId map = KEYMAP_NORMAL;
    ByteSlice title = slice_empty();
    if (which_key_prefix_info(ws->pending, &map, &title)) {
        st = collect_prefix_entries(ws, map, scratch, &entries, &count);
        if (st == STATUS_OK) {
            st = render_which_key_box(ws, &pen, title, entries, count, slice_empty());
        }
    }
    arena_rewind(scratch, mark);
    return st;
}
