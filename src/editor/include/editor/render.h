/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "term/grid.h"
#include "term/layout.h"

/**
 * draw every visible view, split borders, tabline, file tree, popups, and
 * active overlays into grid, which must match workspace dimensions.
 *
 * only the focused view displays primary selection colors, the mode label, and
 * the hardware cursor position stored in out_cursor.
 *
 * @param workspace active workspace to render, must not be null.
 * @param grid destination cell grid matching workspace rows and columns.
 * @param frame scratch arena valid for this render call.
 * @param out_cursor output receiving the hardware cursor position and visibility.
 * @return success on completion, or a layout, allocation, or grid error.
 */
[[nodiscard]] ExecStatus render_workspace(
    Workspace* workspace,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
);

/**
 * return the terminal cursor shape matching the workspace modal state.
 *
 * @param workspace active workspace to inspect, must not be null.
 * @return block cursor for normal and select modes, bar cursor otherwise.
 */
[[nodiscard]] CursorShape render_cursor_shape(const Workspace* workspace);
