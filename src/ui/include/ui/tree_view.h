/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "term/grid.h"

/*
 * Draws the sidebar into the columns left of the split tree: a header with the root directory,
 * one row per visible entry and a footer, plus the border column to its right. Nothing is drawn
 * while ws->tree_cols is zero. An entry row shows guides, a folder or file-type icon and the
 * name; names that do not fit are cut with an ellipsis, and control bytes or invalid UTF-8 in a
 * name draw as "?". The focused buffer's file, other open files, files with unsaved changes and
 * files or directories holding diagnostics are colored from the tree palette slots; directories
 * show the state of everything below them. The selection is kept inside the list.
 */
[[nodiscard]] ExecStatus tree_view_render(Workspace* ws, CellGrid* grid, Arena* frame);

/*
 * The entry whose row the cell shows, using the same first row and scroll position the renderer
 * draws with. False for the header, the footer, the border and rows below the last entry.
 */
bool tree_view_row_at(const Workspace* ws, uint16_t col, uint16_t row, uint32_t* out_index);
