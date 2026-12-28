/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/keymap.h"
#include "editor/workspace.h"
#include "term/grid.h"
#include "term/layout.h"
#include "ui/hit_map.h"

/**
 * handles key input while a hover or completion popup is open.
 *
 * hover popups scroll or close on escape and dismiss on any other key, which
 * then proceeds to its normal binding. completion popups navigate, accept, or
 * dismiss.
 *
 * @param edit active edit context, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @param status output receiving the action outcome when consumed, must not be null.
 * @return true when the popup handled the key, false otherwise.
 */
bool popup_key(EditCtx* edit, const KeyChord* chord, ExecStatus* status);

/**
 * renders open hover, completion, and signature popups near the cursor cell.
 *
 * each drawn completion row pushes a HIT_POPUP_ITEM hit region indexed by its
 * match position.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @param hits hit map receiving interactive popup row regions.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] ExecStatus popup_render(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor,
    HitMap* hits
);

/**
 * renders the command prompt completion popup above the prompt line when visible.
 *
 * each drawn row pushes a HIT_PROMPT_ITEM hit region indexed by its match
 * position.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param hits hit map receiving interactive prompt item regions.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] ExecStatus popup_render_prompt(
    const Workspace* workspace,
    CellGrid* grid,
    HitMap* hits
);

/**
 * renders the which-key prefix or register preview popup when a prefix or
 * register selection is pending.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param scratch scratch arena rewound before returning, must not be null.
 * @return success on completion, or an allocation or grid error.
 */
[[nodiscard]] ExecStatus popup_render_which_key(
    const Workspace* workspace,
    CellGrid* grid,
    Arena* scratch
);
