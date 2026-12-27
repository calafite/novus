/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/types.h"
#include "selection/selection.h"

typedef struct {
    u64 start;
    u64 end;
    bool is_eof;
} CursorCell;

/**
 * snap a byte offset downward to the nearest grapheme cluster boundary.
 *
 * reads a window around position and doubles it while the answer falls near a window edge, up
 * to 1 MiB per side. scratch memory is rewound before return.
 *
 * @param buffer non-null buffer to inspect
 * @param scratch non-null arena used for temporary reads
 * @param position byte offset to snap, clamped to buffer length
 * @param out_position non-null output receiving the snapped offset
 * @return execution status; STATUS_OK on success or buffer/arena failure
 */
[[nodiscard]] ExecStatus sel_snap_grapheme(
    const Buffer* buffer,
    Arena* scratch,
    u64 position,
    u64* out_position
);

/**
 * snap both endpoints of a selection downward to grapheme boundaries.
 *
 * @param buffer non-null buffer to inspect
 * @param scratch non-null arena used for temporary reads
 * @param selection non-null selection to update in place
 * @return execution status; STATUS_OK on success or buffer/arena failure
 */
[[nodiscard]] ExecStatus sel_snap(const Buffer* buffer, Arena* scratch, Selection* selection);

/**
 * compute the block cursor grapheme cell implied by a selection.
 *
 * forward selections use the grapheme ending at head. backward or empty selections use the
 * grapheme starting at head, or the virtual end-of-file cell when head equals buffer length.
 *
 * @param buffer non-null buffer to inspect
 * @param scratch non-null arena used for temporary reads
 * @param selection selection whose head locates the cursor cell
 * @param out_cell non-null output receiving the resolved cursor cell
 * @return execution status; STATUS_OK on success or buffer/arena failure
 */
[[nodiscard]] ExecStatus sel_cursor_cell(
    const Buffer* buffer,
    Arena* scratch,
    Selection selection,
    CursorCell* out_cell
);
