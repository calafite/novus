/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#include "layout_test_support.h"

#include "term/src/layout_cache_internal.h"

#include <assert.h>

/** return the number of checkpoints available for test inspection. */
[[nodiscard]] u64 layout_test_checkpoint_count(const LayoutCache* cache) {
    assert(cache != nullptr);
    return byte_buffer_length(cache->checkpoints) / static_cast(u64, sizeof(LayoutCheckpoint));
}

/**
 * copy one checkpoint for test inspection without borrowing cache storage.
 * an index outside the cache asserts in debug builds and returns zero otherwise.
 */
[[nodiscard]] LayoutTestCheckpoint layout_test_checkpoint_at(const LayoutCache* cache, u64 index) {
    assert(cache != nullptr);
    const u64 count = layout_test_checkpoint_count(cache);
    assert(index < count);
    if (index >= count) {
        return (LayoutTestCheckpoint){ 0 };
    }
    const LayoutCheckpoint* items =
        reinterpret_cast(const LayoutCheckpoint*, byte_buffer_data(cache->checkpoints));
    const LayoutCheckpoint entry = items[index];
    return (LayoutTestCheckpoint){
        .line_start = entry.line_start,
        .byte_in_line = entry.byte_in_line,
        .visual_row = entry.visual_row,
        .visual_col = entry.visual_col,
    };
}

/**
 * copy at most capacity checkpoints and return the number written.
 * a positive capacity requires a writable output array of that size.
 */
[[nodiscard]] u64 layout_test_checkpoints_copy(
    const LayoutCache* cache,
    LayoutTestCheckpoint* out,
    u64 capacity
) {
    assert(cache != nullptr);
    assert(out != nullptr || capacity == 0);
    const u64 count = layout_test_checkpoint_count(cache);
    const u64 copied = min_u64(count, capacity);
    for (u64 index = 0; index < copied; index += 1U) {
        out[index] = layout_test_checkpoint_at(cache, index);
    }
    return copied;
}
