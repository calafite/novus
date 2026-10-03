#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/types.h"
#include "selection/selection.h"

#include <stdint.h>

typedef struct {
    uint64_t start;
    uint64_t end;
    bool is_eof;
} CursorCell;

/*
 * Reads a window around the position and doubles it while the answer lies within a few bytes
 * of a window edge (where truncation can fake a break), up to 1 MiB per side; clusters longer
 * than that are cut. Scratch memory is rewound before return.
 */
[[nodiscard]] ExecStatus sel_snap_grapheme(
    const Buffer* buf,
    Arena* scratch,
    uint64_t pos,
    uint64_t* out_pos
);
[[nodiscard]] ExecStatus sel_snap(
    const Buffer* buf,
    Arena* scratch,
    Selection* sel
);

/*
 * Forward selection: the grapheme ending at the head. Backward or zero-width selection: the
 * grapheme starting at the head, or the virtual end-of-file cell [total, total) when the head
 * is at the end of the buffer. The head is snapped to a grapheme boundary first.
 */
[[nodiscard]] ExecStatus sel_cursor_cell(
    const Buffer* buf,
    Arena* scratch,
    Selection sel,
    CursorCell* out_cell
);
