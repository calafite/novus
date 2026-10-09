#pragma once

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/motion.h"
#include "selection/selection.h"

#include <stdint.h>

typedef enum : uint8_t {
    SEL_COPY_DOWN = 0,
    SEL_COPY_UP = 1,
} SelCopyDir;

/* ;  Each selection becomes the one-grapheme cell under its cursor. */
[[nodiscard]] ExecStatus sel_collapse_to_cursor(const Buffer* buf, SelectionSet* set);

/* Alt-;  Swaps anchor and head of every selection. */
[[nodiscard]] ExecStatus sel_flip(SelectionSet* set);

/* ,  Keeps only the primary selection. */
[[nodiscard]] ExecStatus sel_keep_primary(SelectionSet* set);

/* %  One forward selection over the whole buffer (a point at 0 when empty). */
[[nodiscard]] ExecStatus sel_select_all(const Buffer* buf, SelectionSet* set);

/*
 * C / Alt-C  Copies every selection count times onto the following (preceding) lines. A copy is
 * shifted by a multiple of the number of lines the selection spans and keeps the display column
 * of its anchor and cursor; destinations where either column does not fall exactly on a
 * grapheme boundary (line too short, wide glyph straddling) are skipped without consuming the
 * count, and copying stops at the first or last line. The last copy of the primary becomes the
 * primary. Display columns use ctx (tabstop, width mode).
 */
[[nodiscard]] ExecStatus sel_copy_to_line(
    const MotionCtx* ctx,
    SelectionSet* set,
    SelCopyDir dir,
    uint32_t count
);
