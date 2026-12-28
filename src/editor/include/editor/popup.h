/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/keymap.h"
#include "ui/hit_map.h"
#include "editor/workspace.h"
#include "term/grid.h"
#include "term/layout.h"

#include <stdint.h>

/*
 * Keys while a hover or completion popup is open. Returns true, with the outcome in *st, when
 * the popup took the key: the hover scrolls or closes on Esc and closes on any other key, which
 * then goes on to its usual meaning; the completion popup moves, accepts or dismisses.
 */
bool popup_key(EditCtx* ed, const KeyChord* chord, ExecStatus* st);

/*
 * Draws the open hover, completion and signature popups next to the cursor cell. Each list row
 * drawn pushes a HIT_POPUP_ITEM or HIT_PROMPT_ITEM region whose index is the match position.
 */
[[nodiscard]] ExecStatus popup_render(
    const Workspace* ws,
    CellGrid* grid,
    RenderCursor cursor,
    HitMap* hits
);

/* Draws the command prompt's completion popup in the rows above the prompt, when it is shown. */
[[nodiscard]] ExecStatus popup_render_prompt(const Workspace* ws, CellGrid* grid, HitMap* hits);

/* Draws the which-key prefix or register preview popup when a prefix or `"` is pending. */
[[nodiscard]] ExecStatus popup_render_which_key(
    const Workspace* ws,
    CellGrid* grid,
    Arena* scratch
);
