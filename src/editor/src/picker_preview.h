/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "picker.h"
#include "term/grid.h"

typedef struct {
    u16 x;
    u16 y;
    u16 w;
    u16 h;
} PickerPreviewRect;

/**
 * release all cached preview buffers and syntax state tables.
 *
 * safely ignores a null cache pointer.
 *
 * @param cache preview cache handle to destroy, or null for a no-op.
 */
void picker_preview_destroy(PickerPreviewCache* cache);

/**
 * invalidate cached preview content so the next draw reloads from buffer or disk.
 *
 * safely ignores a null cache pointer.
 *
 * @param cache preview cache handle to clear, or null for a no-op.
 */
void picker_preview_clear(PickerPreviewCache* cache);

/**
 * report whether the currently selected picker item resolves to a previewable file path.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @return true when a selected item has a file path or references a buffer with a path.
 */
[[nodiscard]] bool picker_preview_has_target(const Workspace* workspace);

/**
 * render the syntax-highlighted preview pane for the selected picker item inside rect.
 *
 * @param workspace active workspace supplying picker state, buffers, and theme.
 * @param grid destination cell grid receiving preview cells.
 * @param frame per-frame scratch arena used for temporary filesystem probes.
 * @param rect interior rectangle allocated to the preview pane.
 * @return success on completion, or a grid or allocation error.
 */
[[nodiscard]] ExecStatus picker_preview_draw(
    Workspace* workspace,
    CellGrid* grid,
    Arena* frame,
    PickerPreviewRect rect
);
