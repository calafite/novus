#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/editor.h"
#include "term/grid.h"
#include "term/layout.h"

#include <stdint.h>

/*
 * Draws the buffer view (primary and secondary selections and cursors in theme colors) and the
 * status row into grid, which must be ed->rows by ed->cols. Scrolls so the primary cursor is
 * visible. out_cursor is the hardware cursor position on the primary head. frame is scratch
 * memory for this call only.
 */
[[nodiscard]] ExecStatus render_editor(
    Editor* ed,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
);

/* Block in Normal and Select mode, bar in Insert mode. */
CursorShape render_cursor_shape(const Editor* ed);
