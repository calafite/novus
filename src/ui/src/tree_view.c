/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#include "ui/tree_view.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "ui/theme.h"
#include "editor/tree.h"
#include "editor/workspace.h"
#include "lsp/diag.h"
#include "term/grid.h"
#include "ui/file_tree.h"
#include "ui/icons.h"
#include "ui/paint.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
    bool open;
    bool current;
    bool modified;
    bool error;
    bool warning;
} EntryMarks;

typedef struct {
    const Workspace* ws;
    CellGrid* grid;
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    bool nerd;
    bool chrome;
    WidthMode width_mode;
} Pane;

static bool path_covers(ByteSlice entry_path, ByteSlice real, bool is_dir) {
    if (!is_dir) {
        return slice_eq(entry_path, real);
    }
    return real.len > entry_path.len && slice_starts_with(real, entry_path)
           && real.ptr[entry_path.len] == '/';
}

static EntryMarks marks_for(const Workspace* ws, ByteSlice path, bool is_dir) {
    EntryMarks marks = { 0 };
    BufferId focused = ws_focused_view_const(ws)->buffer;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice real = slice_from_parts(slot->real_path.data, slot->real_path.len);
        if (real.len == 0 || !path_covers(path, real, is_dir)) {
            continue;
        }
        marks.open = true;
        marks.current = marks.current || buffer_id_eq(id, focused);
        marks.modified = marks.modified || ws_buffer_dirty(ws, id);
        marks.error = marks.error || slot->lsp.diags.counts[LSP_SEV_ERROR] > 0;
        marks.warning = marks.warning || slot->lsp.diags.counts[LSP_SEV_WARNING] > 0;
    }
    return marks;
}

static ByteSlice base_name(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i + 1U < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    return slice_drop(path, base);
}

static ExecStatus draw_header(const Pane* pane, const Workspace* ws) {
    const Theme* theme = ws->theme;
    CellColor dir_fg = theme_role_color(theme, THEME_ROLE_TREE_DIR_FG);
    CellColor bg = theme_role_color(theme, THEME_ROLE_TREE_BG);
    UiRow row = ui_row_make((UiRowSpec){
        .grid = pane->grid,
        .row = pane->y,
        .x = pane->x,
        .width = pane->w,
        .width_mode = pane->width_mode,
        .nerd = pane->nerd,
    });
    ExecStatus st = ui_row_fill(&row, dir_fg, bg, 0);
    if (st == STATUS_OK) {
        st = ui_row_spaces(&row, 1, dir_fg, bg, 0);
    }
    if (st == STATUS_OK) {
        st = ui_row_icon(&row, ICON_FOLDER_OPEN, dir_fg, bg, CELL_ATTR_BOLD);
    }
    if (st == STATUS_OK) {
        ByteSlice name = base_name(ftree_root(&ws->tree.model));
        st = ui_row_text(
            &row, ui_text_fit(name, ui_row_free(&row), pane->width_mode), dir_fg, bg, CELL_ATTR_BOLD
        );
    }
    return st;
}

static ExecStatus draw_footer(const Pane* pane, const Workspace* ws) {
    const Theme* theme = ws->theme;
    bool focused = ws->tree.focused;
    CellColor fg = theme_role_color(
        theme, focused ? THEME_ROLE_STATUS_FOCUSED_FG : THEME_ROLE_STATUS_UNFOCUSED_FG
    );
    CellColor bg = theme_role_color(
        theme, focused ? THEME_ROLE_STATUS_FOCUSED_BG : THEME_ROLE_STATUS_UNFOCUSED_BG
    );
    uint16_t at = u16_from_u32((uint32_t)pane->y + pane->h - 1U);
    UiRow row = ui_row_make((UiRowSpec){
        .grid = pane->grid,
        .row = at,
        .x = pane->x,
        .width = pane->w,
        .width_mode = pane->width_mode,
        .nerd = pane->nerd,
    });
    ExecStatus st = ui_row_fill(&row, fg, bg, 0);
    if (st != STATUS_OK || !focused) {
        return st;
    }
    st = ui_row_text(
        &row, slice_from_cstr(" TREE "), theme_role_color(theme, THEME_ROLE_MODE_FG),
        theme_role_color(theme, THEME_ROLE_MODE_NORMAL_BG), CELL_ATTR_BOLD
    );
    if (st == STATUS_OK) {
        st = ui_row_text(&row, slice_from_cstr(" a r d R"), fg, bg, 0);
    }
    return st;
}

typedef struct {
    bool more[FTREE_MAX_DEPTH];
} GuideState;

static ExecStatus draw_guides(
    UiRow* row,
    const Workspace* ws,
    const Pane* pane,
    const TreeEntry* entry,
    const GuideState* guides,
    CellColor bg
) {
    const Theme* theme = ws->theme;
    CellColor guide_fg = theme_role_color(theme, THEME_ROLE_TREE_GUIDE_FG);
    ByteSlice vert = pane->nerd ? slice_from_cstr("\xE2\x94\x82") : slice_from_cstr("|");
    ByteSlice branch = pane->nerd ? slice_from_cstr("\xE2\x94\x9C") : slice_from_cstr("+");
    ByteSlice last = pane->nerd ? slice_from_cstr("\xE2\x94\x94") : slice_from_cstr("`");
    ExecStatus st = STATUS_OK;
    for (uint16_t level = 1; st == STATUS_OK && level < entry->depth; level += 1U) {
        if (guides->more[level]) {
            st = ui_row_text(row, vert, guide_fg, bg, 0);
        } else {
            st = ui_row_spaces(row, 1, guide_fg, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, guide_fg, bg, 0);
        }
    }
    if (st == STATUS_OK && entry->depth > 0) {
        st = ui_row_text(row, entry->is_last ? last : branch, guide_fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, guide_fg, bg, 0);
        }
    }
    return st;
}

static uint32_t marker_cols(const EntryMarks* marks) {
    uint32_t cols = 0;
    if (marks->error || marks->warning) {
        cols += 2U;
    }
    if (marks->modified) {
        cols += 2U;
    }
    return cols;
}

static ExecStatus draw_markers(
    UiRow* row,
    const Workspace* ws,
    const EntryMarks* marks,
    CellColor bg
) {
    const Theme* theme = ws->theme;
    uint32_t total = marker_cols(marks);
    if (total == 0 || total >= row->width) {
        return STATUS_OK;
    }
    ui_row_seek(row, u16_from_u32((uint32_t)row->width - total));
    ExecStatus st = STATUS_OK;
    if (marks->error || marks->warning) {
        IconId icon = marks->error ? ICON_ERROR : ICON_WARNING;
        CellColor color = theme_role_color(
            theme, marks->error ? THEME_ROLE_TREE_ERROR_FG : THEME_ROLE_TREE_WARNING_FG
        );
        st = ui_row_icon(row, icon, color, bg, 0);
    }
    if (st == STATUS_OK && marks->modified) {
        st = ui_row_icon(
            row, ICON_MODIFIED, theme_role_color(theme, THEME_ROLE_TREE_MODIFIED_FG), bg, 0
        );
    }
    return st;
}

static ExecStatus draw_entry(
    const Pane* pane,
    const Workspace* ws,
    Arena* frame,
    uint16_t at,
    uint32_t idx,
    const GuideState* guides
) {
    const Theme* theme = ws->theme;
    const FileTree* tree = &ws->tree.model;
    const TreeEntry* entry = ftree_entry(tree, idx);
    bool selected = idx == tree->selected;
    CellColor bg =
        theme_role_color(theme, selected ? THEME_ROLE_TREE_SELECTED_BG : THEME_ROLE_TREE_BG);
    ArenaMark mark = arena_mark(frame);
    ByteSlice path = slice_empty();
    ExecStatus st = ftree_path(tree, idx, frame, &path);
    if (st != STATUS_OK) {
        arena_rewind(frame, mark);
        return st;
    }
    EntryMarks marks = marks_for(ws, path, entry->is_dir);
    arena_rewind(frame, mark);

    CellColor fg =
        theme_role_color(theme, entry->is_dir ? THEME_ROLE_TREE_DIR_FG : THEME_ROLE_TREE_FILE_FG);
    uint8_t attrs = 0;
    if (marks.error) {
        fg = theme_role_color(theme, THEME_ROLE_TREE_ERROR_FG);
    } else if (marks.warning) {
        fg = theme_role_color(theme, THEME_ROLE_TREE_WARNING_FG);
    } else if (!entry->is_dir && marks.current) {
        fg = theme_role_color(theme, THEME_ROLE_TREE_CURRENT_FG);
        attrs = CELL_ATTR_BOLD;
    } else if (!entry->is_dir && marks.open) {
        fg = theme_role_color(theme, THEME_ROLE_TREE_OPEN_FG);
    } else if (selected && ws->tree.focused) {
        fg = theme_role_color(theme, THEME_ROLE_TREE_SELECTED_FG);
    }
    if (selected && ws->tree.focused) {
        attrs |= CELL_ATTR_BOLD;
    }

    UiRow row = ui_row_make((UiRowSpec){
        .grid = pane->grid,
        .row = at,
        .x = pane->x,
        .width = pane->w,
        .width_mode = pane->width_mode,
        .nerd = pane->nerd,
    });
    st = ui_row_fill(&row, theme_role_color(theme, THEME_ROLE_TREE_FG), bg, 0);
    if (st == STATUS_OK) {
        st = draw_guides(&row, ws, pane, entry, guides, bg);
    }
    if (st == STATUS_OK && entry->is_dir) {
        IconId icon = entry->expanded ? ICON_FOLDER_OPEN : ICON_FOLDER_CLOSED;
        st = ui_row_icon(&row, icon, theme_role_color(theme, THEME_ROLE_TREE_DIR_FG), bg, 0);
    } else if (st == STATUS_OK && pane->nerd) {
        st = ui_row_icon(&row, icon_for_path(ftree_name(tree, entry)), fg, bg, 0);
    } else if (st == STATUS_OK) {
        st = ui_row_spaces(&row, 2, fg, bg, 0);
    }
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice name = ftree_name(tree, entry);
    uint32_t reserve = marker_cols(&marks);
    uint32_t room = ui_row_free(&row) > reserve ? ui_row_free(&row) - reserve : 0U;
    uint32_t cols = ui_text_cols(name, pane->width_mode);
    if (cols > room && room > 0) {
        uint32_t dots = icon_cells(ICON_ELLIPSIS, pane->nerd);
        st = ui_row_text(
            &row, ui_text_fit(name, room > dots ? room - dots : 0U, pane->width_mode), fg, bg, attrs
        );
        if (st == STATUS_OK) {
            st = ui_row_glyph(&row, ICON_ELLIPSIS, fg, bg, attrs);
        }
    } else {
        st = ui_row_text(&row, name, fg, bg, attrs);
    }
    if (st == STATUS_OK) {
        st = draw_markers(&row, ws, &marks, bg);
    }
    return st;
}

static ExecStatus draw_border(const Pane* pane, const Workspace* ws) {
    const Theme* theme = ws->theme;
    CellColor border_bg = theme_role_color(theme, THEME_ROLE_BORDER_BG);
    CellColor bg = color_is_default(border_bg) ? theme_role_color(theme, THEME_ROLE_BG) : border_bg;
    ByteSlice bar = slice_from_cstr("\xE2\x94\x82");
    for (uint16_t r = 0; r < pane->h; r += 1U) {
        uint16_t row = u16_from_u32((uint32_t)pane->y + r);
        uint16_t col = u16_from_u32((uint32_t)pane->x + pane->w);
        ExecStatus st = cell_grid_put(
            pane->grid,
            (CellPutSpec){
                .row = row,
                .column = col,
                .cluster = bar,
                .width = 1,
                .style = {
                    .foreground = theme_role_color(theme, THEME_ROLE_BORDER_FG),
                    .background = bg,
                    .attrs = 0U,
                },
            }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus draw_empty(const Pane* pane, const Workspace* ws, uint16_t at) {
    const Theme* theme = ws->theme;
    CellColor tree_fg = theme_role_color(theme, THEME_ROLE_TREE_FG);
    CellColor tree_bg = theme_role_color(theme, THEME_ROLE_TREE_BG);
    UiRow row = ui_row_make((UiRowSpec){
        .grid = pane->grid,
        .row = at,
        .x = pane->x,
        .width = pane->w,
        .width_mode = pane->width_mode,
        .nerd = pane->nerd,
    });
    ExecStatus st = ui_row_fill(&row, tree_fg, tree_bg, 0);
    if (st == STATUS_OK) {
        st = ui_row_text(
            &row, slice_from_cstr("  (empty)"), theme_role_color(theme, THEME_ROLE_TREE_GUIDE_FG),
            tree_bg, 0
        );
    }
    return st;
}

static uint16_t list_first_row(const Workspace* ws) {
    uint32_t taken = (uint32_t)ws->reserved_rows + ws->top_rows;
    uint32_t height = ws->rows > taken ? (uint32_t)ws->rows - taken : 0U;
    return u16_from_u32((uint32_t)ws->top_rows + (height >= TREE_MIN_ROWS ? 1U : 0U));
}

bool tree_view_row_at(const Workspace* ws, uint16_t col, uint16_t row, uint32_t* out_index) {
    assert(ws != nullptr);
    assert(out_index != nullptr);
    if (ws->tree_cols == 0 || col >= ws->tree_cols || !ftree_has_root(&ws->tree.model)) {
        return false;
    }
    uint16_t first = list_first_row(ws);
    if (row < first || (uint32_t)row - first >= tree_list_rows(ws)) {
        return false;
    }
    uint32_t index = ws->tree.model.scroll_top + ((uint32_t)row - first);
    if (index >= ftree_count(&ws->tree.model)) {
        return false;
    }
    *out_index = index;
    return true;
}

[[nodiscard]] ExecStatus tree_view_render(Workspace* ws, CellGrid* grid, Arena* frame) {
    assert(ws != nullptr);
    if (ws->tree_cols == 0 || !ftree_has_root(&ws->tree.model)) {
        return STATUS_OK;
    }
    uint32_t taken = (uint32_t)ws->reserved_rows + ws->top_rows;
    Pane pane = {
        .ws = ws,
        .grid = grid,
        .x = 0,
        .y = ws->top_rows,
        .w = ws->tree_cols,
        .h = ws->rows > taken ? u16_from_u32((uint32_t)ws->rows - taken) : 0U,
        .nerd = ws->options.ui.icons,
        .width_mode = ws->options.layout.width_mode,
    };
    if (pane.h == 0) {
        return STATUS_OK;
    }
    pane.chrome = pane.h >= TREE_MIN_ROWS;
    ExecStatus st = draw_border(&pane, ws);
    if (st == STATUS_OK && pane.chrome) {
        st = draw_header(&pane, ws);
    }
    if (st == STATUS_OK && pane.chrome) {
        st = draw_footer(&pane, ws);
    }
    if (st != STATUS_OK) {
        return st;
    }
    tree_scroll_selected_into_view(ws);
    FileTree* tree = &ws->tree.model;
    uint32_t list_rows = tree_list_rows(ws);
    uint16_t first_row = list_first_row(ws);
    uint32_t count = ftree_count(tree);
    if (count == 0) {
        return list_rows > 0 ? draw_empty(&pane, ws, first_row) : STATUS_OK;
    }
    GuideState guides = { 0 };
    for (uint32_t i = 0; i < tree->scroll_top && i < count; i += 1U) {
        const TreeEntry* entry = ftree_entry(tree, i);
        guides.more[entry->depth] = !entry->is_last;
    }
    for (uint32_t r = 0; st == STATUS_OK && r < list_rows; r += 1U) {
        uint32_t idx = tree->scroll_top + r;
        if (idx >= count) {
            UiRow blank = ui_row_make((UiRowSpec){
                .grid = grid,
                .row = u16_from_u32((uint32_t)first_row + r),
                .x = pane.x,
                .width = pane.w,
                .width_mode = pane.width_mode,
                .nerd = pane.nerd,
            });
            st = ui_row_fill(
                &blank, theme_role_color(ws->theme, THEME_ROLE_TREE_FG),
                theme_role_color(ws->theme, THEME_ROLE_TREE_BG), 0
            );
            continue;
        }
        st = draw_entry(&pane, ws, frame, u16_from_u32((uint32_t)first_row + r), idx, &guides);
        const TreeEntry* entry = ftree_entry(tree, idx);
        guides.more[entry->depth] = !entry->is_last;
    }
    return st;
}
