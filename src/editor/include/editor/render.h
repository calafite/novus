/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "term/grid.h"
#include "term/layout.h"

#include <stdint.h>

/*
 * Draws every visible view (text, selections, status row) and the vertical split borders into
 * grid, which must be ws->rows by ws->cols. Each view scrolls so its own primary cursor is
 * visible. Only the focused view shows primary-style selections and the mode label, and only
 * it places out_cursor; other views draw all selections in the secondary theme colors. frame is
 * scratch memory for this call only.
 */
[[nodiscard]] ExecStatus render_workspace(
    Workspace* ws,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
);

CursorShape render_cursor_shape(const Workspace* ws);
