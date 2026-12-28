/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#include "ui/hit_map.h"

#include "core/byte_buffer.h"
#include "core/slice.h"

#include <string.h>

struct HitMap {
    Allocator allocator;
    ByteBuffer* regions;
};

/**
 * reports whether a terminal cell coordinate falls inside a screen rectangle.
 *
 * @param rect screen rectangle to test.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @return true when the cell lies within the rectangle bounds.
 */
[[nodiscard]] static bool rect_contains(ViewRect rect, u16 column, u16 row) {
    u32 col_value = static_cast(u32, column);
    u32 row_value = static_cast(u32, row);
    bool in_column = column >= rect.x && col_value < static_cast(u32, rect.x) + rect.w;
    bool in_row = row >= rect.y && row_value < static_cast(u32, rect.y) + rect.h;
    return in_column && in_row;
}

/**
 * returns a read-only pointer to the region array inside the backing buffer.
 *
 * @param map non-null hit map handle.
 * @return pointer to the first region, or null when empty.
 */
[[nodiscard]] static const HitRegion* region_items(const HitMap* map) {
    const u8* raw = byte_buffer_data(map->regions);
    if (raw == nullptr) {
        return nullptr;
    }
    return reinterpret_cast(const HitRegion*, raw);
}

/**
 * allocates an empty hit map backed by the supplied allocator.
 *
 * @param allocator valid allocator owning the handle and backing buffer.
 * @param out_map non-null output receiving the created hit map handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus hit_map_create(Allocator allocator, HitMap** out_map) {
    if (out_map == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_map = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    HitMap* map = nullptr;
    TRY(allocator_new(allocator, HitMap, &map));
    map->allocator = allocator;
    ExecStatus status = byte_buffer_create(allocator, 0U, &map->regions);
    if (status != STATUS_OK) {
        allocator_delete(allocator, HitMap, map);
        return status;
    }
    *out_map = map;
    return STATUS_OK;
}

/**
 * releases a hit map and its backing storage.
 *
 * @param map hit map handle to destroy, or null for a no-op.
 */
void hit_map_destroy(HitMap* map) {
    if (map == nullptr) {
        return;
    }
    Allocator allocator = map->allocator;
    byte_buffer_destroy(map->regions);
    allocator_delete(allocator, HitMap, map);
}

/**
 * clears all recorded hit regions without releasing underlying capacity.
 *
 * @param map hit map handle to reset, or null for a no-op.
 */
void hit_map_clear(HitMap* map) {
    if (map == nullptr) {
        return;
    }
    byte_buffer_clear(map->regions);
}

/**
 * appends a clickable region to the hit map in paint order.
 *
 * @param map non-null hit map handle to update.
 * @param rect screen-space cell rectangle of the interactive element.
 * @param kind interactive element category.
 * @param index element-specific target identifier or list index.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus hit_map_push(HitMap* map, ViewRect rect, HitKind kind, u32 index) {
    if (map == nullptr) {
        return STATUS_ERR_INVALID;
    }
    HitRegion region = { .rect = rect, .kind = kind, .index = index };
    ByteSlice bytes =
        slice_from_parts(reinterpret_cast(const u8*, &region), static_cast(u64, sizeof(region)));
    return byte_buffer_append(map->regions, bytes);
}

/**
 * finds the topmost recorded hit region containing a terminal cell.
 *
 * @param map hit map handle to query, or null.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @return topmost matching hit region, or null when no region contains the cell.
 */
[[nodiscard]] const HitRegion* hit_map_find(const HitMap* map, u16 column, u16 row) {
    if (map == nullptr) {
        return nullptr;
    }
    u64 count = hit_map_count(map);
    const HitRegion* items = region_items(map);
    for (u64 index = count; index > 0U; index -= 1U) {
        const HitRegion* region = &items[index - 1U];
        if (rect_contains(region->rect, column, row)) {
            return region;
        }
    }
    return nullptr;
}

/**
 * returns the number of recorded hit regions currently stored in the map.
 *
 * @param map hit map handle to inspect, or null.
 * @return region count, or zero when map is null.
 */
[[nodiscard]] u64 hit_map_count(const HitMap* map) {
    if (map == nullptr) {
        return 0U;
    }
    return byte_buffer_length(map->regions) / static_cast(u64, sizeof(HitRegion));
}

/**
 * copies the hit region at index into out_region.
 *
 * @param map hit map handle to inspect, or null.
 * @param index zero-based region index.
 * @param out_region non-null output receiving the copied region.
 * @return true when index is in bounds and copied, false otherwise.
 */
[[nodiscard]] bool hit_map_at(const HitMap* map, u64 index, HitRegion* out_region) {
    if (map == nullptr || out_region == nullptr) {
        return false;
    }
    if (index >= hit_map_count(map)) {
        return false;
    }
    const HitRegion* items = region_items(map);
    memcpy(out_region, &items[index], sizeof(*out_region));
    return true;
}
