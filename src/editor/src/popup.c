/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-29
 */
#include "popup.h"

#include "core/slice.h"
#include "core/types.h"
#include "complete.h"
#include "comp_accept.h"
#include "lsp/ui.h"
#include "popup_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "workspace_internal.h"

#include <assert.h>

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
 * handles key input while the hover popup is open.
 *
 * scrolls on navigation keys, closes on escape, and closes without consuming
 * on any other key so normal dispatch proceeds.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @return true when the hover popup consumed the key.
 */
bool popup_hover_key(Workspace* workspace, const KeyChord* chord) {
    LspHoverView hover = lsp_ui_hover(workspace->lspui);
    u32 lines = popup_line_count(hover.text);
    u32 page = POPUP_HOVER_ROWS_MAX / 2U;
    u32 last = 0U;
    if (lines > POPUP_HOVER_ROWS_MAX) {
        last = lines - POPUP_HOVER_ROWS_MAX;
    }
    if (chord->code == KEY_ESC) {
        lsp_ui_close_hover(workspace->lspui);
        return true;
    }
    if (is_plain(chord, KEY_DOWN)) {
        lsp_ui_hover_scroll(workspace->lspui, min_u32(hover.scroll + 1U, last));
        return true;
    }
    if (is_plain(chord, KEY_UP)) {
        if (hover.scroll > 0) {
            lsp_ui_hover_scroll(workspace->lspui, hover.scroll - 1U);
        }
        return true;
    }
    if (is_plain(chord, KEY_PAGE_DOWN) || is_ctrl(chord, 'd')) {
        lsp_ui_hover_scroll(workspace->lspui, min_u32(hover.scroll + page, last));
        return true;
    }
    if (is_plain(chord, KEY_PAGE_UP) || is_ctrl(chord, 'u')) {
        if (hover.scroll > page) {
            lsp_ui_hover_scroll(workspace->lspui, hover.scroll - page);
        } else {
            lsp_ui_hover_scroll(workspace->lspui, 0U);
        }
        return true;
    }
    lsp_ui_close_hover(workspace->lspui);
    return false;
}

/**
 * handles key input while signature help is open outside insert mode.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @return true when signature help consumed the key.
 */
bool popup_signature_key(Workspace* workspace, const KeyChord* chord) {
    if (workspace->modal.mode == MODE_INSERT || !lsp_ui_signature_open(workspace->lspui)) {
        return false;
    }
    lsp_ui_close_signature(workspace->lspui);
    return chord->code == KEY_ESC;
}

/**
 * handles key input while the completion popup is open in insert mode.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @param status output receiving acceptance status when applied, must not be null.
 * @return true when the completion popup consumed the key.
 */
bool popup_completion_key(Workspace* workspace, const KeyChord* chord, ExecStatus* status) {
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
    if (is_plain(chord, KEY_ENTER) && comp_snippet_selected(workspace)) {
        comp_close(workspace);
        return false;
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
    if (lsp_ui_hover_open(workspace->lspui) && popup_hover_key(workspace, chord)) {
        return true;
    }
    if (popup_signature_key(workspace, chord)) {
        return true;
    }
    if (workspace->modal.mode == MODE_INSERT && workspace->comp.open) {
        return popup_completion_key(workspace, chord, status);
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
u32 popup_put_text(const Pen* pen, const TextRunSpec* spec, ExecStatus* status) {
    u32 used = 0;
    u64 off = 0;
    while (*status == STATUS_OK && off < spec->text.len) {
        u64 next = grapheme_next_break(spec->text, off);
        ByteSlice cluster = slice_sub(spec->text, off, next);
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &token);
        assert(decoded);
        static_cast(void, decoded);
        bool control = popup_is_control(&token);
        if (control) {
            cluster = SLICE_LIT("?");
        }
        u32 width = popup_cluster_width(pen, cluster, control);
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
[[nodiscard]] ExecStatus popup_fill_row(const Pen* pen, u16 row, u16 column, u32 width) {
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
[[nodiscard]] u32 popup_text_cols(const Pen* pen, ByteSlice text) {
    u32 cols = 0;
    u64 off = 0;
    while (off < text.len) {
        u64 next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &token);
        assert(decoded);
        static_cast(void, decoded);
        cols += popup_cluster_width(pen, cluster, popup_is_control(&token));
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
[[nodiscard]] bool popup_place_rows(const CellGrid* grid, u16 cursor_row, u32 rows, u16* out) {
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
[[nodiscard]] u16 popup_place_col(const CellGrid* grid, u16 want, u32 width) {
    u16 cols = cell_grid_cols(grid);
    if (static_cast(u32, want) + width <= cols) {
        return want;
    }
    if (cols > width) {
        return narrow_u16(static_cast(u32, cols) - width);
    }
    return 0U;
}
