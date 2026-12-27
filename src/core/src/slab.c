/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#include "core/slab.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

constexpr uint32_t SLAB_DEFAULT_GROW_CAP = 16;

struct SlabPool {
    Allocator allocator;
    uint32_t element_size;
    uint32_t element_align;
    uint32_t stride;
    uint8_t* slots;
    uint8_t* slot_live;
    uint32_t capacity;
    uint32_t slots_capacity;
    uint32_t live_capacity;
    uint32_t bump_end;
    uint32_t live_count;
    uint32_t free_head;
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
    uint32_t new_capacity = 0;
    if (pool->capacity == 0) {
        new_capacity = SLAB_DEFAULT_GROW_CAP;
    } else if (pool->capacity > UINT32_MAX / 2) {
        new_capacity = UINT32_MAX;
    } else {
        new_capacity = pool->capacity * 2;
    }
    if ((uint64_t)new_capacity > (uint64_t)SIZE_MAX / (uint64_t)pool->stride) {
        return STATUS_ERR_OVERFLOW;
    }
    if (pool->slots_capacity < new_capacity) {
        uint64_t old_slots_bytes = (uint64_t)pool->slots_capacity * (uint64_t)pool->stride;
        uint64_t new_slots_bytes = (uint64_t)new_capacity * (uint64_t)pool->stride;
        void* next_slots = nullptr;
        ExecStatus status = allocator_realloc(
            pool->allocator, pool->slots, old_slots_bytes, new_slots_bytes,
            (uint64_t)pool->element_align, &next_slots
        );
        if (status != STATUS_OK) {
            return status;
        }
        pool->slots = (uint8_t*)next_slots;
        pool->slots_capacity = new_capacity;
    }
    if (pool->live_capacity < new_capacity) {
        void* next_live = nullptr;
        ExecStatus status = allocator_realloc(
            pool->allocator, pool->slot_live, (uint64_t)pool->live_capacity, (uint64_t)new_capacity,
            1, &next_live
        );
        if (status != STATUS_OK) {
            return status;
        }
        pool->slot_live = (uint8_t*)next_live;
        core_memset(
            pool->slot_live + pool->live_capacity, 0, (uint64_t)(new_capacity - pool->live_capacity)
        );
        pool->live_capacity = new_capacity;
    }
    pool->capacity = new_capacity;
    return STATUS_OK;
}

/**
 * create an allocator-backed fixed-stride slot pool with slot zero reserved as null.
 *
 * requires a nonzero element_size and a power-of-two element_align no greater than
 * alignof(max_align_t). leaves out_pool set to null on error.
 *
 * @param allocator valid allocator owning the pool handle and slot arrays
 * @param element_size size of each element in bytes, must be nonzero
 * @param element_align required element alignment, must be a power of two at most max_align_t
 * @param initial_capacity initial number of slots to allocate, or zero to defer allocation
 * @param out_pool non-null output receiving the created pool handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on stride or capacity overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus slab_create(
    Allocator allocator,
    uint32_t element_size,
    uint32_t element_align,
    uint32_t initial_capacity,
    SlabPool** out_pool
) {
    if (out_pool == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_pool = nullptr;
    if (!allocator_is_valid(allocator) || element_size == 0 || !is_pow2_u32(element_align)
        || element_align > (uint32_t)alignof(max_align_t)) {
        return STATUS_ERR_INVALID;
    }
    uint32_t min_stride = max_u32(element_size, (uint32_t)sizeof(uint32_t));
    uint32_t align_mask = element_align - 1;
    if (min_stride > UINT32_MAX - align_mask) {
        return STATUS_ERR_OVERFLOW;
    }
    uint32_t stride = (min_stride + align_mask) & ~align_mask;
    if (initial_capacity > 0
        && (uint64_t)initial_capacity > (uint64_t)SIZE_MAX / (uint64_t)stride) {
        return STATUS_ERR_OVERFLOW;
    }
    void* raw_pool = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, (uint64_t)sizeof(SlabPool), (uint64_t)alignof(SlabPool), &raw_pool
    );
    if (status != STATUS_OK) {
        return status;
    }
    SlabPool* pool = (SlabPool*)raw_pool;
    pool->allocator = allocator;
    pool->element_size = element_size;
    pool->element_align = element_align;
    pool->stride = stride;
    pool->bump_end = 1;
    if (initial_capacity > 0) {
        uint64_t slots_bytes = (uint64_t)initial_capacity * (uint64_t)stride;
        void* slots = nullptr;
        void* slot_live = nullptr;
        status = allocator_alloc_zero(allocator, slots_bytes, (uint64_t)element_align, &slots);
        if (status != STATUS_OK) {
            allocator_free(allocator, pool, (uint64_t)sizeof(SlabPool));
            return status;
        }
        status = allocator_alloc_zero(allocator, (uint64_t)initial_capacity, 1, &slot_live);
        if (status != STATUS_OK) {
            allocator_free(allocator, slots, slots_bytes);
            allocator_free(allocator, pool, (uint64_t)sizeof(SlabPool));
            return status;
        }
        pool->slots = (uint8_t*)slots;
        pool->slot_live = (uint8_t*)slot_live;
        pool->capacity = initial_capacity;
        pool->slots_capacity = initial_capacity;
        pool->live_capacity = initial_capacity;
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
    allocator_free(allocator, pool->slots, (uint64_t)pool->slots_capacity * (uint64_t)pool->stride);
    allocator_free(allocator, pool->slot_live, (uint64_t)pool->live_capacity);
    allocator_free(allocator, pool, (uint64_t)sizeof(SlabPool));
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
        core_memset(pool->slot_live, 0, (uint64_t)pool->live_capacity);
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
[[nodiscard]] ExecStatus slab_alloc(SlabPool* pool, uint32_t* out_index) {
    if (pool == nullptr || out_index == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (pool->free_head != 0) {
        uint32_t index = pool->free_head;
        assert(index > 0 && index < pool->bump_end);
        assert(pool->slot_live[index] == 0);
        uint8_t* slot = pool->slots + ((uint64_t)index * (uint64_t)pool->stride);
        uint32_t next_free = 0;
        core_memcpy(&next_free, slot, (uint64_t)sizeof(next_free));
        pool->free_head = next_free;
        core_memset(slot, 0, (uint64_t)pool->stride);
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
    uint32_t index = pool->bump_end;
    pool->bump_end += 1;
    uint8_t* slot = pool->slots + ((uint64_t)index * (uint64_t)pool->stride);
    core_memset(slot, 0, (uint64_t)pool->stride);
    pool->slot_live[index] = 1;
    pool->live_count += 1;
    *out_index = index;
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
void slab_free(SlabPool* pool, uint32_t index) {
    assert(pool != nullptr);
    assert(index > 0 && index < pool->bump_end);
    assert(pool->slot_live[index] == 1);
    pool->slot_live[index] = 0;
    uint8_t* slot = pool->slots + ((uint64_t)index * (uint64_t)pool->stride);
    core_memcpy(slot, &pool->free_head, (uint64_t)sizeof(pool->free_head));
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
[[nodiscard]] void* slab_get(SlabPool* pool, uint32_t index) {
    assert(pool != nullptr);
    assert(index > 0 && index < pool->bump_end);
    assert(pool->slot_live[index] == 1);
    return pool->slots + ((uint64_t)index * (uint64_t)pool->stride);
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
[[nodiscard]] const void* slab_get_const(const SlabPool* pool, uint32_t index) {
    assert(pool != nullptr);
    assert(index > 0 && index < pool->bump_end);
    assert(pool->slot_live[index] == 1);
    return pool->slots + ((uint64_t)index * (uint64_t)pool->stride);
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
[[nodiscard]] bool slab_is_live(const SlabPool* pool, uint32_t index) {
    if (pool == nullptr || index == 0 || index >= pool->bump_end) {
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
[[nodiscard]] uint32_t slab_capacity(const SlabPool* pool) {
    return pool == nullptr ? 0 : pool->capacity;
}

/**
 * return the number of currently live slots in the pool.
 *
 * @param pool target pool handle, or null
 * @return live slot count, or zero when pool is null
 */
[[nodiscard]] uint32_t slab_live_count(const SlabPool* pool) {
    return pool == nullptr ? 0 : pool->live_count;
}
