/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */

#include "editor/popup.h"

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"
#include "editor/complete.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/keymap.h"
#include "editor/registers.h"
#include "workspace_internal.h"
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

constexpr u32 HOVER_ROWS_MAX = 12;
constexpr u32 HOVER_COLS_MAX = LSP_HOVER_WRAP_COLS + 2U;
constexpr u32 COMP_COLS_MAX = 60;
constexpr u32 COMP_LABEL_COLS_MAX = 36;
constexpr u32 PROMPT_POPUP_COLS_MIN = 16;
constexpr u32 WK_CHORD_MAX = 24;
constexpr u32 WK_KEY_COLS_MAX = 14;
constexpr u32 WK_DESC_COLS_MAX = 44;
constexpr u32 WK_REG_PREVIEW_BYTES = 128;
constexpr u32 WK_COLS_MAX = 3;

static const IconId KIND_ICONS[] = {
    ICON_COMP_TEXT,     ICON_COMP_TEXT,     ICON_COMP_FUNCTION, ICON_COMP_FUNCTION,
    ICON_COMP_FUNCTION, ICON_COMP_FIELD,    ICON_COMP_VARIABLE, ICON_COMP_CLASS,
    ICON_COMP_CLASS,    ICON_COMP_MODULE,   ICON_COMP_FIELD,    ICON_COMP_CONSTANT,
    ICON_COMP_VARIABLE, ICON_COMP_CLASS,    ICON_COMP_KEYWORD,  ICON_COMP_KEYWORD,
    ICON_COMP_TEXT,     ICON_FILE_GENERIC,  ICON_COMP_TEXT,     ICON_FOLDER_CLOSED,
    ICON_COMP_CONSTANT, ICON_COMP_CONSTANT, ICON_COMP_CLASS,    ICON_COMP_FUNCTION,
    ICON_COMP_KEYWORD,  ICON_COMP_CLASS,
};

typedef struct {
    CellGrid* grid;
    CellColor foreground;
    CellColor background;
    WidthMode width_mode;
} Pen;

typedef struct {
    u16 row;
    u16 column;
    u32 max_cols;
    ByteSlice text;
    CellColor foreground;
    u8 attrs;
} TextRunSpec;

typedef struct {
    u16 row;
    u16 column;
    u32 max_cols;
    ByteSlice text;
    ByteSlice styles;
} StyledRunSpec;

typedef struct {
    ByteSlice label;
    ByteSlice detail;
    IconId icon;
} PopupRow;

typedef struct {
    u16 top;
    u16 left;
    u32 width;
    u32 total;
    u32 scroll;
    u32 selected;
    HitMap* hits;
    HitKind hit_kind;
    bool nerd;
} PopupBox;

typedef struct {
    ByteSlice key;
    ByteSlice desc;
    KeyChord chord;
    Action action;
    bool combined;
} WhichKeyEntry;

typedef struct {
    WhichKeyEntry* entries;
    u32 count;
} PrefixList;

typedef struct {
    u16 row;
    u16 x;
    u32 width;
    const char* left;
    const char* right;
    CellColor foreground;
    CellColor background;
} BoxHLineSpec;

typedef struct {
    ByteSlice title;
    const WhichKeyEntry* entries;
    u32 count;
    ByteSlice empty_hint;
} WhichKeyContent;

typedef struct {
    u16 box_x;
    u16 box_y;
    u32 box_w;
    u32 box_h;
    u32 num_cols;
    u32 rows_n;
    u32 max_key;
    u32 col_w;
} WhichKeyLayout;

typedef struct {
    const Pen* pen;
    const WhichKeyLayout* layout;
    const WhichKeyContent* content;
    CellColor border_fg;
    CellColor key_fg;
} WhichKeyDrawCtx;

/**
 * counts newline-separated lines in a heap buffer, always returning at least one.
 *
 * @param text source text buffer, must not be null.
 * @return total line count.
 */
[[nodiscard]] static u32 line_count(ByteSlice slice) {
    u32 lines = 1U;
    for (u64 i = 0; i < slice.len; i += 1U) {
        if (slice.ptr[i] == '\n') {
            lines += 1U;
        }
    }
    return lines;
}

/**
 * reports whether a key chord matches the given key code with no modifiers.
 *
 * @param chord key chord to inspect, must not be null.
 * @param code expected key code.
 * @return true when code matches and mods is zero.
 */
[[nodiscard]] static bool is_plain(const KeyChord* chord, KeyCode code) {
    return chord->code == code && chord->mods == 0;
}

/**
 * reports whether a key chord matches ctrl combined with a codepoint letter.
 *
 * @param chord key chord to inspect, must not be null.
 * @param letter expected Unicode codepoint.
 * @return true when the chord is ctrl+letter.
 */
[[nodiscard]] static bool is_ctrl(const KeyChord* chord, u32 letter) {
    if (chord->code != KEY_CODEPOINT) {
        return false;
    }
    if (chord->mods != KEY_MOD_CTRL) {
        return false;
    }
    return chord->codepoint == letter;
}

/**
 * reports whether a decoded text token represents a raw byte or ASCII control.
 *
 * @param token decoded UTF-8 token, must not be null.
 * @return true for raw bytes, bytes below 0x20, or DEL (0x7F).
 */
[[nodiscard]] static bool is_control_token(const TextToken* token) {
    if (token->is_raw_byte) {
        return true;
    }
    if (token->codepoint < 0x20U) {
        return true;
    }
    return token->codepoint == 0x7FU;
}

/**
 * computes the display column width of a grapheme cluster, clamped to two cells.
 *
 * @param pen active drawing pen providing width mode, must not be null.
 * @param cluster grapheme cluster bytes.
 * @param control true when the cluster represents a control byte shown as '?'.
 * @return display width in cells (0, 1, or 2).
 */
[[nodiscard]] static u32 cluster_width(const Pen* pen, ByteSlice cluster, bool control) {
    if (control) {
        return 1U;
    }
    return min_u32(grapheme_width(cluster, pen->width_mode), 2U);
}

/**
 * handles key input while the hover popup is open.
 *
 * scrolls on navigation keys, closes on escape, and closes without consuming
 * on any other key so normal dispatch proceeds.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @return true when the hover popup consumed the key.
 */
static bool hover_key(Workspace* workspace, const KeyChord* chord) {
    LspHoverView hover = lsp_ui_hover(workspace->lspui);
    u32 lines = line_count(hover.text);
    u32 page = HOVER_ROWS_MAX / 2U;
    u32 last = 0U;
    if (lines > HOVER_ROWS_MAX) {
        last = lines - HOVER_ROWS_MAX;
    }
    if (chord->code == KEY_ESC) {
        lsp_ui_close_hover(workspace->lspui);
        return true;
    }
    if (is_plain(chord, KEY_DOWN)) {
        lsp_ui_set_hover_scroll(workspace->lspui, min_u32(hover.scroll + 1U, last));
        return true;
    }
    if (is_plain(chord, KEY_UP)) {
        if (hover.scroll > 0) {
            lsp_ui_set_hover_scroll(workspace->lspui, hover.scroll - 1U);
        }
        return true;
    }
    if (is_plain(chord, KEY_PAGE_DOWN) || is_ctrl(chord, 'd')) {
        lsp_ui_set_hover_scroll(workspace->lspui, min_u32(hover.scroll + page, last));
        return true;
    }
    if (is_plain(chord, KEY_PAGE_UP) || is_ctrl(chord, 'u')) {
        if (hover.scroll > page) {
            lsp_ui_set_hover_scroll(workspace->lspui, hover.scroll - page);
        } else {
            lsp_ui_set_hover_scroll(workspace->lspui, 0U);
        }
        return true;
    }
    lsp_ui_close_hover(workspace->lspui);
    return false;
}

/**
 * handles key input while the completion popup is open in insert mode.
 *
 * @param edit active edit context, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @param status output receiving acceptance status when applied, must not be null.
 * @return true when the completion popup consumed the key.
 */
static bool completion_key(EditCtx* edit, const KeyChord* chord, ExecStatus* status) {
    Workspace* workspace = edit->ws;
    *status = STATUS_OK;
    if (chord->code == KEY_ESC) {
        comp_close(workspace);
        return true;
    }
    if (is_ctrl(chord, 'n') || is_plain(chord, KEY_DOWN)) {
        comp_move(workspace, true);
        return true;
    }
    if (is_ctrl(chord, 'p') || is_plain(chord, KEY_UP)) {
        comp_move(workspace, false);
        return true;
    }
    if (is_plain(chord, KEY_TAB) || is_plain(chord, KEY_ENTER)) {
        if (comp_match_count(&workspace->comp) == 0) {
            comp_close(workspace);
            return false;
        }
        *status = comp_accept(workspace);
        return true;
    }
    return false;
}

/**
 * handles key input while a hover or completion popup is open.
 *
 * @param edit active edit context, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @param status output receiving the action outcome when consumed, must not be null.
 * @return true when the popup handled the key, false otherwise.
 */
bool popup_key(EditCtx* edit, const KeyChord* chord, ExecStatus* status) {
    Workspace* workspace = edit->ws;
    *status = STATUS_OK;
    if (lsp_ui_hover_open(workspace->lspui) && hover_key(workspace, chord)) {
        return true;
    }
    if (workspace->mode != MODE_INSERT && lsp_ui_signature_open(workspace->lspui)) {
        lsp_ui_close_signature(workspace->lspui);
        if (chord->code == KEY_ESC) {
            return true;
        }
    }
    if (workspace->mode == MODE_INSERT && workspace->comp.open) {
        return completion_key(edit, chord, status);
    }
    return false;
}

/**
 * draws text clipped to max_cols display columns, replacing control bytes with '?'.
 *
 * stops early if *status becomes non-OK.
 *
 * @param pen active drawing pen, must not be null.
 * @param spec placement, clipping limit, text, and style, must not be null.
 * @param status in/out grid write status, must not be null.
 * @return number of display columns written.
 */
static u32 put_text(const Pen* pen, const TextRunSpec* spec, ExecStatus* status) {
    u32 used = 0;
    u64 off = 0;
    while (*status == STATUS_OK && off < spec->text.len) {
        u64 next = grapheme_next_break(spec->text, off);
        ByteSlice cluster = slice_sub(spec->text, off, next);
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &token);
        assert(decoded);
        static_cast(void, decoded);
        bool control = is_control_token(&token);
        if (control) {
            cluster = SLICE_LIT("?");
        }
        u32 width = cluster_width(pen, cluster, control);
        off = next;
        if (width == 0) {
            continue;
        }
        if (used + width > spec->max_cols) {
            break;
        }
        CellPutSpec put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->column) + used),
            .cluster = cluster,
            .width = narrow_u8(width),
            .style = {
                .foreground = spec->foreground,
                .background = pen->background,
                .attrs = spec->attrs,
            },
        };
        *status = cell_grid_put(pen->grid, put);
        used += width;
    }
    return used;
}

/**
 * fills a horizontal cell span with spaces using the pen's colors.
 *
 * @param pen active drawing pen, must not be null.
 * @param row zero-based target grid row.
 * @param column zero-based starting grid column.
 * @param width number of cells to fill.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus fill_row(const Pen* pen, u16 row, u16 column, u32 width) {
    ExecStatus status = STATUS_OK;
    CellStyle style = {
        .foreground = pen->foreground,
        .background = pen->background,
        .attrs = 0U,
    };
    for (u32 offset = 0; status == STATUS_OK && offset < width; offset += 1U) {
        CellPutSpec put = {
            .row = row,
            .column = narrow_u16(static_cast(u32, column) + offset),
            .cluster = SLICE_LIT(" "),
            .width = 1U,
            .style = style,
        };
        status = cell_grid_put(pen->grid, put);
    }
    return status;
}

/**
 * measures the display column width of a UTF-8 slice using the pen's width mode.
 *
 * @param pen active drawing pen, must not be null.
 * @param text UTF-8 byte slice to measure.
 * @return total width in display columns.
 */
[[nodiscard]] static u32 text_cols(const Pen* pen, ByteSlice text) {
    u32 cols = 0;
    u64 off = 0;
    while (off < text.len) {
        u64 next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &token);
        assert(decoded);
        static_cast(void, decoded);
        cols += cluster_width(pen, cluster, is_control_token(&token));
        off = next;
    }
    return cols;
}

/**
 * picks the top row for a popup box, preferring below the cursor and falling back above.
 *
 * @param grid target cell grid, must not be null.
 * @param cursor_row zero-based cursor row.
 * @param rows popup height in rows.
 * @param out output receiving the chosen top row, must not be null.
 * @return true when the popup fits either below or above the cursor.
 */
[[nodiscard]] static bool place_rows(const CellGrid* grid, u16 cursor_row, u32 rows, u16* out) {
    u32 row_u32 = static_cast(u32, cursor_row);
    if (row_u32 + 1U + rows <= cell_grid_rows(grid)) {
        *out = narrow_u16(row_u32 + 1U);
        return true;
    }
    if (row_u32 >= rows) {
        *out = narrow_u16(row_u32 - rows);
        return true;
    }
    return false;
}

/**
 * clamps a desired popup starting column so the box stays within the grid width.
 *
 * @param grid target cell grid, must not be null.
 * @param want preferred zero-based left column.
 * @param width popup width in columns.
 * @return clamped zero-based left column.
 */
[[nodiscard]] static u16 place_col(const CellGrid* grid, u16 want, u32 width) {
    u16 cols = cell_grid_cols(grid);
    if (static_cast(u32, want) + width <= cols) {
        return want;
    }
    if (cols > width) {
        return narrow_u16(static_cast(u32, cols) - width);
    }
    return 0U;
}

/**
 * resolves cell foreground color and attributes for one hover markup style byte.
 *
 * @param workspace active workspace providing theme colors, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param style markup style bitfield.
 * @param foreground output foreground color, must not be null.
 * @param attrs output cell attribute flags, must not be null.
 */
static void hover_look(
    const Workspace* workspace,
    const Pen* pen,
    u8 style,
    CellColor* foreground,
    u8* attrs
) {
    *foreground = pen->foreground;
    *attrs = 0U;
    bool syntax = (style & MARKUP_TOKEN_PRESENT) != 0;
    if (!syntax && (style & MARKUP_BOLD) != 0) {
        *attrs |= CELL_ATTR_BOLD;
    }
    if (!syntax && (style & MARKUP_ITALIC) != 0) {
        *attrs |= CELL_ATTR_ITALIC;
    }
    if (!syntax && (style & MARKUP_HEADING) != 0) {
        *attrs |= static_cast(u8, CELL_ATTR_BOLD | CELL_ATTR_UNDERLINE);
    }
    if (!syntax && (style & MARKUP_CODE) != 0) {
        *foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_MATCH_FG);
    }
    TokenKind kind = markup_token_kind(style);
    if (kind != TOKEN_PLAIN) {
        *foreground = theme_token_color(workspace->theme, kind);
    }
}

/**
 * draws one hover line split into contiguous runs of equal markup style.
 *
 * requires spec->text.len == spec->styles.len.
 *
 * @param workspace active workspace providing theme colors, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param spec placement, clipping limit, text, and per-byte style slice, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus put_styled(
    const Workspace* workspace,
    const Pen* pen,
    const StyledRunSpec* spec
) {
    assert(spec->text.len == spec->styles.len);
    ExecStatus status = STATUS_OK;
    u32 used = 0;
    u64 start = 0;
    while (status == STATUS_OK && start < spec->text.len) {
        if (used >= spec->max_cols) {
            break;
        }
        u64 end = start + 1U;
        while (end < spec->text.len && spec->styles.ptr[end] == spec->styles.ptr[start]) {
            end += 1U;
        }
        CellColor foreground = pen->foreground;
        u8 attrs = 0U;
        hover_look(workspace, pen, spec->styles.ptr[start], &foreground, &attrs);
        TextRunSpec run = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->column) + used),
            .max_cols = spec->max_cols - used,
            .text = slice_sub(spec->text, start, end),
            .foreground = foreground,
            .attrs = attrs,
        };
        used += put_text(pen, &run, &status);
        start = end;
    }
    return status;
}

/**
 * finds the exclusive end offset of the line starting at start within text.
 *
 * @param text full multi-line text slice.
 * @param start starting byte offset of the line.
 * @return byte offset of the terminating newline or text.len.
 */
[[nodiscard]] static u64 line_end_offset(ByteSlice text, u64 start) {
    u64 eol = text.len;
    static_cast(void, slice_find_byte(slice_drop(text, start), '\n', &eol));
    if (eol == text.len) {
        return text.len;
    }
    return start + eol;
}

/**
 * computes the widest visible hover line within the scrolled row window.
 *
 * @param pen active drawing pen, must not be null.
 * @param text full hover text slice.
 * @param scroll first visible line index.
 * @param rows number of visible rows.
 * @return maximum content column width across visible lines.
 */
[[nodiscard]] static u32 hover_content_width(const Pen* pen, ByteSlice text, u32 scroll, u32 rows) {
    u32 width = 0;
    u64 pos = 0;
    u32 line_no = 0;
    while (pos <= text.len) {
        u64 end = line_end_offset(text, pos);
        if (line_no >= scroll && line_no < scroll + rows) {
            width = max_u32(width, text_cols(pen, slice_sub(text, pos, end)));
        }
        line_no += 1U;
        pos = end + 1U;
    }
    return width;
}

/**
 * renders the active LSP hover popup next to the cursor cell.
 *
 * @param workspace active workspace, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param cursor cursor position.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus render_hover(
    const Workspace* workspace,
    const Pen* pen,
    RenderCursor cursor
) {
    LspHoverView hover = lsp_ui_hover(workspace->lspui);
    ByteSlice text = hover.text;
    ByteSlice styles = hover.styles;
    assert(text.len == styles.len);
    u32 rows = min_u32(line_count(text), HOVER_ROWS_MAX);
    u32 max_width = min_u32(HOVER_COLS_MAX, cell_grid_cols(pen->grid));
    u32 width = min_u32(hover_content_width(pen, text, hover.scroll, rows) + 2U, max_width);
    u16 top = 0;
    if (!place_rows(pen->grid, cursor.row, rows, &top)) {
        return STATUS_OK;
    }
    u16 left = place_col(pen->grid, cursor.col, width);
    u64 pos = 0;
    u32 line_no = 0;
    ExecStatus status = STATUS_OK;
    while (status == STATUS_OK && pos <= text.len) {
        if (line_no >= hover.scroll + rows) {
            break;
        }
        u64 end = line_end_offset(text, pos);
        if (line_no >= hover.scroll) {
            u16 row = narrow_u16(static_cast(u32, top) + (line_no - hover.scroll));
            status = fill_row(pen, row, left, width);
            if (status == STATUS_OK) {
                StyledRunSpec run = {
                    .row = row,
                    .column = narrow_u16(static_cast(u32, left) + 1U),
                    .max_cols = width - 2U,
                    .text = slice_sub(text, pos, end),
                    .styles = slice_sub(styles, pos, end),
                };
                status = put_styled(workspace, pen, &run);
            }
        }
        line_no += 1U;
        pos = end + 1U;
    }
    return status;
}

/**
 * draws an item icon at the specified grid cell using Nerd Font or fallback glyphs.
 *
 * @param pen active drawing pen, must not be null.
 * @param row zero-based target row.
 * @param column zero-based target column.
 * @param icon icon identifier to render.
 * @param nerd true when Nerd Font single-cell glyphs are enabled.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus put_icon(
    const Pen* pen,
    u16 row,
    u16 column,
    IconId icon,
    bool nerd
) {
    ByteSlice text = icon_text(icon, nerd);
    if (nerd) {
        CellPutSpec put = {
            .row = row,
            .column = column,
            .cluster = text,
            .width = 1U,
            .style = {
                .foreground = pen->foreground,
                .background = pen->background,
                .attrs = 0U,
            },
        };
        return cell_grid_put(pen->grid, put);
    }
    ExecStatus status = STATUS_OK;
    TextRunSpec run = {
        .row = row,
        .column = column,
        .max_cols = 2U,
        .text = text,
        .foreground = pen->foreground,
        .attrs = 0U,
    };
    static_cast(void, put_text(pen, &run, &status));
    return status;
}

/**
 * draws a vertical scrollbar along the rightmost column of a popup box when needed.
 *
 * @param workspace active workspace providing theme colors, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param box popup geometry and scroll state, must not be null.
 * @param rows visible row count.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_scrollbar(
    const Workspace* workspace,
    const Pen* pen,
    const PopupBox* box,
    u32 rows
) {
    if (box->total <= rows) {
        return STATUS_OK;
    }
    u32 thumb = max_u32(1U, rows * rows / box->total);
    u32 span = rows - thumb;
    u32 last_scroll = box->total - rows;
    u32 thumb_top = 0U;
    if (span != 0U) {
        thumb_top = narrow_u32(static_cast(u64, box->scroll) * span / last_scroll);
    }
    u16 column = narrow_u16(static_cast(u32, box->left) + box->width - 1U);
    ExecStatus status = STATUS_OK;
    for (u32 offset = 0; status == STATUS_OK && offset < rows; offset += 1U) {
        bool on_thumb = offset >= thumb_top && offset < thumb_top + thumb;
        ThemeRole role = THEME_ROLE_PICKER_BORDER_FG;
        IconId icon = ICON_SCROLL_TRACK;
        if (on_thumb) {
            role = THEME_ROLE_PICKER_MATCH_FG;
            icon = ICON_SCROLL_THUMB;
        }
        CellPutSpec put = {
            .row = narrow_u16(static_cast(u32, box->top) + offset),
            .column = column,
            .cluster = icon_text(icon, box->nerd),
            .width = 1U,
            .style = {
                .foreground = theme_role_color(workspace->theme, role),
                .background = pen->background,
                .attrs = 0U,
            },
        };
        status = cell_grid_put(pen->grid, put);
    }
    return status;
}

/**
 * draws all visible rows of a completion or prompt popup and records hit regions.
 *
 * @param workspace active workspace providing theme colors, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param box popup geometry, selection, and hit map, must not be null.
 * @param rows array of visible row entries, must not be null when count > 0.
 * @param count number of visible rows to draw.
 * @return status ok on success, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus draw_rows(
    const Workspace* workspace,
    const Pen* pen,
    const PopupBox* box,
    const PopupRow* rows,
    u32 count
) {
    u32 bar_cols = 0U;
    if (box->total > count) {
        bar_cols = 1U;
    }
    u32 inner = box->width - 3U - bar_cols;
    ExecStatus status = STATUS_OK;
    for (u32 offset = 0; status == STATUS_OK && offset < count; offset += 1U) {
        bool selected = box->scroll + offset == box->selected;
        ThemeRole fg_role = THEME_ROLE_PICKER_FG;
        ThemeRole bg_role = THEME_ROLE_PICKER_BG;
        if (selected) {
            fg_role = THEME_ROLE_PICKER_SEL_FG;
            bg_role = THEME_ROLE_PICKER_SEL_BG;
        }
        Pen row_pen = *pen;
        row_pen.foreground = theme_role_color(workspace->theme, fg_role);
        row_pen.background = theme_role_color(workspace->theme, bg_role);
        u16 row = narrow_u16(static_cast(u32, box->top) + offset);
        status = fill_row(&row_pen, row, box->left, box->width);
        if (status == STATUS_OK) {
            ViewRect cells = {
                .x = box->left,
                .y = row,
                .w = narrow_u16(box->width),
                .h = 1U,
            };
            status = hit_map_push(box->hits, cells, box->hit_kind, box->scroll + offset);
        }
        if (status == STATUS_OK) {
            u16 icon_col = narrow_u16(static_cast(u32, box->left) + 1U);
            status = put_icon(&row_pen, row, icon_col, rows[offset].icon, box->nerd);
        }
        u32 used = 0;
        if (status == STATUS_OK) {
            TextRunSpec label_run = {
                .row = row,
                .column = narrow_u16(static_cast(u32, box->left) + 3U),
                .max_cols = min_u32(COMP_LABEL_COLS_MAX, inner),
                .text = rows[offset].label,
                .foreground = row_pen.foreground,
                .attrs = 0U,
            };
            used = put_text(&row_pen, &label_run, &status);
        }
        bool show_detail = status == STATUS_OK && rows[offset].detail.len > 0;
        if (show_detail && used + 4U < inner) {
            u32 at = 3U + used + 1U;
            TextRunSpec detail_run = {
                .row = row,
                .column = narrow_u16(static_cast(u32, box->left) + at),
                .max_cols = inner - used - 1U,
                .text = rows[offset].detail,
                .foreground = row_pen.foreground,
                .attrs = CELL_ATTR_DIM,
            };
            static_cast(void, put_text(&row_pen, &detail_run, &status));
        }
    }
    if (status == STATUS_OK) {
        return draw_scrollbar(workspace, pen, box, count);
    }
    return status;
}

/**
 * selects the icon for a completion item based on its source and kind.
 *
 * @param comp completion state holding backing strings, must not be null.
 * @param item completion item to inspect, must not be null.
 * @param nerd true when Nerd Font icons are enabled.
 * @return icon identifier for the item.
 */
[[nodiscard]] static IconId item_icon(const CompState* comp, const CompItem* item, bool nerd) {
    switch (item->source) {
    case COMP_SRC_WORD:
        return ICON_COMP_TEXT;
    case COMP_SRC_PATH:
        if ((item->flags & COMP_FLAG_DIR) != 0) {
            return ICON_FOLDER_CLOSED;
        }
        if (nerd) {
            return icon_for_path(comp_string(comp, item->filter_off, item->filter_len));
        }
        return ICON_FILE_GENERIC;
    case COMP_SRC_LSP:
        if (item->kind < sizeof(KIND_ICONS) / sizeof(KIND_ICONS[0])) {
            return KIND_ICONS[item->kind];
        }
        return ICON_COMP_TEXT;
    }
    return ICON_COMP_TEXT;
}

/**
 * renders the insert-mode completion popup next to the cursor cell.
 *
 * @param workspace active workspace, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param cursor cursor cell coordinates.
 * @param hits hit map receiving HIT_POPUP_ITEM regions.
 * @return status ok on success, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus render_completion(
    const Workspace* workspace,
    const Pen* pen,
    RenderCursor cursor,
    HitMap* hits
) {
    const CompState* comp = &workspace->comp;
    u64 total = comp_match_count(comp);
    u32 count = narrow_u32(min_u64(total, COMP_ROWS));
    u16 top = 0;
    if (count == 0 || !place_rows(pen->grid, cursor.row, count, &top)) {
        return STATUS_OK;
    }
    u32 width = min_u32(COMP_COLS_MAX, cell_grid_cols(pen->grid));
    if (width < 8U) {
        return STATUS_OK;
    }
    bool nerd = workspace->options.ui.icons;
    PopupBox box = {
        .top = top,
        .left = place_col(pen->grid, cursor.col, width),
        .width = width,
        .total = narrow_u32(total),
        .scroll = comp->scroll,
        .selected = comp->selected,
        .hits = hits,
        .hit_kind = HIT_POPUP_ITEM,
        .nerd = nerd,
    };
    PopupRow rows[COMP_ROWS];
    const CompItem* items = comp_items(comp);
    const CompMatch* matches = comp_matches(comp);
    for (u32 offset = 0; offset < count; offset += 1U) {
        const CompItem* item = &items[matches[comp->scroll + offset].item];
        rows[offset] = (PopupRow){
            .label = comp_string(comp, item->label_off, item->label_len),
            .detail = comp_string(comp, item->detail_off, item->detail_len),
            .icon = item_icon(comp, item, nerd),
        };
    }
    return draw_rows(workspace, pen, &box, rows, count);
}

/**
 * renders the single-line LSP signature help popup above or below the cursor.
 *
 * @param workspace active workspace, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param cursor cursor cell coordinates.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus render_signature(
    const Workspace* workspace,
    const Pen* pen,
    RenderCursor cursor
) {
    LspSignatureView sig = lsp_ui_signature(workspace->lspui);
    ByteSlice text = sig.text;
    u32 width = min_u32(text_cols(pen, text) + 2U, cell_grid_cols(pen->grid));
    u16 row = 0U;
    if (cursor.row > 0) {
        row = narrow_u16(static_cast(u32, cursor.row) - 1U);
    } else {
        row = narrow_u16(static_cast(u32, cursor.row) + 1U);
    }
    if (row >= cell_grid_rows(pen->grid)) {
        return STATUS_OK;
    }
    u16 left = place_col(pen->grid, cursor.col, width);
    ExecStatus status = fill_row(pen, row, left, width);
    u32 hl_start = min_u32(sig.hl_start, narrow_u32(text.len));
    u32 hl_end = min_u32(max_u32(sig.hl_end, hl_start), narrow_u32(text.len));
    u32 column = 1U;
    ByteSlice parts[3] = {
        slice_take(text, hl_start),
        slice_sub(text, hl_start, hl_end),
        slice_drop(text, hl_end),
    };
    for (u32 i = 0; status == STATUS_OK && i < 3U; i += 1U) {
        bool hot = i == 1U;
        u32 max_cols = 0U;
        if (width > column) {
            max_cols = width - column - 1U;
        }
        CellColor foreground = pen->foreground;
        u8 attrs = 0U;
        if (hot) {
            foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_MATCH_FG);
            attrs = static_cast(u8, CELL_ATTR_BOLD | CELL_ATTR_UNDERLINE);
        }
        TextRunSpec run = {
            .row = row,
            .column = narrow_u16(static_cast(u32, left) + column),
            .max_cols = max_cols,
            .text = parts[i],
            .foreground = foreground,
            .attrs = attrs,
        };
        column += put_text(pen, &run, &status);
    }
    return status;
}

/**
 * returns the length-prefixed prompt candidate slice at the requested index.
 *
 * @param cands packed candidate buffer, must not be null.
 * @param index zero-based candidate index required to be in bounds.
 * @return byte slice viewing the candidate text.
 */
[[nodiscard]] static ByteSlice prompt_candidate(const ByteBuffer* cands, u32 index) {
    const u8* data = byte_buffer_data(cands);
    u64 off = 0;
    for (u32 i = 0;; i += 1U) {
        u32 len = 0;
        core_memcpy(&len, data + off, static_cast(u64, sizeof(len)));
        off += sizeof(len);
        if (i == index) {
            return slice_from_parts(data + off, len);
        }
        off += len;
    }
}

/**
 * selects an icon for a command prompt completion candidate.
 *
 * @param text candidate text slice.
 * @param command true when completing a command name rather than an argument.
 * @param nerd true when Nerd Font icons are enabled.
 * @return icon identifier for the candidate.
 */
[[nodiscard]] static IconId prompt_icon(ByteSlice text, bool command, bool nerd) {
    if (command) {
        return ICON_COMP_FUNCTION;
    }
    if (text.len > 0 && text.ptr[text.len - 1U] == '/') {
        return ICON_FOLDER_CLOSED;
    }
    u64 dot = 0;
    bool has_dot = slice_find_byte(text, '.', &dot) && dot > 0;
    bool has_slash = slice_find_byte(text, '/', &dot);
    if (has_dot || has_slash) {
        if (nerd) {
            return icon_for_path(text);
        }
        return ICON_FILE_GENERIC;
    }
    return ICON_COMP_TEXT;
}

/**
 * reports whether the prompt prefix before the active token contains only
 * whitespace or colons, indicating command-name completion.
 *
 * @param typed prompt text preceding the completion token.
 * @return true when completing a command name.
 */
[[nodiscard]] static bool is_command_prefix(ByteSlice typed) {
    for (u64 i = 0; i < typed.len; i += 1U) {
        u8 ch = typed.ptr[i];
        bool is_space = ch == ' ' || ch == '\t';
        if (!is_space && ch != ':') {
            return false;
        }
    }
    return true;
}

/**
 * renders the command prompt completion popup above the prompt line when visible.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param hits hit map receiving HIT_PROMPT_ITEM regions.
 * @return status ok on success, or a grid or hit-map error.
 */
[[nodiscard]] ExecStatus popup_render_prompt(
    const Workspace* workspace,
    CellGrid* grid,
    HitMap* hits
) {
    u16 grid_rows = cell_grid_rows(grid);
    u16 grid_cols = cell_grid_cols(grid);
    if (!ex_popup_visible(workspace) || grid_rows < 2U) {
        return STATUS_OK;
    }
    u32 total = workspace->prompt.cand_count;
    u32 prompt_row = static_cast(u32, grid_rows) - 1U;
    u32 count = min_u32(min_u32(total, COMP_ROWS), prompt_row);
    u32 selected = UINT32_MAX;
    if (workspace->prompt.completing) {
        selected = workspace->prompt.match_idx;
    }
    u32 scroll = 0U;
    if (selected != UINT32_MAX && selected >= count) {
        scroll = selected + 1U - count;
    }
    Pen pen = {
        .grid = grid,
        .foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BG),
        .width_mode = ws_focused_view_const(workspace)->cfg.width_mode,
    };
    bool nerd = workspace->options.ui.icons;
    ByteSlice typed =
        slice_from_parts(byte_buffer_data(workspace->prompt.text), workspace->prompt.cand_token);
    bool command = is_command_prefix(typed);
    PopupRow rows[COMP_ROWS];
    u32 widest = 0;
    for (u32 offset = 0; offset < count; offset += 1U) {
        ByteSlice text = prompt_candidate(workspace->prompt.cands, scroll + offset);
        rows[offset] = (PopupRow){
            .label = text,
            .icon = prompt_icon(text, command, nerd),
        };
        widest = max_u32(widest, text_cols(&pen, text));
    }
    u32 bar_cols = 0U;
    if (total > count) {
        bar_cols = 1U;
    }
    u32 width = widest + 4U + bar_cols;
    width = min_u32(max_u32(width, PROMPT_POPUP_COLS_MIN), min_u32(COMP_COLS_MAX, grid_cols));
    if (width < 8U) {
        return STATUS_OK;
    }
    u16 want_col = narrow_u16(min_u32(1U + workspace->prompt.cand_token, UINT16_MAX));
    PopupBox box = {
        .top = narrow_u16(prompt_row - count),
        .left = place_col(grid, want_col, width),
        .width = width,
        .total = total,
        .scroll = scroll,
        .selected = selected,
        .hits = hits,
        .hit_kind = HIT_PROMPT_ITEM,
        .nerd = nerd,
    };
    return draw_rows(workspace, &pen, &box, rows, count);
}

/**
 * renders open hover, completion, and signature popups near the cursor cell.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @param hits hit map receiving HIT_POPUP_ITEM regions.
 * @return status ok on success, or a grid or hit-map error.
 */
[[nodiscard]] ExecStatus popup_render(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor,
    HitMap* hits
) {
    if (!cursor.visible || workspace->mode == MODE_PICKER) {
        return STATUS_OK;
    }
    if (workspace->mode == MODE_COMMAND) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(workspace);
    Pen pen = {
        .grid = grid,
        .foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BG),
        .width_mode = view->cfg.width_mode,
    };
    ExecStatus status = STATUS_OK;
    if (lsp_ui_signature_open(workspace->lspui)) {
        status = render_signature(workspace, &pen, cursor);
    }
    if (status == STATUS_OK && workspace->comp.open) {
        if (workspace->mode == MODE_INSERT) {
            status = render_completion(workspace, &pen, cursor, hits);
        }
    }
    if (status == STATUS_OK && lsp_ui_hover_open(workspace->lspui)) {
        status = render_hover(workspace, &pen, cursor);
    }
    return status;
}

/**
 * draws text clipped to max_cols display columns, appending an ellipsis when truncated.
 *
 * stops early if spec->max_cols is zero or *status is non-OK.
 *
 * @param pen active drawing pen, must not be null.
 * @param spec placement, clipping limit, text, and style, must not be null.
 * @param status in/out grid write status, must not be null.
 * @return number of display columns written.
 */
static u32 put_text_ellipsis(const Pen* pen, const TextRunSpec* spec, ExecStatus* status) {
    if (spec->max_cols == 0 || *status != STATUS_OK) {
        return 0U;
    }
    if (text_cols(pen, spec->text) <= spec->max_cols) {
        return put_text(pen, spec, status);
    }
    ByteSlice dots = SLICE_LIT("\xE2\x80\xA6");
    CellStyle style = {
        .foreground = spec->foreground,
        .background = pen->background,
        .attrs = spec->attrs,
    };
    if (spec->max_cols == 1U) {
        CellPutSpec put = {
            .row = spec->row,
            .column = spec->column,
            .cluster = dots,
            .width = 1U,
            .style = style,
        };
        *status = cell_grid_put(pen->grid, put);
        return 1U;
    }
    TextRunSpec trimmed = *spec;
    trimmed.max_cols = spec->max_cols - 1U;
    u32 used = put_text(pen, &trimmed, status);
    if (*status == STATUS_OK) {
        CellPutSpec put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->column) + used),
            .cluster = dots,
            .width = 1U,
            .style = style,
        };
        *status = cell_grid_put(pen->grid, put);
        used += 1U;
    }
    return used;
}

/**
 * maps a pending prefix state to its keymap identifier and popup title.
 *
 * @param kind pending input state.
 * @param out_map output receiving the matching keymap id, must not be null.
 * @param out_title output receiving the popup title slice, must not be null.
 * @return true when kind represents a which-key prefix map.
 */
[[nodiscard]] static bool which_key_prefix_info(
    PendingKind kind,
    KeymapId* out_map,
    ByteSlice* out_title
) {
    switch (kind) {
    case PENDING_GOTO:
        *out_map = KEYMAP_GOTO;
        *out_title = SLICE_LIT("goto");
        return true;
    case PENDING_MATCH:
        *out_map = KEYMAP_MATCH;
        *out_title = SLICE_LIT("match");
        return true;
    case PENDING_SPACE:
        *out_map = KEYMAP_SPACE;
        *out_title = SLICE_LIT("space");
        return true;
    case PENDING_WINDOW:
        *out_map = KEYMAP_WINDOW;
        *out_title = SLICE_LIT("window");
        return true;
    case PENDING_NEXT:
        *out_map = KEYMAP_NEXT;
        *out_title = SLICE_LIT("next");
        return true;
    case PENDING_PREV:
        *out_map = KEYMAP_PREV;
        *out_title = SLICE_LIT("prev");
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

/**
 * formats the description string for a key binding, prefixing ex commands with ':'.
 *
 * @param keymap keymap owning command strings, must not be null.
 * @param binding key binding to describe, must not be null.
 * @param scratch arena used when prepending ':', must not be null.
 * @param out output slice receiving the description, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_binding_desc(
    const Keymap* keymap,
    const KeyBinding* binding,
    Arena* scratch,
    ByteSlice* out
) {
    if (binding->action != ACT_EX_COMMAND) {
        *out = keymap_action_desc(binding->action);
        return STATUS_OK;
    }
    ByteSlice cmd = keymap_binding_command(keymap, binding);
    if (cmd.len > 0 && cmd.ptr[0] == ':') {
        *out = cmd;
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(scratch, cmd.len + 1U, 1U, &raw));
    u8* dst = raw;
    dst[0] = ':';
    if (cmd.len > 0) {
        core_memcpy(dst + 1U, cmd.ptr, cmd.len);
    }
    *out = slice_from_parts(dst, cmd.len + 1U);
    return STATUS_OK;
}

/**
 * formats a combined plain/ctrl key chord label such as "x/C-x" into the arena.
 *
 * @param plain unmodified key chord.
 * @param scratch arena receiving the formatted copy, must not be null.
 * @param out output slice receiving the label, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_chord_pair(KeyChord plain, Arena* scratch, ByteSlice* out) {
    u8 buf[WK_CHORD_MAX * 2U + 4U];
    u32 buf_cap = static_cast(u32, sizeof(buf));
    u32 len = keymap_format_chord(plain, buf, WK_CHORD_MAX);
    ByteSlice sep = SLICE_LIT("/C-");
    if (len + sep.len <= buf_cap) {
        core_memcpy(buf + len, sep.ptr, sep.len);
        len += narrow_u32(sep.len);
    }
    len += keymap_format_chord(plain, buf + len, buf_cap - len);
    return arena_copy_slice(scratch, slice_from_parts(buf, len), out);
}

/**
 * tests whether a binding targets the same action (and command text) as an entry.
 *
 * @param entry existing which-key entry, must not be null.
 * @param binding candidate key binding, must not be null.
 * @param desc formatted description of binding.
 * @return true when both resolve to the same target.
 */
[[nodiscard]] static bool same_binding_target(
    const WhichKeyEntry* entry,
    const KeyBinding* binding,
    ByteSlice desc
) {
    if (entry->action != binding->action) {
        return false;
    }
    if (binding->action == ACT_EX_COMMAND) {
        return slice_eq(entry->desc, desc);
    }
    return true;
}

/**
 * counts non-empty bindings belonging to the requested keymap.
 *
 * @param keymap source keymap, must not be null.
 * @param map target keymap identifier.
 * @return number of active bindings in map.
 */
[[nodiscard]] static u32 count_prefix_bindings(const Keymap* keymap, KeymapId map) {
    u64 total = keymap_count(keymap);
    u32 cap = 0U;
    for (u64 i = 0; i < total; i += 1U) {
        KeyBinding binding = { 0 };
        if (!keymap_binding_at(keymap, i, &binding)) {
            continue;
        }
        if (binding.map == map && binding.action != ACT_NONE) {
            cap += 1U;
        }
    }
    return cap;
}

/**
 * updates an existing which-key entry when a duplicate binding shares its target.
 *
 * combines plain and ctrl variants of the same codepoint into "k/C-k", and
 * prefers an unmodified chord over a modified chord.
 *
 * @param existing entry to update in place, must not be null.
 * @param binding duplicate key binding, must not be null.
 * @param scratch arena used for formatted key labels, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus merge_prefix_duplicate(
    WhichKeyEntry* existing,
    const KeyBinding* binding,
    Arena* scratch
) {
    if (existing->combined) {
        return STATUS_OK;
    }
    bool both_cp = existing->chord.code == KEY_CODEPOINT && binding->chord.code == KEY_CODEPOINT;
    bool same_cp = both_cp && existing->chord.codepoint == binding->chord.codepoint;
    if (same_cp) {
        if (existing->chord.mods == 0 && binding->chord.mods == KEY_MOD_CTRL) {
            TRY(format_chord_pair(existing->chord, scratch, &existing->key));
            existing->combined = true;
            return STATUS_OK;
        }
        if (existing->chord.mods == KEY_MOD_CTRL && binding->chord.mods == 0) {
            TRY(format_chord_pair(binding->chord, scratch, &existing->key));
            existing->chord = binding->chord;
            existing->combined = true;
            return STATUS_OK;
        }
    }
    if (existing->chord.mods != 0 && binding->chord.mods == 0) {
        u8 buf[WK_CHORD_MAX];
        u32 len = keymap_format_chord(binding->chord, buf, WK_CHORD_MAX);
        TRY(arena_copy_slice(scratch, slice_from_parts(buf, len), &existing->key));
        existing->chord = binding->chord;
    }
    return STATUS_OK;
}

/**
 * adds a prefix binding to the list, merging it with any matching target entry.
 *
 * @param keymap source keymap owning command strings, must not be null.
 * @param binding binding to insert or merge, must not be null.
 * @param scratch arena used for formatted strings, must not be null.
 * @param list output entry list with preallocated capacity, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus add_prefix_entry(
    const Keymap* keymap,
    const KeyBinding* binding,
    Arena* scratch,
    PrefixList* list
) {
    ByteSlice desc = slice_empty();
    TRY(format_binding_desc(keymap, binding, scratch, &desc));
    for (u32 j = 0; j < list->count; j += 1U) {
        if (same_binding_target(&list->entries[j], binding, desc)) {
            return merge_prefix_duplicate(&list->entries[j], binding, scratch);
        }
    }
    u8 buf[WK_CHORD_MAX];
    u32 len = keymap_format_chord(binding->chord, buf, WK_CHORD_MAX);
    ByteSlice key = slice_empty();
    TRY(arena_copy_slice(scratch, slice_from_parts(buf, len), &key));
    list->entries[list->count] = (WhichKeyEntry){
        .key = key,
        .desc = desc,
        .chord = binding->chord,
        .action = binding->action,
        .combined = false,
    };
    list->count += 1U;
    return STATUS_OK;
}

/**
 * collects deduplicated which-key entries for the specified prefix keymap.
 *
 * @param workspace active workspace, must not be null.
 * @param map prefix keymap identifier.
 * @param scratch arena holding allocated entries and labels, must not be null.
 * @param out_list output receiving entries pointer and count, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus collect_prefix_entries(
    const Workspace* workspace,
    KeymapId map,
    Arena* scratch,
    PrefixList* out_list
) {
    *out_list = (PrefixList){ .entries = nullptr, .count = 0U };
    u32 cap = count_prefix_bindings(&workspace->keymap, map);
    if (cap == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    u64 bytes = static_cast(u64, cap) * static_cast(u64, sizeof(WhichKeyEntry));
    TRY(arena_alloc(scratch, bytes, 8U, &raw));
    PrefixList list = { .entries = raw, .count = 0U };
    u64 total = keymap_count(&workspace->keymap);
    for (u64 i = 0; i < total; i += 1U) {
        KeyBinding binding = { 0 };
        if (!keymap_binding_at(&workspace->keymap, i, &binding)) {
            continue;
        }
        if (binding.map != map || binding.action == ACT_NONE) {
            continue;
        }
        TRY(add_prefix_entry(&workspace->keymap, &binding, scratch, &list));
    }
    *out_list = list;
    return STATUS_OK;
}

/**
 * returns the escape letter representing newline, tab, or carriage return.
 *
 * @param codepoint whitespace control codepoint ('\n', '\t', or '\r').
 * @return ASCII escape suffix byte ('n', 't', or 'r').
 */
[[nodiscard]] static u8 escape_letter(u32 codepoint) {
    if (codepoint == '\n') {
        return 'n';
    }
    if (codepoint == '\t') {
        return 't';
    }
    return 'r';
}

/**
 * escapes a register preview slice for single-line which-key display.
 *
 * @param raw raw preview bytes.
 * @param scratch arena receiving the escaped copy, must not be null.
 * @param out output slice receiving the escaped preview, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus escape_reg_preview(ByteSlice raw, Arena* scratch, ByteSlice* out) {
    u8 buf[WK_REG_PREVIEW_BYTES];
    u32 len = 0;
    u64 off = 0;
    while (off < raw.len && len < WK_REG_PREVIEW_BYTES) {
        TextToken token = { 0 };
        bool ok = utf8_decode_next(raw, off, &token);
        assert(ok);
        static_cast(void, ok);
        bool is_ws_ctrl = token.codepoint == '\n' || token.codepoint == '\t';
        bool is_escaped = is_ws_ctrl || token.codepoint == '\r';
        if (token.is_raw_byte) {
            is_escaped = false;
        }
        bool is_ctrl = token.codepoint < 0x20U || token.codepoint == 0x7FU;
        if (is_escaped) {
            if (len + 2U > WK_REG_PREVIEW_BYTES) {
                break;
            }
            buf[len] = '\\';
            buf[len + 1U] = escape_letter(token.codepoint);
            len += 2U;
        } else if (token.is_raw_byte || is_ctrl) {
            buf[len] = '?';
            len += 1U;
        } else {
            if (len + token.byte_len > WK_REG_PREVIEW_BYTES) {
                break;
            }
            core_memcpy(buf + len, raw.ptr + off, token.byte_len);
            len += token.byte_len;
        }
        off += token.byte_len;
    }
    return arena_copy_slice(scratch, slice_from_parts(buf, len), out);
}

/**
 * collects which-key entries for all currently populated registers.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch arena holding allocated entries and previews, must not be null.
 * @param out_list output receiving entries pointer and count, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus collect_register_entries(
    const Workspace* workspace,
    Arena* scratch,
    PrefixList* out_list
) {
    *out_list = (PrefixList){ .entries = nullptr, .count = 0U };
    void* raw = nullptr;
    u64 bytes = static_cast(u64, REG_COUNT) * static_cast(u64, sizeof(WhichKeyEntry));
    TRY(arena_alloc(scratch, bytes, 8U, &raw));
    WhichKeyEntry* entries = raw;
    RegId order[REG_COUNT];
    order[0] = REG_DEFAULT;
    order[1] = REG_CLIPBOARD;
    order[2] = REG_SEARCH;
    for (u8 i = 1U; i <= 26U; i += 1U) {
        order[2U + i] = (RegId){ .raw = i };
    }
    u32 count = 0;
    for (u32 i = 0; i < REG_COUNT; i += 1U) {
        RegId id = order[i];
        if (!reg_is_populated(&workspace->regs, id)) {
            continue;
        }
        u8 ch = reg_to_char(id);
        ByteSlice key = slice_empty();
        TRY(arena_copy_slice(scratch, slice_from_parts(&ch, 1U), &key));
        ByteSlice desc = slice_empty();
        TRY(escape_reg_preview(reg_slot_preview(&workspace->regs, id), scratch, &desc));
        entries[count] = (WhichKeyEntry){ .key = key, .desc = desc };
        count += 1U;
    }
    *out_list = (PrefixList){ .entries = entries, .count = count };
    return STATUS_OK;
}

/**
 * draws a horizontal box border line with left and right corner glyphs.
 *
 * @param grid target cell grid, must not be null.
 * @param spec row, horizontal span, corner glyphs, and colors, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_box_hline(CellGrid* grid, const BoxHLineSpec* spec) {
    ByteSlice hbar = SLICE_LIT("\xE2\x94\x80");
    CellStyle style = {
        .foreground = spec->foreground,
        .background = spec->background,
        .attrs = 0U,
    };
    CellPutSpec left_put = {
        .row = spec->row,
        .column = spec->x,
        .cluster = slice_from_cstr(spec->left),
        .width = 1U,
        .style = style,
    };
    ExecStatus status = cell_grid_put(grid, left_put);
    for (u32 offset = 1U; status == STATUS_OK && offset + 1U < spec->width; offset += 1U) {
        CellPutSpec mid_put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->x) + offset),
            .cluster = hbar,
            .width = 1U,
            .style = style,
        };
        status = cell_grid_put(grid, mid_put);
    }
    if (status == STATUS_OK) {
        CellPutSpec right_put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->x) + spec->width - 1U),
            .cluster = slice_from_cstr(spec->right),
            .width = 1U,
            .style = style,
        };
        status = cell_grid_put(grid, right_put);
    }
    return status;
}

/**
 * chooses the column count for a which-key box based on item count and space.
 *
 * @param count number of entries to lay out.
 * @param max_rows maximum interior rows available.
 * @param avail_w available box width in columns.
 * @return column count in the range 1 through WK_COLS_MAX.
 */
[[nodiscard]] static u32 choose_which_key_cols(u32 count, u32 max_rows, u32 avail_w) {
    u32 min_cols = 1U;
    if (count > max_rows) {
        min_cols = min_u32((count + max_rows - 1U) / max_rows, WK_COLS_MAX);
    }
    if (count > 12U && avail_w >= 86U) {
        return WK_COLS_MAX;
    }
    if (count > 6U && avail_w >= 54U) {
        if (min_cols < 2U) {
            return 2U;
        }
    }
    return min_cols;
}

/**
 * computes box geometry and column widths for a which-key popup.
 *
 * @param workspace active workspace providing chrome row bounds, must not be null.
 * @param pen active drawing pen, must not be null.
 * @param content title, entries, and empty hint, must not be null.
 * @param layout output geometry populated when visible, must not be null.
 * @return true when the popup has space and content to render.
 */
[[nodiscard]] static bool compute_which_key_layout(
    const Workspace* workspace,
    const Pen* pen,
    const WhichKeyContent* content,
    WhichKeyLayout* layout
) {
    u16 grid_rows = cell_grid_rows(pen->grid);
    u16 grid_cols = cell_grid_cols(pen->grid);
    u32 reserved = workspace->reserved_rows;
    u32 bottom_limit = 0U;
    if (grid_rows > reserved + 1U) {
        bottom_limit = static_cast(u32, grid_rows) - reserved - 1U;
    }
    u32 top_limit = min_u32(static_cast(u32, workspace->top_rows), bottom_limit);
    u32 avail_h = bottom_limit - top_limit;
    u32 margin_x = 0U;
    if (grid_cols >= 44U) {
        margin_x = 1U;
    }
    u32 avail_w = 0U;
    if (grid_cols > margin_x * 2U) {
        avail_w = static_cast(u32, grid_cols) - margin_x * 2U;
    }
    if (avail_h < 3U || avail_w < 10U) {
        return false;
    }
    if (content->count == 0 && content->empty_hint.len == 0) {
        return false;
    }
    u32 title_cols = text_cols(pen, content->title);
    u32 min_box_w = min_u32(avail_w, max_u32(title_cols + 6U, 16U));
    u32 max_rows = avail_h - 2U;
    WhichKeyLayout geom = {
        .num_cols = 1U,
        .rows_n = 1U,
        .box_w = min_box_w,
    };
    if (content->count == 0) {
        u32 hint_cols = text_cols(pen, content->empty_hint);
        geom.box_w = min_u32(avail_w, max_u32(min_box_w, hint_cols + 4U));
    } else {
        u32 max_desc = 0U;
        for (u32 i = 0; i < content->count; i += 1U) {
            u32 key_w = min_u32(text_cols(pen, content->entries[i].key), WK_KEY_COLS_MAX);
            u32 desc_w = min_u32(text_cols(pen, content->entries[i].desc), WK_DESC_COLS_MAX);
            geom.max_key = max_u32(geom.max_key, key_w);
            max_desc = max_u32(max_desc, desc_w);
        }
        geom.num_cols = choose_which_key_cols(content->count, max_rows, avail_w);
        geom.rows_n = min_u32((content->count + geom.num_cols - 1U) / geom.num_cols, max_rows);
        u32 overhead = 4U + (geom.num_cols - 1U) * 2U;
        u32 max_cw = 1U;
        if (avail_w > overhead) {
            max_cw = (avail_w - overhead) / geom.num_cols;
        }
        geom.col_w = min_u32(geom.max_key + 2U + max_desc, max_cw);
        geom.box_w = min_u32(avail_w, max_u32(min_box_w, overhead + geom.num_cols * geom.col_w));
    }
    geom.box_h = geom.rows_n + 2U;
    geom.box_y = narrow_u16(bottom_limit - geom.box_h);
    u16 right_edge = narrow_u16(static_cast(u32, grid_cols) - margin_x);
    if (right_edge >= geom.box_w) {
        geom.box_x = narrow_u16(static_cast(u32, right_edge) - geom.box_w);
    }
    *layout = geom;
    return true;
}

/**
 * draws the top border and padded title label of a which-key box.
 *
 * @param draw drawing context holding pen, layout, content, and colors, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_which_key_header(const WhichKeyDrawCtx* draw) {
    const Pen* pen = draw->pen;
    const WhichKeyLayout* layout = draw->layout;
    BoxHLineSpec top = {
        .row = layout->box_y,
        .x = layout->box_x,
        .width = layout->box_w,
        .left = "\xE2\x94\x8C",
        .right = "\xE2\x94\x90",
        .foreground = draw->border_fg,
        .background = pen->background,
    };
    ExecStatus status = draw_box_hline(pen->grid, &top);
    bool show_title = status == STATUS_OK && layout->box_w >= 6U;
    if (!show_title || draw->content->title.len == 0) {
        return status;
    }
    ByteSlice space = SLICE_LIT(" ");
    CellStyle key_style = {
        .foreground = draw->key_fg,
        .background = pen->background,
        .attrs = 0U,
    };
    CellPutSpec lead = {
        .row = layout->box_y,
        .column = narrow_u16(static_cast(u32, layout->box_x) + 2U),
        .cluster = space,
        .width = 1U,
        .style = key_style,
    };
    status = cell_grid_put(pen->grid, lead);
    TextRunSpec title_run = {
        .row = layout->box_y,
        .column = narrow_u16(static_cast(u32, layout->box_x) + 3U),
        .max_cols = layout->box_w - 6U,
        .text = draw->content->title,
        .foreground = draw->key_fg,
        .attrs = CELL_ATTR_BOLD,
    };
    u32 used = put_text(pen, &title_run, &status);
    if (status == STATUS_OK && 3U + used + 1U < layout->box_w) {
        CellPutSpec trail = {
            .row = layout->box_y,
            .column = narrow_u16(static_cast(u32, layout->box_x) + 3U + used),
            .cluster = space,
            .width = 1U,
            .style = key_style,
        };
        status = cell_grid_put(pen->grid, trail);
    }
    return status;
}

/**
 * draws all entry columns belonging to one interior row of a which-key box.
 *
 * @param draw drawing context holding pen, layout, content, and colors, must not be null.
 * @param row grid row coordinate.
 * @param row_index zero-based interior row index.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_which_key_row_items(
    const WhichKeyDrawCtx* draw,
    u16 row,
    u32 row_index
) {
    const Pen* pen = draw->pen;
    const WhichKeyLayout* layout = draw->layout;
    const WhichKeyContent* content = draw->content;
    ExecStatus status = STATUS_OK;
    for (u32 col_idx = 0; status == STATUS_OK && col_idx < layout->num_cols; col_idx += 1U) {
        u32 idx = row_index * layout->num_cols + col_idx;
        if (idx >= content->count) {
            break;
        }
        u16 cx = narrow_u16(static_cast(u32, layout->box_x) + 2U + col_idx * (layout->col_w + 2U));
        TextRunSpec key_run = {
            .row = row,
            .column = cx,
            .max_cols = min_u32(layout->max_key, layout->col_w),
            .text = content->entries[idx].key,
            .foreground = draw->key_fg,
            .attrs = CELL_ATTR_BOLD,
        };
        static_cast(void, put_text_ellipsis(pen, &key_run, &status));
        u32 desc_off = layout->max_key + 2U;
        if (status == STATUS_OK && layout->col_w > desc_off) {
            TextRunSpec desc_run = {
                .row = row,
                .column = narrow_u16(static_cast(u32, cx) + desc_off),
                .max_cols = layout->col_w - desc_off,
                .text = content->entries[idx].desc,
                .foreground = pen->foreground,
                .attrs = 0U,
            };
            static_cast(void, put_text_ellipsis(pen, &desc_run, &status));
        }
    }
    return status;
}

/**
 * draws all interior rows, vertical borders, and entries of a which-key box.
 *
 * @param draw drawing context holding pen, layout, content, and colors, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_which_key_rows(const WhichKeyDrawCtx* draw) {
    const Pen* pen = draw->pen;
    const WhichKeyLayout* layout = draw->layout;
    const WhichKeyContent* content = draw->content;
    ByteSlice vbar = SLICE_LIT("\xE2\x94\x82");
    CellStyle vbar_style = {
        .foreground = draw->border_fg,
        .background = pen->background,
        .attrs = 0U,
    };
    ExecStatus status = STATUS_OK;
    for (u32 row_index = 0; status == STATUS_OK && row_index < layout->rows_n; row_index += 1U) {
        u16 row = narrow_u16(static_cast(u32, layout->box_y) + 1U + row_index);
        CellPutSpec left_bar = {
            .row = row,
            .column = layout->box_x,
            .cluster = vbar,
            .width = 1U,
            .style = vbar_style,
        };
        status = cell_grid_put(pen->grid, left_bar);
        if (status == STATUS_OK) {
            u16 fill_col = narrow_u16(static_cast(u32, layout->box_x) + 1U);
            status = fill_row(pen, row, fill_col, layout->box_w - 2U);
        }
        if (status == STATUS_OK && content->count == 0) {
            TextRunSpec hint_run = {
                .row = row,
                .column = narrow_u16(static_cast(u32, layout->box_x) + 2U),
                .max_cols = layout->box_w - 4U,
                .text = content->empty_hint,
                .foreground = pen->foreground,
                .attrs = CELL_ATTR_DIM,
            };
            static_cast(void, put_text_ellipsis(pen, &hint_run, &status));
        } else if (status == STATUS_OK) {
            status = draw_which_key_row_items(draw, row, row_index);
        }
        if (status == STATUS_OK) {
            CellPutSpec right_bar = {
                .row = row,
                .column = narrow_u16(static_cast(u32, layout->box_x) + layout->box_w - 1U),
                .cluster = vbar,
                .width = 1U,
                .style = vbar_style,
            };
            status = cell_grid_put(pen->grid, right_bar);
        }
    }
    return status;
}

/**
 * renders a framed which-key popup box anchored to the bottom-right corner.
 *
 * @param workspace active workspace providing theme and chrome bounds, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param content title, entries, and optional empty hint, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus render_which_key_box(
    const Workspace* workspace,
    const Pen* pen,
    const WhichKeyContent* content
) {
    WhichKeyLayout layout = { 0 };
    if (!compute_which_key_layout(workspace, pen, content, &layout)) {
        return STATUS_OK;
    }
    WhichKeyDrawCtx ctx = {
        .pen = pen,
        .layout = &layout,
        .content = content,
        .border_fg = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BORDER_FG),
        .key_fg = theme_role_color(workspace->theme, THEME_ROLE_PICKER_MATCH_FG),
    };
    ExecStatus status = draw_which_key_header(&ctx);
    if (status == STATUS_OK) {
        status = draw_which_key_rows(&ctx);
    }
    if (status == STATUS_OK) {
        BoxHLineSpec bottom = {
            .row = narrow_u16(static_cast(u32, layout.box_y) + layout.box_h - 1U),
            .x = layout.box_x,
            .width = layout.box_w,
            .left = "\xE2\x94\x94",
            .right = "\xE2\x94\x98",
            .foreground = ctx.border_fg,
            .background = pen->background,
        };
        status = draw_box_hline(pen->grid, &bottom);
    }
    return status;
}

/**
 * renders the which-key prefix or register preview popup when pending.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param scratch scratch arena rewound before returning, must not be null.
 * @return status ok on success, or an allocation or grid write error.
 */
[[nodiscard]] ExecStatus popup_render_which_key(
    const Workspace* workspace,
    CellGrid* grid,
    Arena* scratch
) {
    assert(workspace != nullptr);
    assert(grid != nullptr);
    assert(scratch != nullptr);
    if (!workspace->options.ui.which_key || workspace->tree.focused) {
        return STATUS_OK;
    }
    if (lsp_ui_hover_open(workspace->lspui)) {
        return STATUS_OK;
    }
    if (workspace->mode != MODE_NORMAL && workspace->mode != MODE_SELECT) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(workspace);
    Pen pen = {
        .grid = grid,
        .foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BG),
        .width_mode = view->cfg.width_mode,
    };
    ArenaMark mark = arena_mark(scratch);
    PrefixList list = { .entries = nullptr, .count = 0U };
    ExecStatus status = STATUS_OK;
    if (workspace->pending == PENDING_REGISTER) {
        status = collect_register_entries(workspace, scratch, &list);
        if (status == STATUS_OK) {
            WhichKeyContent content = {
                .title = SLICE_LIT("registers"),
                .entries = list.entries,
                .count = list.count,
                .empty_hint = SLICE_LIT("(no registers populated)"),
            };
            status = render_which_key_box(workspace, &pen, &content);
        }
        arena_rewind(scratch, mark);
        return status;
    }
    KeymapId map = KEYMAP_NORMAL;
    ByteSlice title = slice_empty();
    if (which_key_prefix_info(workspace->pending, &map, &title)) {
        status = collect_prefix_entries(workspace, map, scratch, &list);
        if (status == STATUS_OK) {
            WhichKeyContent content = {
                .title = title,
                .entries = list.entries,
                .count = list.count,
                .empty_hint = slice_empty(),
            };
            status = render_which_key_box(workspace, &pen, &content);
        }
    }
    arena_rewind(scratch, mark);
    return status;
}
