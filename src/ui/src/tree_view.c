/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#include "ui/tree_view.h"

#include "ui/paint.h"

#include <assert.h>

typedef struct {
    bool more[FTREE_MAX_DEPTH];
} GuideState;

typedef struct {
    const TreeViewModel* model;
    CellGrid* grid;
} PaneContext;

typedef struct {
    const TreeEntry* entry;
    const GuideState* guides;
    CellColor background;
} GuideDrawSpec;

typedef struct {
    u32 entry_index;
    const TreeEntry* entry;
    TreeRowOverlay overlay;
    CellColor foreground;
    CellColor background;
    u8 attrs;
} EntryStyle;

/**
 * returns the final path component of path, ignoring a single trailing slash.
 *
 * @param path absolute or relative path slice.
 * @return basename slice.
 */
static ByteSlice base_name(ByteSlice path) {
    u64 base = 0U;
    for (u64 step = 0U; step + 1U < path.len; step += 1U) {
        if (path.ptr[step] == '/') {
            base = step + 1U;
        }
    }
    return slice_drop(path, base);
}

/**
 * constructs a row writer spanning the sidebar width at grid row target_row.
 *
 * @param pane non-null pane context.
 * @param target_row zero-based grid row.
 * @return initialized row writer.
 */
static UiRow make_pane_row(const PaneContext* pane, u16 target_row) {
    return ui_row_make((UiRowSpec){
        .grid = pane->grid,
        .row = target_row,
        .x = pane->model->x,
        .width = pane->model->width,
        .width_mode = pane->model->width_mode,
        .nerd = pane->model->nerd_icons,
    });
}

/**
 * computes the first grid row holding tree entries below any optional header.
 *
 * @param model non-null tree view model.
 * @return zero-based first entry row.
 */
static u16 list_first_row(const TreeViewModel* model) {
    if (model->show_chrome) {
        return narrow_u16(static_cast(u32, model->y) + 1U);
    }
    return model->y;
}

/**
 * returns the overlay flags for the visible row at offset from scroll_top.
 *
 * @param model non-null tree view model.
 * @param row_offset zero-based offset from ftree_scroll_top(model->tree).
 * @return overlay flags, or all false when overlays is null or shorter.
 */
static TreeRowOverlay overlay_at(const TreeViewModel* model, u32 row_offset) {
    if (model->overlays == nullptr || row_offset >= model->overlay_count) {
        return (TreeRowOverlay){ 0 };
    }
    return model->overlays[row_offset];
}

/**
 * draws the sidebar header displaying the root folder icon and basename.
 *
 * @param pane non-null pane context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_header(const PaneContext* pane) {
    const Theme* theme = pane->model->theme;
    CellColor dir_fg = theme_role_color(theme, THEME_ROLE_TREE_DIR_FG);
    CellColor background = theme_role_color(theme, THEME_ROLE_TREE_BG);
    UiRow row = make_pane_row(pane, pane->model->y);
    TRY(ui_row_fill(&row, dir_fg, background, 0U));
    TRY(ui_row_spaces(&row, 1U, dir_fg, background, 0U));
    TRY(ui_row_icon(&row, ICON_FOLDER_OPEN, dir_fg, background, CELL_ATTR_BOLD));
    ByteSlice name = base_name(ftree_root(pane->model->tree));
    ByteSlice fit = ui_text_fit(name, ui_row_free(&row), pane->model->width_mode);
    return ui_row_text(&row, fit, dir_fg, background, CELL_ATTR_BOLD);
}

/**
 * draws the sidebar footer showing the mode badge when focused.
 *
 * @param pane non-null pane context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_footer(const PaneContext* pane) {
    const Theme* theme = pane->model->theme;
    ThemeRole fg_role = THEME_ROLE_STATUS_UNFOCUSED_FG;
    ThemeRole bg_role = THEME_ROLE_STATUS_UNFOCUSED_BG;
    if (pane->model->focused) {
        fg_role = THEME_ROLE_STATUS_FOCUSED_FG;
        bg_role = THEME_ROLE_STATUS_FOCUSED_BG;
    }
    CellColor foreground = theme_role_color(theme, fg_role);
    CellColor background = theme_role_color(theme, bg_role);
    u16 at_row = narrow_u16(static_cast(u32, pane->model->y) + pane->model->height - 1U);
    UiRow row = make_pane_row(pane, at_row);
    TRY(ui_row_fill(&row, foreground, background, 0U));
    if (!pane->model->focused) {
        return STATUS_OK;
    }
    TRY(ui_row_text(
        &row, SLICE_LIT(" TREE "), theme_role_color(theme, THEME_ROLE_MODE_FG),
        theme_role_color(theme, THEME_ROLE_MODE_NORMAL_BG), CELL_ATTR_BOLD
    ));
    return ui_row_text(&row, SLICE_LIT(" a r d R"), foreground, background, 0U);
}

/**
 * draws tree indentation guides for one entry row.
 *
 * @param row non-null target row writer.
 * @param pane non-null pane context.
 * @param spec guide depth, sibling continuation flags, and background color.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_guides(UiRow* row, const PaneContext* pane, GuideDrawSpec spec) {
    CellColor guide_fg = theme_role_color(pane->model->theme, THEME_ROLE_TREE_GUIDE_FG);
    ByteSlice vertical = SLICE_LIT("|");
    ByteSlice branch = SLICE_LIT("+");
    ByteSlice last = SLICE_LIT("`");
    if (pane->model->nerd_icons) {
        vertical = SLICE_LIT("\xE2\x94\x82");
        branch = SLICE_LIT("\xE2\x94\x9C");
        last = SLICE_LIT("\xE2\x94\x94");
    }
    for (u16 level = 1U; level < spec.entry->depth; level += 1U) {
        if (spec.guides->more[level]) {
            TRY(ui_row_text(row, vertical, guide_fg, spec.background, 0U));
        } else {
            TRY(ui_row_spaces(row, 1U, guide_fg, spec.background, 0U));
        }
        TRY(ui_row_spaces(row, 1U, guide_fg, spec.background, 0U));
    }
    if (spec.entry->depth > 0U) {
        ByteSlice elbow = branch;
        if (spec.entry->is_last) {
            elbow = last;
        }
        TRY(ui_row_text(row, elbow, guide_fg, spec.background, 0U));
        TRY(ui_row_spaces(row, 1U, guide_fg, spec.background, 0U));
    }
    return STATUS_OK;
}

/**
 * counts columns reserved for right-aligned diagnostic and modified markers.
 *
 * @param overlay entry overlay flags.
 * @return reserved column count.
 */
static u32 marker_cols(TreeRowOverlay overlay) {
    u32 cols = 0U;
    if (overlay.error || overlay.warning) {
        cols += 2U;
    }
    if (overlay.modified) {
        cols += 2U;
    }
    return cols;
}

/**
 * draws right-aligned diagnostic and modified markers at the end of row.
 *
 * @param row non-null target row writer.
 * @param theme non-null active theme.
 * @param overlay entry overlay flags.
 * @param background row background color.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_markers(
    UiRow* row,
    const Theme* theme,
    TreeRowOverlay overlay,
    CellColor background
) {
    u32 total = marker_cols(overlay);
    if (total == 0U || total >= row->width) {
        return STATUS_OK;
    }
    ui_row_seek(row, narrow_u16(static_cast(u32, row->width) - total));
    if (overlay.error || overlay.warning) {
        IconId icon = ICON_WARNING;
        ThemeRole role = THEME_ROLE_TREE_WARNING_FG;
        if (overlay.error) {
            icon = ICON_ERROR;
            role = THEME_ROLE_TREE_ERROR_FG;
        }
        TRY(ui_row_icon(row, icon, theme_role_color(theme, role), background, 0U));
    }
    if (overlay.modified) {
        CellColor mod_fg = theme_role_color(theme, THEME_ROLE_TREE_MODIFIED_FG);
        TRY(ui_row_icon(row, ICON_MODIFIED, mod_fg, background, 0U));
    }
    return STATUS_OK;
}

/**
 * resolves foreground color, background color, and text attributes for one tree entry.
 *
 * @param model non-null tree view model.
 * @param entry_index index of the entry in model->tree.
 * @param overlay overlay flags for the entry.
 * @return computed colors and attributes for rendering.
 */
static EntryStyle resolve_entry_style(
    const TreeViewModel* model,
    u32 entry_index,
    TreeRowOverlay overlay
) {
    const Theme* theme = model->theme;
    const TreeEntry* entry = ftree_entry(model->tree, entry_index);
    bool selected = entry_index == ftree_selected(model->tree);
    ThemeRole bg_role = THEME_ROLE_TREE_BG;
    if (selected) {
        bg_role = THEME_ROLE_TREE_SELECTED_BG;
    }
    ThemeRole fg_role = THEME_ROLE_TREE_FILE_FG;
    if (entry->is_dir) {
        fg_role = THEME_ROLE_TREE_DIR_FG;
    }
    u8 attrs = 0U;
    if (overlay.error) {
        fg_role = THEME_ROLE_TREE_ERROR_FG;
    } else if (overlay.warning) {
        fg_role = THEME_ROLE_TREE_WARNING_FG;
    } else if (!entry->is_dir && overlay.current) {
        fg_role = THEME_ROLE_TREE_CURRENT_FG;
        attrs = CELL_ATTR_BOLD;
    } else if (!entry->is_dir && overlay.open) {
        fg_role = THEME_ROLE_TREE_OPEN_FG;
    } else if (selected && model->focused) {
        fg_role = THEME_ROLE_TREE_SELECTED_FG;
    }
    if (selected && model->focused) {
        attrs = narrow_u8(static_cast(u32, attrs) | static_cast(u32, CELL_ATTR_BOLD));
    }
    return (EntryStyle){
        .entry_index = entry_index,
        .entry = entry,
        .overlay = overlay,
        .foreground = theme_role_color(theme, fg_role),
        .background = theme_role_color(theme, bg_role),
        .attrs = attrs,
    };
}

/**
 * draws the folder or file icon preceding an entry name.
 *
 * @param row non-null target row writer.
 * @param pane non-null pane context.
 * @param style non-null resolved entry style.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_entry_icon(UiRow* row, const PaneContext* pane, const EntryStyle* style) {
    if (style->entry->is_dir) {
        IconId icon = ICON_FOLDER_CLOSED;
        if (style->entry->expanded) {
            icon = ICON_FOLDER_OPEN;
        }
        CellColor dir_fg = theme_role_color(pane->model->theme, THEME_ROLE_TREE_DIR_FG);
        return ui_row_icon(row, icon, dir_fg, style->background, 0U);
    }
    if (pane->model->nerd_icons) {
        ByteSlice name = ftree_name(pane->model->tree, style->entry);
        return ui_row_icon(row, icon_for_path(name), style->foreground, style->background, 0U);
    }
    return ui_row_spaces(row, 2U, style->foreground, style->background, 0U);
}

/**
 * draws one visible tree entry row including guides, icon, name, and markers.
 *
 * @param pane non-null pane context.
 * @param target_row zero-based grid row to draw.
 * @param row_offset zero-based offset from ftree_scroll_top(pane->model->tree).
 * @param guides non-null ancestor continuation flags.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_entry(
    const PaneContext* pane,
    u16 target_row,
    u32 row_offset,
    const GuideState* guides
) {
    const TreeViewModel* model = pane->model;
    u32 entry_index = ftree_scroll_top(model->tree) + row_offset;
    EntryStyle style = resolve_entry_style(model, entry_index, overlay_at(model, row_offset));
    UiRow row = make_pane_row(pane, target_row);
    TRY(
        ui_row_fill(&row, theme_role_color(model->theme, THEME_ROLE_TREE_FG), style.background, 0U)
    );
    TRY(draw_guides(
        &row, pane,
        (GuideDrawSpec){ .entry = style.entry, .guides = guides, .background = style.background }
    ));
    TRY(draw_entry_icon(&row, pane, &style));
    ByteSlice name = ftree_name(model->tree, style.entry);
    u32 reserve = marker_cols(style.overlay);
    u32 free_cols = ui_row_free(&row);
    u32 room = 0U;
    if (free_cols > reserve) {
        room = free_cols - reserve;
    }
    if (ui_text_cols(name, model->width_mode) > room && room > 0U) {
        u32 dots = icon_cells(ICON_ELLIPSIS, model->nerd_icons);
        u32 text_room = 0U;
        if (room > dots) {
            text_room = room - dots;
        }
        ByteSlice fit = ui_text_fit(name, text_room, model->width_mode);
        TRY(ui_row_text(&row, fit, style.foreground, style.background, style.attrs));
        TRY(ui_row_glyph(&row, ICON_ELLIPSIS, style.foreground, style.background, style.attrs));
    } else {
        TRY(ui_row_text(&row, name, style.foreground, style.background, style.attrs));
    }
    return draw_markers(&row, model->theme, style.overlay, style.background);
}

/**
 * draws the vertical separator border immediately right of the sidebar.
 *
 * @param pane non-null pane context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_border(const PaneContext* pane) {
    const Theme* theme = pane->model->theme;
    CellColor border_bg = theme_role_color(theme, THEME_ROLE_BORDER_BG);
    if (color_is_default(border_bg)) {
        border_bg = theme_role_color(theme, THEME_ROLE_BG);
    }
    CellStyle style = {
        .foreground = theme_role_color(theme, THEME_ROLE_BORDER_FG),
        .background = border_bg,
        .attrs = 0U,
    };
    u16 border_col = narrow_u16(static_cast(u32, pane->model->x) + pane->model->width);
    for (u16 step = 0U; step < pane->model->height; step += 1U) {
        CellPutSpec spec = {
            .row = narrow_u16(static_cast(u32, pane->model->y) + step),
            .column = border_col,
            .cluster = SLICE_LIT("\xE2\x94\x82"),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(pane->grid, spec));
    }
    return STATUS_OK;
}

/**
 * draws the placeholder row displayed when the tree root directory is empty.
 *
 * @param pane non-null pane context.
 * @param target_row zero-based grid row to draw.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_empty(const PaneContext* pane, u16 target_row) {
    const Theme* theme = pane->model->theme;
    CellColor tree_fg = theme_role_color(theme, THEME_ROLE_TREE_FG);
    CellColor tree_bg = theme_role_color(theme, THEME_ROLE_TREE_BG);
    UiRow row = make_pane_row(pane, target_row);
    TRY(ui_row_fill(&row, tree_fg, tree_bg, 0U));
    return ui_row_text(
        &row, SLICE_LIT("  (empty)"), theme_role_color(theme, THEME_ROLE_TREE_GUIDE_FG), tree_bg, 0U
    );
}

/**
 * resolves the entry index displayed at grid cell (column, row).
 *
 * @param model non-null tree view model carrying geometry and tree handle.
 * @param column zero-based grid column.
 * @param row zero-based grid row.
 * @param out_index non-null output receiving the matching entry index.
 * @return true when the cell maps to a visible tree entry.
 */
[[nodiscard]] bool tree_view_row_at(
    const TreeViewModel* model,
    u16 column,
    u16 row,
    u32* out_index
) {
    assert(model != nullptr);
    assert(out_index != nullptr);
    if (model->width == 0U || !ftree_has_root(model->tree)) {
        return false;
    }
    if (column < model->x || column >= model->x + model->width) {
        return false;
    }
    u16 first = list_first_row(model);
    if (row < first || static_cast(u32, row) - first >= model->list_rows) {
        return false;
    }
    u32 index = ftree_scroll_top(model->tree) + (static_cast(u32, row) - first);
    if (index >= ftree_count(model->tree)) {
        return false;
    }
    *out_index = index;
    return true;
}

/**
 * draws the file tree sidebar, guides, icons, markers, and border into grid.
 *
 * @param model non-null read-only tree view model.
 * @param grid non-null target cell grid.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus tree_view_render(const TreeViewModel* model, CellGrid* grid) {
    assert(model != nullptr);
    assert(grid != nullptr);
    if (model->width == 0U || model->height == 0U) {
        return STATUS_OK;
    }
    if (!ftree_has_root(model->tree)) {
        return STATUS_OK;
    }
    PaneContext pane = { .model = model, .grid = grid };
    TRY(draw_border(&pane));
    if (model->show_chrome) {
        TRY(draw_header(&pane));
        TRY(draw_footer(&pane));
    }
    u16 first_row = list_first_row(model);
    u32 count = ftree_count(model->tree);
    if (count == 0U) {
        if (model->list_rows > 0U) {
            return draw_empty(&pane, first_row);
        }
        return STATUS_OK;
    }
    u32 scroll_top = ftree_scroll_top(model->tree);
    GuideState guides = { 0 };
    u32 pre_limit = min_u32(scroll_top, count);
    for (u32 step = 0U; step < pre_limit; step += 1U) {
        const TreeEntry* entry = ftree_entry(model->tree, step);
        guides.more[entry->depth] = !entry->is_last;
    }
    CellColor tree_fg = theme_role_color(model->theme, THEME_ROLE_TREE_FG);
    CellColor tree_bg = theme_role_color(model->theme, THEME_ROLE_TREE_BG);
    for (u32 step = 0U; step < model->list_rows; step += 1U) {
        u16 target_row = narrow_u16(static_cast(u32, first_row) + step);
        u32 index = scroll_top + step;
        if (index >= count) {
            UiRow blank = make_pane_row(&pane, target_row);
            TRY(ui_row_fill(&blank, tree_fg, tree_bg, 0U));
            continue;
        }
        TRY(draw_entry(&pane, target_row, step, &guides));
        const TreeEntry* entry = ftree_entry(model->tree, index);
        guides.more[entry->depth] = !entry->is_last;
    }
    return STATUS_OK;
}
