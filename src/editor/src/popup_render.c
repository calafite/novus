/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "popup_internal.h"

#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "comp_types.h"
#include "ex.h"
#include "lsp/markup.h"
#include "lsp/ui.h"
#include "term/grid.h"
#include "term/layout.h"
#include "ui/icons.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 HOVER_COLS_MAX = LSP_HOVER_WRAP_COLS + 2U;
static constexpr u32 COMP_COLS_MAX = 60;
static constexpr u32 COMP_LABEL_COLS_MAX = 36;
static constexpr u32 PROMPT_POPUP_COLS_MIN = 16;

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
        used += popup_put_text(pen, &run, &status);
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
            width = max_u32(width, popup_text_cols(pen, slice_sub(text, pos, end)));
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
    u32 rows = min_u32(popup_line_count(text), POPUP_HOVER_ROWS_MAX);
    u32 max_width = min_u32(HOVER_COLS_MAX, cell_grid_cols(pen->grid));
    u32 width = min_u32(hover_content_width(pen, text, hover.scroll, rows) + 2U, max_width);
    u16 top = 0;
    if (!popup_place_rows(pen->grid, cursor.row, rows, &top)) {
        return STATUS_OK;
    }
    u16 left = popup_place_col(pen->grid, cursor.col, width);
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
            status = popup_fill_row(pen, row, left, width);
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
    static_cast(void, popup_put_text(pen, &run, &status));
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
        status = popup_fill_row(&row_pen, row, box->left, box->width);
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
            used = popup_put_text(&row_pen, &label_run, &status);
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
            static_cast(void, popup_put_text(&row_pen, &detail_run, &status));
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
    case COMP_SRC_SNIPPET:
        return ICON_COMP_KEYWORD;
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
    if (count == 0 || !popup_place_rows(pen->grid, cursor.row, count, &top)) {
        return STATUS_OK;
    }
    u32 width = min_u32(COMP_COLS_MAX, cell_grid_cols(pen->grid));
    if (width < 8U) {
        return STATUS_OK;
    }
    bool nerd = workspace->options.ui.icons;
    PopupBox box = {
        .top = top,
        .left = popup_place_col(pen->grid, cursor.col, width),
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
    u32 width = min_u32(popup_text_cols(pen, text) + 2U, cell_grid_cols(pen->grid));
    u16 row = 0U;
    if (cursor.row > 0) {
        row = narrow_u16(static_cast(u32, cursor.row) - 1U);
    } else {
        row = narrow_u16(static_cast(u32, cursor.row) + 1U);
    }
    if (row >= cell_grid_rows(pen->grid)) {
        return STATUS_OK;
    }
    u16 left = popup_place_col(pen->grid, cursor.col, width);
    ExecStatus status = popup_fill_row(pen, row, left, width);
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
        column += popup_put_text(pen, &run, &status);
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
        widest = max_u32(widest, popup_text_cols(&pen, text));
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
        .left = popup_place_col(grid, want_col, width),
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
 * build the default popup drawing pen for the focused view.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid, must not be null.
 * @return initialized popup drawing pen.
 */
[[nodiscard]] static Pen make_popup_pen(const Workspace* workspace, CellGrid* grid) {
    const View* view = ws_focused_view_const(workspace);
    return (Pen){
        .grid = grid,
        .foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BG),
        .width_mode = view->cfg.width_mode,
    };
}

/**
 * renders the active LSP hover popup near cursor when cursor is visible.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] ExecStatus popup_render_hover(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor
) {
    if (!cursor.visible || !lsp_ui_hover_open(workspace->lspui)) {
        return STATUS_OK;
    }
    Pen pen = make_popup_pen(workspace, grid);
    return render_hover(workspace, &pen, cursor);
}

/**
 * renders the insert-mode completion popup near cursor when cursor is visible.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @param hits hit map receiving HIT_POPUP_ITEM regions.
 * @return status ok on success, or a grid or hit-map error.
 */
[[nodiscard]] ExecStatus popup_render_completion(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor,
    HitMap* hits
) {
    if (!cursor.visible || workspace->modal.mode != MODE_INSERT) {
        return STATUS_OK;
    }
    if (!workspace->comp.open) {
        return STATUS_OK;
    }
    Pen pen = make_popup_pen(workspace, grid);
    return render_completion(workspace, &pen, cursor, hits);
}

/**
 * renders the LSP signature help popup near cursor when cursor is visible.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] ExecStatus popup_render_signature(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor
) {
    if (!cursor.visible || !lsp_ui_signature_open(workspace->lspui)) {
        return STATUS_OK;
    }
    Pen pen = make_popup_pen(workspace, grid);
    return render_signature(workspace, &pen, cursor);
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
    if (!cursor.visible || workspace->modal.mode == MODE_PICKER) {
        return STATUS_OK;
    }
    if (workspace->modal.mode == MODE_COMMAND) {
        return STATUS_OK;
    }
    Pen pen = make_popup_pen(workspace, grid);
    ExecStatus status = STATUS_OK;
    if (lsp_ui_signature_open(workspace->lspui)) {
        status = render_signature(workspace, &pen, cursor);
    }
    if (status == STATUS_OK && workspace->comp.open) {
        if (workspace->modal.mode == MODE_INSERT) {
            status = render_completion(workspace, &pen, cursor, hits);
        }
    }
    if (status == STATUS_OK && lsp_ui_hover_open(workspace->lspui)) {
        status = render_hover(workspace, &pen, cursor);
    }
    return status;
}
