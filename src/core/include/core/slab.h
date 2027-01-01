/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-31
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

typedef struct SlabPool SlabPool;

typedef struct {
    u32 elem_size;
    u32 elem_align;
    u32 initial_cap;
} SlabSpec;

/**
 * create an allocator-backed fixed-stride slot pool with slot zero reserved as null.
 *
 * requires a nonzero spec.elem_size and a power-of-two spec.elem_align no greater than
 * alignof(max_align_t). leaves out_pool set to null on error.
 *
 * @param allocator valid allocator owning the pool handle and slot arrays
 * @param spec element size, alignment, and initial slot capacity
 * @param out_pool non-null output receiving the created pool handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on stride or capacity overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus slab_create(Allocator allocator, SlabSpec spec, SlabPool** out_pool);

/**
 * release a slab pool and all backing slot storage.
 *
 * safely ignores a null pool pointer.
 *
 * @param pool handle to destroy, or null for a no-op
 */
void slab_destroy(SlabPool* pool);

/**
 * mark all slots dead and rewind the bump cursor while retaining allocated capacity.
 *
 * safely ignores a null pool pointer.
 *
 * @param pool target pool handle, or null for a no-op
 */
void slab_reset(SlabPool* pool);

/**
 * allocate a zero-initialized slot and write its nonzero index to out_index.
 *
 * reuses freed slots in lifo order before bumping into unused capacity.
 *
 * @param pool target pool handle
 * @param out_index non-null output receiving the allocated slot index
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null arguments,
 * STATUS_ERR_OVERFLOW if the pool reaches UINT32_MAX or SIZE_MAX, or STATUS_ERR_OOM when growth
 * fails
 */
[[nodiscard]] ExecStatus slab_alloc(SlabPool* pool, u32* out_index);

/**
 * make room so that the next count slot allocations cannot fail.
 *
 * costs nothing when the pool already has the room. leaves the pool usable on failure.
 *
 * @param pool target pool handle
 * @param count number of allocations to guarantee
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for a null pool,
 * STATUS_ERR_OVERFLOW if the pool reaches UINT32_MAX or SIZE_MAX, or STATUS_ERR_OOM when growth
 * fails
 */
[[nodiscard]] ExecStatus slab_reserve(SlabPool* pool, u32 count);

/**
 * return a live slot to the pool freelist.
 *
 * asserts that pool is non-null and index identifies a live slot.
 *
 * @param pool target pool handle
 * @param index nonzero index of a currently live slot
 */
void slab_free(SlabPool* pool, u32 index);

/**
 * return a mutable pointer to a live slot's element storage.
 *
 * asserts that pool is non-null and index identifies a live slot.
 *
 * @param pool target pool handle
 * @param index nonzero index of a currently live slot
 * @return aligned mutable pointer to the slot element
 */
[[nodiscard]] void* slab_get(SlabPool* pool, u32 index);

/**
 * return a read-only pointer to a live slot's element storage.
 *
 * asserts that pool is non-null and index identifies a live slot.
 *
 * @param pool target pool handle
 * @param index nonzero index of a currently live slot
 * @return aligned read-only pointer to the slot element
 */
[[nodiscard]] const void* slab_get_const(const SlabPool* pool, u32 index);

/**
 * test whether index currently refers to a live slot in the pool.
 *
 * returns false for null pool, index zero, or out-of-range indices.
 *
 * @param pool target pool handle, or null
 * @param index candidate slot index
 * @return true when the slot is currently allocated, false otherwise
 */
[[nodiscard]] bool slab_is_live(const SlabPool* pool, u32 index);

/**
 * return the total slot capacity currently allocated by the pool.
 *
 * @param pool target pool handle, or null
 * @return slot capacity including reserved slot zero, or zero when pool is null
 */
[[nodiscard]] u32 slab_capacity(const SlabPool* pool);

/**
 * return the number of currently live slots in the pool.
 *
 * @param pool target pool handle, or null
 * @return live slot count, or zero when pool is null
 */
[[nodiscard]] u32 slab_live_count(const SlabPool* pool);
