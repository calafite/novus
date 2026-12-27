/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"

#include <stdint.h>

typedef struct {
    uint32_t elem_size;
    uint32_t elem_align;
    uint32_t stride;
    uint8_t* slots;
    uint8_t* slot_live;
    uint32_t cap;
    uint32_t bump_end;
    uint32_t live_count;
    uint32_t free_head;
    uint32_t last_compact_cap;
} SlabPool;

[[nodiscard]] ExecStatus slab_init(
    SlabPool* pool,
    uint32_t elem_size,
    uint32_t elem_align,
    uint32_t initial_cap
);
void slab_destroy(SlabPool* pool);
void slab_reset(SlabPool* pool);
[[nodiscard]] ExecStatus slab_alloc(SlabPool* pool, uint32_t* out_idx);
void slab_free(SlabPool* pool, uint32_t idx);
void* slab_get(SlabPool* pool, uint32_t idx);
const void* slab_get_const(const SlabPool* pool, uint32_t idx);
bool slab_is_live(const SlabPool* pool, uint32_t idx);
