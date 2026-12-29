/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor.h"
#include "keymap.h"
#include "workspace.h"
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
 * handles key input while the hover popup is open.
 *
 * scrolls on navigation keys, closes on escape, and closes without consuming
 * on any other key so normal dispatch proceeds.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @return true when the hover popup consumed the key.
 */
bool popup_hover_key(Workspace* workspace, const KeyChord* chord);

/**
 * handles key input while signature help is open outside insert mode.
 *
 * closes signature help and consumes only escape.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @return true when signature help consumed the key.
 */
bool popup_signature_key(Workspace* workspace, const KeyChord* chord);

/**
 * handles key input while the completion popup is open in insert mode.
 *
 * @param workspace active workspace, must not be null.
 * @param chord key chord to dispatch, must not be null.
 * @param status output receiving acceptance status when applied, must not be null.
 * @return true when the completion popup consumed the key.
 */
bool popup_completion_key(Workspace* workspace, const KeyChord* chord, ExecStatus* status);

/**
 * renders the active LSP hover popup near cursor when cursor is visible.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus popup_render_hover(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor
);

/**
 * renders the insert-mode completion popup near cursor when cursor is visible.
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
[[nodiscard]] ExecStatus popup_render_completion(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor,
    HitMap* hits
);

/**
 * renders the LSP signature help popup near cursor when cursor is visible.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param cursor cursor cell coordinates and visibility state.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus popup_render_signature(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor cursor
);

/**
 * report whether the which-key prefix or register preview popup is active.
 *
 * @param workspace active workspace, must not be null.
 * @return true when which-key should be rendered for the current state.
 */
[[nodiscard]] bool popup_which_key_active(const Workspace* workspace);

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
