/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#include "core/slab.h"

#include "core/types.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

constexpr uint32_t SLAB_DEFAULT_GROW_CAP = 16;

static ExecStatus slab_grow(SlabPool* pool) {
    if (pool->cap == UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint32_t new_cap = 0;
    if (pool->cap == 0) {
        new_cap = SLAB_DEFAULT_GROW_CAP;
    } else if (pool->cap > UINT32_MAX / 2) {
        new_cap = UINT32_MAX;
    } else {
        new_cap = pool->cap * 2;
    }
    if ((uint64_t)new_cap > (uint64_t)SIZE_MAX / (uint64_t)pool->stride) {
        return STATUS_ERR_OVERFLOW;
    }
    uint8_t* new_slots = realloc(pool->slots, (size_t)((uint64_t)new_cap * (uint64_t)pool->stride));
    if (new_slots == nullptr) {
        return STATUS_ERR_OOM;
    }
    pool->slots = new_slots;
    uint8_t* new_live = realloc(pool->slot_live, (size_t)new_cap);
    if (new_live == nullptr) {
        return STATUS_ERR_OOM;
    }
    pool->slot_live = new_live;
    memset(pool->slot_live + pool->cap, 0, (size_t)(new_cap - pool->cap));
    pool->cap = new_cap;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus slab_init(
    SlabPool* pool,
    uint32_t elem_size,
    uint32_t elem_align,
    uint32_t initial_cap
) {
    assert(pool != nullptr);
    assert(elem_size > 0);
    assert(is_pow2_u32(elem_align));
    assert(elem_align <= (uint32_t)alignof(max_align_t));
    *pool = (SlabPool){ 0 };
    uint32_t min_stride = max_u32(elem_size, (uint32_t)sizeof(uint32_t));
    uint32_t mask = elem_align - 1;
    if (min_stride > UINT32_MAX - mask) {
        return STATUS_ERR_OVERFLOW;
    }
    uint32_t stride = (min_stride + mask) & ~mask;
    pool->elem_size = elem_size;
    pool->elem_align = elem_align;
    pool->stride = stride;
    pool->bump_end = 1;
    if (initial_cap > 0) {
        if ((uint64_t)initial_cap > (uint64_t)SIZE_MAX / (uint64_t)stride) {
            *pool = (SlabPool){ 0 };
            return STATUS_ERR_OVERFLOW;
        }
        uint8_t* slots = calloc((size_t)initial_cap, (size_t)stride);
        uint8_t* slot_live = calloc((size_t)initial_cap, 1);
        if (slots == nullptr || slot_live == nullptr) {
            free(slots);
            free(slot_live);
            *pool = (SlabPool){ 0 };
            return STATUS_ERR_OOM;
        }
        pool->slots = slots;
        pool->slot_live = slot_live;
        pool->cap = initial_cap;
        pool->last_compact_cap = initial_cap;
    }
    return STATUS_OK;
}

void slab_destroy(SlabPool* pool) {
    assert(pool != nullptr);
    free(pool->slots);
    free(pool->slot_live);
    *pool = (SlabPool){ 0 };
}

void slab_reset(SlabPool* pool) {
    assert(pool != nullptr);
    pool->bump_end = 1;
    pool->live_count = 0;
    pool->free_head = 0;
    if (pool->cap > 0) {
        memset(pool->slot_live, 0, (size_t)pool->cap);
    }
}

[[nodiscard]] ExecStatus slab_alloc(SlabPool* pool, uint32_t* out_idx) {
    assert(pool != nullptr);
    assert(out_idx != nullptr);
    if (pool->free_head != 0) {
        uint32_t idx = pool->free_head;
        assert(idx > 0 && idx < pool->bump_end);
        assert(pool->slot_live[idx] == 0);
        uint8_t* slot = pool->slots + ((uint64_t)idx * (uint64_t)pool->stride);
        uint32_t next_free = 0;
        memcpy(&next_free, slot, sizeof(next_free));
        pool->free_head = next_free;
        memset(slot, 0, (size_t)pool->stride);
        pool->slot_live[idx] = 1;
        pool->live_count += 1;
        *out_idx = idx;
        return STATUS_OK;
    }
    if (pool->bump_end >= pool->cap) {
        ExecStatus st = slab_grow(pool);
        if (st != STATUS_OK) {
            return st;
        }
    }
    uint32_t idx = pool->bump_end;
    pool->bump_end += 1;
    uint8_t* slot = pool->slots + ((uint64_t)idx * (uint64_t)pool->stride);
    memset(slot, 0, (size_t)pool->stride);
    pool->slot_live[idx] = 1;
    pool->live_count += 1;
    *out_idx = idx;
    return STATUS_OK;
}

void slab_free(SlabPool* pool, uint32_t idx) {
    assert(pool != nullptr);
    assert(idx > 0 && idx < pool->bump_end);
    assert(pool->slot_live[idx] == 1);
    pool->slot_live[idx] = 0;
    uint8_t* slot = pool->slots + ((uint64_t)idx * (uint64_t)pool->stride);
    memcpy(slot, &pool->free_head, sizeof(pool->free_head));
    pool->free_head = idx;
    assert(pool->live_count > 0);
    pool->live_count -= 1;
}

void* slab_get(SlabPool* pool, uint32_t idx) {
    assert(pool != nullptr);
    assert(idx > 0 && idx < pool->bump_end);
    assert(pool->slot_live[idx] == 1);
    return pool->slots + ((uint64_t)idx * (uint64_t)pool->stride);
}

const void* slab_get_const(const SlabPool* pool, uint32_t idx) {
    assert(pool != nullptr);
    assert(idx > 0 && idx < pool->bump_end);
    assert(pool->slot_live[idx] == 1);
    return pool->slots + ((uint64_t)idx * (uint64_t)pool->stride);
}

bool slab_is_live(const SlabPool* pool, uint32_t idx) {
    assert(pool != nullptr);
    if (idx == 0 || idx >= pool->bump_end) {
        return false;
    }
    return pool->slot_live[idx] == 1;
}
