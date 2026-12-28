/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"
#include "text/width.h"

typedef struct {
    u64 line_start;
    u64 byte_in_line;
    u64 visual_row;
    u64 visual_col;
} LayoutCheckpoint;

struct LayoutCache {
    Allocator allocator;
    ByteBuffer* checkpoints;
    u64 key_cols;
    u64 key_virt_epoch;
    u64 key_virt_count;
    u8 key_tabstop;
    WidthMode key_width_mode;
    bool key_wrap;
    bool key_wordwrap;
    bool key_valid;
};
