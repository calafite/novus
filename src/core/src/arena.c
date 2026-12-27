/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#include "core/arena.h"

#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

constexpr uint64_t BLOCK_HDR_ALIGN = (uint64_t)alignof(max_align_t);
constexpr uint64_t BLOCK_HDR_MASK = BLOCK_HDR_ALIGN - 1;
constexpr uint64_t BLOCK_HDR_SIZE = (sizeof(ArenaBlock) + BLOCK_HDR_MASK) & ~BLOCK_HDR_MASK;

static ArenaBlock* alloc_block(uint64_t cap) {
    if (cap > (uint64_t)SIZE_MAX - BLOCK_HDR_SIZE) {
        return nullptr;
    }
    ArenaBlock* blk = malloc((size_t)(BLOCK_HDR_SIZE + cap));
    if (blk == nullptr) {
        return nullptr;
    }
    blk->next = nullptr;
    blk->base = (uint8_t*)blk + BLOCK_HDR_SIZE;
    blk->cap = cap;
    blk->used = 0;
    return blk;
}

static bool try_alloc_in_block(ArenaBlock* block, uint64_t size, uint64_t align, void** out) {
    if (block->cap == 0 || block->base == nullptr) {
        return false;
    }
    uintptr_t cur_addr = (uintptr_t)block->base + (uintptr_t)block->used;
    uintptr_t mask = (uintptr_t)(align - 1);
    uint64_t rem = (uint64_t)(cur_addr & mask);
    uint64_t pad = rem == 0 ? 0 : align - rem;
    uint64_t avail = block->cap - block->used;
    if (pad > avail || size > avail - pad) {
        return false;
    }
    uint64_t offset = block->used + pad;
    *out = block->base + offset;
    block->used = offset + size;
    return true;
}

[[nodiscard]] ExecStatus arena_init(Arena* arena, uint64_t default_block_cap) {
    assert(arena != nullptr);
    if (default_block_cap == 0) {
        return STATUS_ERR_INVALID;
    }
    ArenaBlock* first = alloc_block(default_block_cap);
    if (first == nullptr) {
        *arena = (Arena){ 0 };
        return STATUS_ERR_OOM;
    }
    *arena = (Arena){
        .head = first,
        .current = first,
        .inline_block = { 0 },
        .default_block_cap = default_block_cap,
        .owns_blocks = true,
    };
    return STATUS_OK;
}

void arena_init_buffer(Arena* arena, MutByteSlice backing) {
    assert(arena != nullptr);
    assert(backing.ptr != nullptr || backing.len == 0);
    *arena = (Arena){
        .head = nullptr,
        .current = nullptr,
        .inline_block = {
            .next = nullptr,
            .base = backing.ptr,
            .cap = backing.len,
            .used = 0,
        },
        .default_block_cap = 0,
        .owns_blocks = false,
    };
}

ArenaMark arena_mark(const Arena* arena) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        return (ArenaMark){ .block = nullptr, .used = arena->inline_block.used };
    }
    assert(arena->current != nullptr);
    return (ArenaMark){ .block = arena->current, .used = arena->current->used };
}

void arena_rewind(Arena* arena, ArenaMark mark) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        assert(mark.block == nullptr);
        assert(mark.used <= arena->inline_block.used);
        arena->inline_block.used = mark.used;
        return;
    }
    assert(mark.block != nullptr);
    assert(mark.used <= mark.block->cap);
    if (mark.block == arena->current) {
        assert(mark.used <= mark.block->used);
    }
    mark.block->used = mark.used;
    ArenaBlock* blk = mark.block->next;
    while (blk != nullptr) {
        blk->used = 0;
        blk = blk->next;
    }
    arena->current = mark.block;
}

void arena_reset(Arena* arena) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        arena->inline_block.used = 0;
        return;
    }
    ArenaBlock* blk = arena->head;
    while (blk != nullptr) {
        blk->used = 0;
        blk = blk->next;
    }
    arena->current = arena->head;
}

void arena_destroy(Arena* arena) {
    assert(arena != nullptr);
    if (arena->owns_blocks) {
        ArenaBlock* blk = arena->head;
        while (blk != nullptr) {
            ArenaBlock* next = blk->next;
            free(blk);
            blk = next;
        }
    }
    *arena = (Arena){ 0 };
}

[[nodiscard]] ExecStatus arena_alloc(Arena* arena, uint64_t size, uint64_t align, void** out) {
    assert(arena != nullptr);
    assert(out != nullptr);
    assert(is_pow2_u64(align));
    if (size == 0) {
        *out = nullptr;
        return STATUS_OK;
    }
    if (!arena->owns_blocks) {
        if (!try_alloc_in_block(&arena->inline_block, size, align, out)) {
            return STATUS_ERR_OOM;
        }
        return STATUS_OK;
    }
    assert(arena->current != nullptr);
    if (try_alloc_in_block(arena->current, size, align, out)) {
        return STATUS_OK;
    }
    ArenaBlock* tail = arena->current;
    ArenaBlock* blk = tail->next;
    while (blk != nullptr) {
        assert(blk->used == 0);
        if (try_alloc_in_block(blk, size, align, out)) {
            arena->current = blk;
            return STATUS_OK;
        }
        tail = blk;
        blk = blk->next;
    }
    uint64_t align_slop = align - 1;
    if (size > UINT64_MAX - align_slop) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t needed = size + align_slop;
    uint64_t new_cap = max_u64(arena->default_block_cap, needed);
    if (new_cap > (uint64_t)SIZE_MAX - BLOCK_HDR_SIZE) {
        return STATUS_ERR_OVERFLOW;
    }
    ArenaBlock* next_blk = alloc_block(new_cap);
    if (next_blk == nullptr) {
        return STATUS_ERR_OOM;
    }
    tail->next = next_blk;
    arena->current = next_blk;
    if (!try_alloc_in_block(next_blk, size, align, out)) {
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus arena_alloc_zero(Arena* arena, uint64_t size, uint64_t align, void** out) {
    ExecStatus st = arena_alloc(arena, size, align, out);
    if (st != STATUS_OK) {
        return st;
    }
    if (size > 0) {
        assert(size <= (uint64_t)SIZE_MAX);
        memset(*out, 0, (size_t)size);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus arena_copy_slice(Arena* arena, ByteSlice src, ByteSlice* out) {
    assert(arena != nullptr);
    assert(out != nullptr);
    assert(src.ptr != nullptr || src.len == 0);
    if (src.len == 0) {
        *out = slice_empty();
        return STATUS_OK;
    }
    if (src.len > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    void* mem = nullptr;
    ExecStatus st = arena_alloc(arena, src.len, 1, &mem);
    if (st != STATUS_OK) {
        return st;
    }
    memcpy(mem, src.ptr, (size_t)src.len);
    *out = (ByteSlice){ .ptr = (const uint8_t*)mem, .len = src.len };
    return STATUS_OK;
}

[[nodiscard]] ExecStatus arena_push_cstr(Arena* arena, ByteSlice src, const char** out) {
    assert(arena != nullptr);
    assert(out != nullptr);
    assert(src.ptr != nullptr || src.len == 0);
    if (src.len > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    if (src.len > 0 && memchr(src.ptr, 0, (size_t)src.len) != nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (src.len == UINT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    void* mem = nullptr;
    ExecStatus st = arena_alloc(arena, src.len + 1, 1, &mem);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = (uint8_t*)mem;
    if (src.len > 0) {
        memcpy(dst, src.ptr, (size_t)src.len);
    }
    dst[src.len] = '\0';
    *out = (const char*)dst;
    return STATUS_OK;
}

uint64_t arena_bytes_used(const Arena* arena) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        return arena->inline_block.used;
    }
    uint64_t total = 0;
    const ArenaBlock* blk = arena->head;
    while (blk != nullptr) {
        total += blk->used;
        blk = blk->next;
    }
    return total;
}
