#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "term/grid.h"

#include <stdint.h>

constexpr uint32_t TABLINE_NAME_MAX_CELLS = 24;

/*
 * The tabline is row 0 of the grid whenever ws->top_rows is 1. It shows one tab per buffer in
 * open order: file-type icon, name, the error and warning count of the buffer's diagnostics, a
 * dot while it has unsaved changes and a close mark. The focused view's buffer is the active
 * tab, drawn bold and italic in the bright colors. When the tabs do not fit, the row starts at
 * the first tab that lets the active one stay fully visible, and an arrow marks each side that
 * has hidden tabs.
 */
[[nodiscard]] ExecStatus tabline_render(const Workspace* ws, CellGrid* grid, Arena* frame);
