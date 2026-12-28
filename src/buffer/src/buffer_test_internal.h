/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "core/types.h"

typedef struct {
    u32 live_nodes;
    u32 node_capacity;
} BufferTreeStats;

/**
 * assert structural, balance, line count, and backing slice invariants on the active piece tree.
 *
 * @param buffer non-null buffer handle to verify
 */
void buffer_verify_invariants(const Buffer* buffer);

/**
 * return live node count and backing slab capacity for the buffer piece tree.
 *
 * @param buffer non-null buffer handle to inspect
 * @return value copy of the piece tree slab counters
 */
[[nodiscard]] BufferTreeStats buffer_tree_stats(const Buffer* buffer);

/**
 * snap a buffer byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param buffer non-null buffer handle
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
[[nodiscard]] u64 buffer_snap_codepoint_floor(const Buffer* buffer, u64 offset);

/**
 * snap a buffer byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param buffer non-null buffer handle
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
[[nodiscard]] u64 buffer_snap_codepoint_ceil(const Buffer* buffer, u64 offset);
