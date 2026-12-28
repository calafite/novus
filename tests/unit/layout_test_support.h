/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "term/layout.h"

typedef struct {
    u64 line_start;
    u64 byte_in_line;
    u64 visual_row;
    u64 visual_col;
} LayoutTestCheckpoint;

[[nodiscard]] u64 layout_test_checkpoint_count(const LayoutCache* cache);
[[nodiscard]] LayoutTestCheckpoint layout_test_checkpoint_at(const LayoutCache* cache, u64 index);
[[nodiscard]] u64 layout_test_checkpoints_copy(
    const LayoutCache* cache,
    LayoutTestCheckpoint* out,
    u64 capacity
);
