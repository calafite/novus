/*
 * author: Walter Linhares
 * created: 2026-10-09
 * modified: 2027-01-01
 */
#pragma once

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/motion.h"
#include "selection/selection.h"

typedef enum : u8 {
    SEL_COPY_DOWN = 0,
    SEL_COPY_UP = 1,
} SelCopyDir;

/**
 * collapse every selection in a set to its block cursor cell and re-normalize.
 *
 * @param buffer non-null buffer providing grapheme boundaries
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] ExecStatus sel_collapse_cursor(const Buffer* buffer, SelectionSet* set);

/**
 * reverse the anchor and head direction of every selection in a set.
 *
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success
 */
[[nodiscard]] ExecStatus sel_set_flip(SelectionSet* set);

/**
 * discard all selections except the primary one.
 *
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus sel_keep_primary(SelectionSet* set);

/**
 * replace a selection set with a single selection covering the entire buffer.
 *
 * @param buffer non-null buffer whose full byte range is selected
 * @param set non-null selection set updated in place
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus sel_select_all(const Buffer* buffer, SelectionSet* set);

/**
 * copy every selection upward or downward by line count steps.
 *
 * skips lines where anchor or cursor display columns do not align on a grapheme boundary
 * without consuming count, stops at buffer edges, and marks the last copy of primary as primary.
 *
 * @param context non-null motion context describing buffer, tabstop, and width mode
 * @param set non-null selection set augmented and normalized in place; unchanged on failure
 * @param direction upward or downward copy direction
 * @param count positive number of copies to create per selection
 * @return execution status; STATUS_OK on success or read/allocation error
 */
[[nodiscard]] ExecStatus sel_copy_line(
    const MotionCtx* context,
    SelectionSet* set,
    SelCopyDir direction,
    u32 count
);
