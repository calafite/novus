/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/file_tree.h"
#include "ui/theme.h"

/**
 * holds per-row buffer and diagnostic flags supplied by the caller for one visible tree row.
 */
typedef struct {
    bool open;
    bool current;
    bool modified;
    bool error;
    bool warning;
} TreeRowOverlay;

/**
 * describes the read-only geometry, tree handle, overlays, and styling for tree_view.
 *
 * overlays holds overlay_count items starting at ftree_scroll_top(tree). hit testing
 * with tree_view_row_at requires only tree, x, y, width, list_rows, and show_chrome.
 */
typedef struct {
    const FileTree* tree;
    const TreeRowOverlay* overlays;
    u32 overlay_count;
    u32 list_rows;
    u16 x;
    u16 y;
    u16 width;
    u16 height;
    const Theme* theme;
    bool focused;
    bool show_chrome;
    bool nerd_icons;
    WidthMode width_mode;
} TreeViewModel;

/**
 * draws the file tree sidebar, guides, icons, markers, and border into grid.
 *
 * performs no mutation on model or its file tree; callers must scroll the selection
 * into view before constructing model.
 *
 * @param model non-null read-only tree view model.
 * @param grid non-null target cell grid.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus tree_view_render(const TreeViewModel* model, CellGrid* grid);

/**
 * resolves the entry index displayed at grid cell (column, row).
 *
 * returns false for header, footer, border, outside columns, and rows past the last entry.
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
);
