/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-30
 */
#pragma once

#include "buffer/buffer.h"
#include "core/types.h"

typedef struct {
    u32 live_nodes;
    u32 node_capacity;
} BufferTreeStats;

typedef void (*BufferSaveHook)(void* context, bool target_exists);
typedef void (*BufferPublishHook)(void* context, ByteSlice path);
typedef ExecStatus (*BufferSyncHook)(void* context, ByteSlice path);

typedef struct {
    BufferSaveHook hook;
    BufferPublishHook temp_hook;
    BufferPublishHook publish_hook;
    BufferPublishHook inplace_hook;
    BufferPublishHook fallback_hook;
    BufferPublishHook postwrite_hook;
    BufferSyncHook sync_hook;
    BufferSyncHook state_sync_hook;
    bool unsupported_publish;
    bool deny_sibling;
    bool fail_sibling_copy;
    bool deny_state;
    bool fail_write;
    void* context;
} BufferSaveInjection;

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

/**
 * save a buffer and invoke test hooks at conflict and publication boundaries.
 *
 * @param buffer buffer handle to save
 * @param scratch scratch arena for filesystem path operations
 * @param override_path optional destination path
 * @param force true to skip the accepted-state comparison
 * @param hook optional callback used to inject a concurrent target change
 * @param context opaque callback context
 * @return save status, including conflict when publication is unsafe
 */
[[nodiscard]] ExecStatus buffer_save_with_hook(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice override_path,
    bool force,
    const BufferSaveInjection* injection
);
