/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-31
 */
#include "core/slab.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>
#include <stddef.h>

static constexpr u32 SLAB_DEFAULT_GROW_CAP = 16;

struct SlabPool {
    Allocator allocator;
    u32 element_size;
    u32 element_align;
    u32 stride;
    u8* slots;
    u8* slot_live;
    u32 capacity;
    u32 slots_capacity;
    u32 live_capacity;
    u32 bump_end;
    u32 live_count;
    u32 free_head;
};

/**
 * double the slot and liveness arrays of a slab pool through its allocator.
 *
 * tracks backing capacities separately so partial reallocation failure leaves pool state valid
 * and leak-free.
 *
 * @param pool target slab pool requiring additional capacity
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW if capacity limits are
 * exceeded, or STATUS_ERR_OOM when reallocation fails
 */
[[nodiscard]] static ExecStatus slab_grow(SlabPool* pool) {
    if (pool->capacity == UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 new_capacity = 0;
    if (pool->capacity == 0) {
        new_capacity = SLAB_DEFAULT_GROW_CAP;
    } else if (pool->capacity > UINT32_MAX / 2) {
        new_capacity = UINT32_MAX;
    } else {
        new_capacity = pool->capacity * 2;
    }
    if (static_cast(u64, new_capacity)
        > static_cast(u64, SIZE_MAX) / static_cast(u64, pool->stride)) {
        return STATUS_ERR_OVERFLOW;
    }
    if (pool->slots_capacity < new_capacity) {
        u64 old_slots_bytes =
            static_cast(u64, pool->slots_capacity) * static_cast(u64, pool->stride);
        u64 new_slots_bytes = static_cast(u64, new_capacity) * static_cast(u64, pool->stride);
        void* next_slots = nullptr;
        ReallocSpec spec = {
            .memory = pool->slots,
            .old_size = old_slots_bytes,
            .new_size = new_slots_bytes,
            .alignment = static_cast(u64, pool->element_align),
        };
        ExecStatus status = allocator_realloc(pool->allocator, spec, &next_slots);
        if (status != STATUS_OK) {
            return status;
        }
        pool->slots = static_cast(u8*, next_slots);
        pool->slots_capacity = new_capacity;
    }
    if (pool->live_capacity < new_capacity) {
        void* next_live = nullptr;
        ReallocSpec spec = {
            .memory = pool->slot_live,
            .old_size = static_cast(u64, pool->live_capacity),
            .new_size = static_cast(u64, new_capacity),
            .alignment = 1,
        };
        ExecStatus status = allocator_realloc(pool->allocator, spec, &next_live);
        if (status != STATUS_OK) {
            return status;
        }
        pool->slot_live = static_cast(u8*, next_live);
        core_memset(
            pool->slot_live + pool->live_capacity, 0,
            static_cast(u64, new_capacity - pool->live_capacity)
        );
        pool->live_capacity = new_capacity;
    }
    pool->capacity = new_capacity;
    return STATUS_OK;
}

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
[[nodiscard]] ExecStatus slab_create(Allocator allocator, SlabSpec spec, SlabPool** out_pool) {
    if (out_pool == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_pool = nullptr;
    bool align_ok =
        is_pow2_u32(spec.elem_align) && spec.elem_align <= static_cast(u32, alignof(max_align_t));
    if (!allocator_is_valid(allocator) || spec.elem_size == 0) {
        return STATUS_ERR_INVALID;
    }
    if (!align_ok) {
        return STATUS_ERR_INVALID;
    }
    u32 min_stride = max_u32(spec.elem_size, static_cast(u32, sizeof(u32)));
    u32 align_mask = spec.elem_align - 1;
    if (min_stride > UINT32_MAX - align_mask) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 stride = (min_stride + align_mask) & ~align_mask;
    u64 max_cap = static_cast(u64, SIZE_MAX) / static_cast(u64, stride);
    if (static_cast(u64, spec.initial_cap) > max_cap) {
        return STATUS_ERR_OVERFLOW;
    }
    void* raw_pool = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(SlabPool)), static_cast(u64, alignof(SlabPool)),
        &raw_pool
    );
    if (status != STATUS_OK) {
        return status;
    }
    SlabPool* pool = static_cast(SlabPool*, raw_pool);
    pool->allocator = allocator;
    pool->element_size = spec.elem_size;
    pool->element_align = spec.elem_align;
    pool->stride = stride;
    pool->bump_end = 1;
    if (spec.initial_cap > 0) {
        u64 slots_bytes = static_cast(u64, spec.initial_cap) * static_cast(u64, stride);
        void* slots = nullptr;
        void* slot_live = nullptr;
        status =
            allocator_alloc_zero(allocator, slots_bytes, static_cast(u64, spec.elem_align), &slots);
        if (status != STATUS_OK) {
            allocator_free(allocator, pool, static_cast(u64, sizeof(SlabPool)));
            return status;
        }
        status = allocator_alloc_zero(allocator, static_cast(u64, spec.initial_cap), 1, &slot_live);
        if (status != STATUS_OK) {
            allocator_free(allocator, slots, slots_bytes);
            allocator_free(allocator, pool, static_cast(u64, sizeof(SlabPool)));
            return status;
        }
        pool->slots = static_cast(u8*, slots);
        pool->slot_live = static_cast(u8*, slot_live);
        pool->capacity = spec.initial_cap;
        pool->slots_capacity = spec.initial_cap;
        pool->live_capacity = spec.initial_cap;
    }
    *out_pool = pool;
    return STATUS_OK;
}

/**
 * release a slab pool and all backing slot storage.
 *
 * safely ignores a null pool pointer.
 *
 * @param pool handle to destroy, or null for a no-op
 */
void slab_destroy(SlabPool* pool) {
    if (pool == nullptr) {
        return;
    }
    Allocator allocator = pool->allocator;
    allocator_free(
        allocator, pool->slots,
        static_cast(u64, pool->slots_capacity) * static_cast(u64, pool->stride)
    );
    allocator_free(allocator, pool->slot_live, static_cast(u64, pool->live_capacity));
    allocator_free(allocator, pool, static_cast(u64, sizeof(SlabPool)));
}

/**
 * mark all slots dead and rewind the bump cursor while retaining allocated capacity.
 *
 * safely ignores a null pool pointer.
 *
 * @param pool target pool handle, or null for a no-op
 */
void slab_reset(SlabPool* pool) {
    if (pool == nullptr) {
        return;
    }
    pool->bump_end = 1;
    pool->live_count = 0;
    pool->free_head = 0;
    if (pool->live_capacity > 0) {
        core_memset(pool->slot_live, 0, static_cast(u64, pool->live_capacity));
    }
}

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
[[nodiscard]] ExecStatus slab_alloc(SlabPool* pool, u32* out_index) {
    if (pool == nullptr || out_index == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (pool->free_head != 0) {
        u32 index = pool->free_head;
        assert(index > 0 && index < pool->bump_end);
        assert(pool->slot_live[index] == 0);
        u8* slot = pool->slots + (static_cast(u64, index) * static_cast(u64, pool->stride));
        u32 next_free = 0;
        core_memcpy(&next_free, slot, static_cast(u64, sizeof(next_free)));
        pool->free_head = next_free;
        core_memset(slot, 0, static_cast(u64, pool->stride));
        pool->slot_live[index] = 1;
        pool->live_count += 1;
        *out_index = index;
        return STATUS_OK;
    }
    if (pool->bump_end >= pool->capacity) {
        ExecStatus status = slab_grow(pool);
        if (status != STATUS_OK) {
            return status;
        }
    }
    u32 index = pool->bump_end;
    pool->bump_end += 1;
    u8* slot = pool->slots + (static_cast(u64, index) * static_cast(u64, pool->stride));
    core_memset(slot, 0, static_cast(u64, pool->stride));
    pool->slot_live[index] = 1;
    pool->live_count += 1;
    *out_index = index;
    return STATUS_OK;
}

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
[[nodiscard]] ExecStatus slab_reserve(SlabPool* pool, u32 count) {
    if (pool == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u64 needed = static_cast(u64, pool->live_count) + static_cast(u64, count) + 1U;
    while (static_cast(u64, pool->capacity) < needed) {
        TRY(slab_grow(pool));
    }
    return STATUS_OK;
}

/**
 * return a live slot to the pool freelist.
 *
 * asserts that pool is non-null and index identifies a live slot.
 *
 * @param pool target pool handle
 * @param index nonzero index of a currently live slot
 */
void slab_free(SlabPool* pool, u32 index) {
    assert(pool != nullptr);
    assert(index > 0 && index < pool->bump_end);
    assert(pool->slot_live[index] == 1);
    pool->slot_live[index] = 0;
    u8* slot = pool->slots + (static_cast(u64, index) * static_cast(u64, pool->stride));
    core_memcpy(slot, &pool->free_head, static_cast(u64, sizeof(pool->free_head)));
    pool->free_head = index;
    assert(pool->live_count > 0);
    pool->live_count -= 1;
}

/**
 * return a mutable pointer to a live slot's element storage.
 *
 * asserts that pool is non-null and index identifies a live slot.
 *
 * @param pool target pool handle
 * @param index nonzero index of a currently live slot
 * @return aligned mutable pointer to the slot element
 */
[[nodiscard]] void* slab_get(SlabPool* pool, u32 index) {
    assert(pool != nullptr);
    assert(index > 0 && index < pool->bump_end);
    assert(pool->slot_live[index] == 1);
    return pool->slots + (static_cast(u64, index) * static_cast(u64, pool->stride));
}

/**
 * return a read-only pointer to a live slot's element storage.
 *
 * asserts that pool is non-null and index identifies a live slot.
 *
 * @param pool target pool handle
 * @param index nonzero index of a currently live slot
 * @return aligned read-only pointer to the slot element
 */
[[nodiscard]] const void* slab_get_const(const SlabPool* pool, u32 index) {
    assert(pool != nullptr);
    assert(index > 0 && index < pool->bump_end);
    assert(pool->slot_live[index] == 1);
    return pool->slots + (static_cast(u64, index) * static_cast(u64, pool->stride));
}

/**
 * test whether index currently refers to a live slot in the pool.
 *
 * returns false for null pool, index zero, or out-of-range indices.
 *
 * @param pool target pool handle, or null
 * @param index candidate slot index
 * @return true when the slot is currently allocated, false otherwise
 */
[[nodiscard]] bool slab_is_live(const SlabPool* pool, u32 index) {
    if (pool == nullptr || index == 0) {
        return false;
    }
    if (index >= pool->bump_end) {
        return false;
    }
    return pool->slot_live[index] == 1;
}

/**
 * return the total slot capacity currently allocated by the pool.
 *
 * @param pool target pool handle, or null
 * @return slot capacity including reserved slot zero, or zero when pool is null
 */
[[nodiscard]] u32 slab_capacity(const SlabPool* pool) {
    if (pool == nullptr) {
        return 0;
    }
    return pool->capacity;
}

/**
 * return the number of currently live slots in the pool.
 *
 * @param pool target pool handle, or null
 * @return live slot count, or zero when pool is null
 */
[[nodiscard]] u32 slab_live_count(const SlabPool* pool) {
    if (pool == nullptr) {
        return 0;
    }
    return pool->live_count;
}
