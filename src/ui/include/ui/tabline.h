/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "ui/hit_map.h"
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
 * has hidden tabs. Every drawn tab pushes a HIT_TAB region (index: its buffer id) and, when its
 * close mark is fully visible, a HIT_TAB_CLOSE region over the mark and the cell after it.
 */
[[nodiscard]] ExecStatus tabline_render(
    const Workspace* ws,
    CellGrid* grid,
    Arena* frame,
    HitMap* hits
);
