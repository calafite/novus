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

[[nodiscard]] ExecStatus sel_collapse_to_cursor(const Buffer* buf, SelectionSet* set);
[[nodiscard]] ExecStatus sel_flip(SelectionSet* set);
[[nodiscard]] ExecStatus sel_keep_primary(SelectionSet* set);
[[nodiscard]] ExecStatus sel_select_all(const Buffer* buf, SelectionSet* set);

/*
 * Copies whose anchor or cursor display column does not fall on a grapheme boundary are skipped
 * without consuming count; stops at the first or last line; last copy of primary becomes primary.
 */
[[nodiscard]] ExecStatus sel_copy_to_line(
    const MotionCtx* ctx,
    SelectionSet* set,
    SelCopyDir dir,
    uint32_t count
);
