/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"
#include "term/layout.h"

/**
 * identifies the interactive UI element represented by a recorded hit region.
 */
typedef enum : u8 {
    HIT_TAB = 0,
    HIT_TAB_CLOSE,
    HIT_STATUS_DIAG,
    HIT_PICKER_ITEM,
    HIT_POPUP_ITEM,
    HIT_PROMPT_ITEM,
} HitKind;

/**
 * describes a clickable rectangle recorded during the last rendered frame.
 * the index holds a buffer identifier for tab items, a view identifier for
 * status diagnostics, or a match index for list overlays. regions appended later
 * sit on top in paint order.
 */
typedef struct {
    ViewRect rect;
    HitKind kind;
    u32 index;
} HitRegion;

typedef struct HitMap HitMap;

/**
 * allocates an empty hit map backed by the supplied allocator.
 *
 * leaves out_map set to null on error.
 *
 * @param allocator valid allocator owning the handle and backing buffer.
 * @param out_map non-null output receiving the created hit map handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus hit_map_create(Allocator allocator, HitMap** out_map);

/**
 * releases a hit map and its backing storage.
 *
 * safely ignores a null hit map pointer.
 *
 * @param map hit map handle to destroy, or null for a no-op.
 */
void hit_map_destroy(HitMap* map);

/**
 * clears all recorded hit regions without releasing underlying capacity.
 *
 * safely ignores a null hit map pointer.
 *
 * @param map hit map handle to reset, or null for a no-op.
 */
void hit_map_clear(HitMap* map);

/**
 * appends a clickable region to the hit map in paint order.
 *
 * @param map non-null hit map handle to update.
 * @param rect screen-space cell rectangle of the interactive element.
 * @param kind interactive element category.
 * @param index element-specific target identifier or list index.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus hit_map_push(HitMap* map, ViewRect rect, HitKind kind, u32 index);

/**
 * finds the topmost recorded hit region containing a terminal cell.
 *
 * @param map hit map handle to query, or null.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 * @return topmost matching hit region, or null when no region contains the cell.
 */
[[nodiscard]] const HitRegion* hit_map_find(const HitMap* map, u16 column, u16 row);

/**
 * returns the number of recorded hit regions currently stored in the map.
 *
 * @param map hit map handle to inspect, or null.
 * @return region count, or zero when map is null.
 */
[[nodiscard]] u64 hit_map_count(const HitMap* map);

/**
 * copies the hit region at index into out_region.
 *
 * @param map hit map handle to inspect, or null.
 * @param index zero-based region index.
 * @param out_region non-null output receiving the copied region.
 * @return true when index is in bounds and copied, false otherwise.
 */
[[nodiscard]] bool hit_map_at(const HitMap* map, u64 index, HitRegion* out_region);
