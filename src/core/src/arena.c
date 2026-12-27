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

typedef struct ArenaBlock {
    struct ArenaBlock* next;
    uint8_t* base;
    uint64_t capacity;
    uint64_t used;
} ArenaBlock;

struct Arena {
    ArenaBlock* head;
    ArenaBlock* current;
    ArenaBlock inline_block;
    uint64_t default_capacity;
    bool owns_blocks;
};

constexpr uint64_t BLOCK_HDR_ALIGN = (uint64_t)alignof(max_align_t);
constexpr uint64_t BLOCK_HDR_MASK = BLOCK_HDR_ALIGN - 1;
constexpr uint64_t BLOCK_HDR_SIZE = (sizeof(ArenaBlock) + BLOCK_HDR_MASK) & ~BLOCK_HDR_MASK;
constexpr uint64_t ARENA_HDR_SIZE = (sizeof(Arena) + BLOCK_HDR_MASK) & ~BLOCK_HDR_MASK;

/**
 * allocate a heap-backed arena block with the requested payload capacity.
 *
 * @param capacity payload capacity in bytes
 * @return allocated block pointer, or null on size overflow or out-of-memory
 */
static ArenaBlock* alloc_block(uint64_t capacity) {
    if (capacity > (uint64_t)SIZE_MAX - BLOCK_HDR_SIZE) {
        return nullptr;
    }
    ArenaBlock* block = malloc((size_t)(BLOCK_HDR_SIZE + capacity));
    if (block == nullptr) {
        return nullptr;
    }
    block->next = nullptr;
    block->base = (uint8_t*)block + BLOCK_HDR_SIZE;
    block->capacity = capacity;
    block->used = 0;
    return block;
}

/**
 * attempt to carve an aligned allocation from a single arena block.
 *
 * leaves the block unchanged when remaining capacity cannot satisfy alignment padding and size.
 *
 * @param block non-null arena block to allocate from
 * @param size number of bytes requested
 * @param alignment power-of-two byte alignment
 * @param out_memory non-null output receiving the carved pointer on success
 * @return true when the allocation fit inside block, false otherwise
 */
static bool try_alloc_in_block(
    ArenaBlock* block,
    uint64_t size,
    uint64_t alignment,
    void** out_memory
) {
    if (block->capacity == 0 || block->base == nullptr) {
        return false;
    }
    uintptr_t current_addr = (uintptr_t)block->base + (uintptr_t)block->used;
    uintptr_t mask = (uintptr_t)(alignment - 1);
    uint64_t remainder = (uint64_t)(current_addr & mask);
    uint64_t padding = remainder == 0 ? 0 : alignment - remainder;
    uint64_t available = block->capacity - block->used;
    if (padding > available || size > available - padding) {
        return false;
    }
    uint64_t offset = block->used + padding;
    *out_memory = block->base + offset;
    block->used = offset + size;
    return true;
}

/**
 * allocate a growable arena whose blocks are owned by the arena itself.
 *
 * allocates both the arena handle and its initial backing block. writes null to out_arena on
 * error.
 *
 * @param default_capacity byte capacity of the initial and default subsequent blocks, must be
 * nonzero
 * @param out_arena non-null output receiving the created arena handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null out_arena or zero
 * default_capacity, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus arena_create(uint64_t default_capacity, Arena** out_arena) {
    if (out_arena == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_arena = nullptr;
    if (default_capacity == 0) {
        return STATUS_ERR_INVALID;
    }
    Arena* arena = malloc(sizeof(Arena));
    if (arena == nullptr) {
        return STATUS_ERR_OOM;
    }
    ArenaBlock* first = alloc_block(default_capacity);
    if (first == nullptr) {
        free(arena);
        return STATUS_ERR_OOM;
    }
    *arena = (Arena){
        .head = first,
        .current = first,
        .inline_block = { 0 },
        .default_capacity = default_capacity,
        .owns_blocks = true,
    };
    *out_arena = arena;
    return STATUS_OK;
}

/**
 * initialize a fixed-capacity arena inline inside a caller-owned byte buffer.
 *
 * performs no heap allocation. aligns the start of backing to alignof(max_align_t), places the
 * private arena header at that offset, and uses any remaining bytes as the arena storage. writes
 * null to out_arena on error.
 *
 * @param backing caller-owned storage buffer that must outlive the arena
 * @param out_arena non-null output receiving the inline arena handle
 * @return execution status; STATUS_OK on success, or STATUS_ERR_INVALID if out_arena is null,
 * backing is null, or backing is too small to hold the aligned arena header
 */
[[nodiscard]] ExecStatus arena_create_fixed(MutByteSlice backing, Arena** out_arena) {
    if (out_arena == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_arena = nullptr;
    if (backing.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    uintptr_t start_addr = (uintptr_t)backing.ptr;
    uintptr_t remainder = start_addr & (uintptr_t)BLOCK_HDR_MASK;
    uint64_t padding = remainder == 0 ? 0 : BLOCK_HDR_ALIGN - (uint64_t)remainder;
    if (padding > backing.len || backing.len - padding < ARENA_HDR_SIZE) {
        return STATUS_ERR_INVALID;
    }
    Arena* arena = (Arena*)(backing.ptr + padding);
    uint64_t payload_offset = padding + ARENA_HDR_SIZE;
    uint64_t payload_capacity = backing.len - payload_offset;
    uint8_t* payload_base = payload_capacity > 0 ? backing.ptr + payload_offset : nullptr;
    *arena = (Arena){
        .head = nullptr,
        .current = nullptr,
        .inline_block = {
            .next = nullptr,
            .base = payload_base,
            .capacity = payload_capacity,
            .used = 0,
        },
        .default_capacity = 0,
        .owns_blocks = false,
    };
    *out_arena = arena;
    return STATUS_OK;
}

/**
 * capture the current allocation watermark of an arena.
 *
 * @param arena non-null initialized arena handle
 * @return opaque watermark token suitable for arena_rewind on the same arena
 */
[[nodiscard]] ArenaMark arena_mark(const Arena* arena) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        return (ArenaMark){ .block = nullptr, .used = arena->inline_block.used };
    }
    assert(arena->current != nullptr);
    return (ArenaMark){ .block = arena->current, .used = arena->current->used };
}

/**
 * rewind an arena to a previously captured watermark without freeing blocks.
 *
 * clears usage counters on blocks allocated after the mark so subsequent allocations reuse them.
 * walks from head to verify ownership and avoid casting away const on the opaque mark pointer.
 *
 * @param arena non-null initialized arena handle
 * @param mark watermark previously returned by arena_mark on the same arena
 */
void arena_rewind(Arena* arena, ArenaMark mark) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        assert(mark.block == nullptr);
        assert(mark.used <= arena->inline_block.used);
        arena->inline_block.used = mark.used;
        return;
    }
    assert(mark.block != nullptr);
    ArenaBlock* target = arena->head;
    while (target != nullptr && (const void*)target != mark.block) {
        target = target->next;
    }
    assert(target != nullptr);
    assert(mark.used <= target->capacity);
    if (target == arena->current) {
        assert(mark.used <= target->used);
    }
    target->used = mark.used;
    ArenaBlock* block = target->next;
    while (block != nullptr) {
        block->used = 0;
        block = block->next;
    }
    arena->current = target;
}

/**
 * reset all blocks in an arena to zero bytes used without releasing memory.
 *
 * @param arena non-null initialized arena handle
 */
void arena_reset(Arena* arena) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        arena->inline_block.used = 0;
        return;
    }
    ArenaBlock* block = arena->head;
    while (block != nullptr) {
        block->used = 0;
        block = block->next;
    }
    arena->current = arena->head;
}

/**
 * destroy an arena handle, releasing owned blocks when heap-backed.
 *
 * safely ignores a null pointer. for fixed arenas created with arena_create_fixed, this is a
 * no-op and never frees the caller-owned backing buffer.
 *
 * @param arena arena handle to destroy, or null for a no-op
 */
void arena_destroy(Arena* arena) {
    if (arena == nullptr || !arena->owns_blocks) {
        return;
    }
    ArenaBlock* block = arena->head;
    while (block != nullptr) {
        ArenaBlock* next = block->next;
        free(block);
        block = next;
    }
    free(arena);
}

/**
 * allocate aligned uninitialized memory from an arena.
 *
 * writes null to out_memory and returns STATUS_OK when size is zero. leaves out_memory unchanged
 * on failure.
 *
 * @param arena non-null initialized arena handle
 * @param size number of bytes to allocate
 * @param alignment required power-of-two byte alignment
 * @param out_memory non-null output receiving the allocated pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size arithmetic overflow,
 * or STATUS_ERR_OOM when backing storage is exhausted or allocation fails
 */
[[nodiscard]] ExecStatus arena_alloc(
    Arena* arena,
    uint64_t size,
    uint64_t alignment,
    void** out_memory
) {
    assert(arena != nullptr);
    assert(out_memory != nullptr);
    assert(is_pow2_u64(alignment));
    if (size == 0) {
        *out_memory = nullptr;
        return STATUS_OK;
    }
    if (!arena->owns_blocks) {
        if (!try_alloc_in_block(&arena->inline_block, size, alignment, out_memory)) {
            return STATUS_ERR_OOM;
        }
        return STATUS_OK;
    }
    assert(arena->current != nullptr);
    if (try_alloc_in_block(arena->current, size, alignment, out_memory)) {
        return STATUS_OK;
    }
    ArenaBlock* tail = arena->current;
    ArenaBlock* block = tail->next;
    while (block != nullptr) {
        assert(block->used == 0);
        if (try_alloc_in_block(block, size, alignment, out_memory)) {
            arena->current = block;
            return STATUS_OK;
        }
        tail = block;
        block = block->next;
    }
    uint64_t align_slop = alignment - 1;
    if (size > UINT64_MAX - align_slop) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t needed = size + align_slop;
    uint64_t new_capacity = max_u64(arena->default_capacity, needed);
    if (new_capacity > (uint64_t)SIZE_MAX - BLOCK_HDR_SIZE) {
        return STATUS_ERR_OVERFLOW;
    }
    ArenaBlock* next_block = alloc_block(new_capacity);
    if (next_block == nullptr) {
        return STATUS_ERR_OOM;
    }
    tail->next = next_block;
    arena->current = next_block;
    if (!try_alloc_in_block(next_block, size, alignment, out_memory)) {
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

/**
 * allocate aligned zero-initialized memory from an arena.
 *
 * writes null to out_memory and returns STATUS_OK when size is zero. leaves out_memory unchanged
 * on failure.
 *
 * @param arena non-null initialized arena handle
 * @param size number of bytes to allocate and zero
 * @param alignment required power-of-two byte alignment
 * @param out_memory non-null output receiving the zeroed pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size arithmetic overflow,
 * or STATUS_ERR_OOM when backing storage is exhausted or allocation fails
 */
[[nodiscard]] ExecStatus arena_alloc_zero(
    Arena* arena,
    uint64_t size,
    uint64_t alignment,
    void** out_memory
) {
    ExecStatus status = arena_alloc(arena, size, alignment, out_memory);
    if (status != STATUS_OK) {
        return status;
    }
    if (size > 0) {
        assert(size <= (uint64_t)SIZE_MAX);
        memset(*out_memory, 0, (size_t)size);
    }
    return STATUS_OK;
}

/**
 * copy a byte slice into arena-owned storage.
 *
 * returns an empty slice when source has length zero without consuming arena bytes.
 *
 * @param arena non-null initialized arena handle
 * @param source byte slice to copy; pointer must be non-null when length is nonzero
 * @param out_slice non-null output receiving the copied slice
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW if length exceeds SIZE_MAX,
 * or STATUS_ERR_OOM when arena allocation fails
 */
[[nodiscard]] ExecStatus arena_copy_slice(Arena* arena, ByteSlice source, ByteSlice* out_slice) {
    assert(arena != nullptr);
    assert(out_slice != nullptr);
    assert(source.ptr != nullptr || source.len == 0);
    if (source.len == 0) {
        *out_slice = slice_empty();
        return STATUS_OK;
    }
    if (source.len > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    void* memory = nullptr;
    ExecStatus status = arena_alloc(arena, source.len, 1, &memory);
    if (status != STATUS_OK) {
        return status;
    }
    memcpy(memory, source.ptr, (size_t)source.len);
    *out_slice = (ByteSlice){ .ptr = (const uint8_t*)memory, .len = source.len };
    return STATUS_OK;
}

/**
 * copy a byte slice into arena-owned storage as a null-terminated C string.
 *
 * rejects slices containing embedded null bytes without advancing arena usage. leaves out_text
 * unchanged on error.
 *
 * @param arena non-null initialized arena handle
 * @param source byte slice to copy; pointer must be non-null when length is nonzero
 * @param out_text non-null output receiving the null-terminated string pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for embedded null bytes,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM when arena allocation fails
 */
[[nodiscard]] ExecStatus arena_push_cstr(Arena* arena, ByteSlice source, const char** out_text) {
    assert(arena != nullptr);
    assert(out_text != nullptr);
    assert(source.ptr != nullptr || source.len == 0);
    if (source.len > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    if (source.len > 0 && memchr(source.ptr, 0, (size_t)source.len) != nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (source.len == UINT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    void* memory = nullptr;
    ExecStatus status = arena_alloc(arena, source.len + 1, 1, &memory);
    if (status != STATUS_OK) {
        return status;
    }
    uint8_t* target = (uint8_t*)memory;
    if (source.len > 0) {
        memcpy(target, source.ptr, (size_t)source.len);
    }
    target[source.len] = '\0';
    *out_text = (const char*)target;
    return STATUS_OK;
}

/**
 * return the total number of bytes currently used across all arena blocks.
 *
 * @param arena non-null initialized arena handle
 * @return sum of used bytes including alignment padding
 */
[[nodiscard]] uint64_t arena_bytes_used(const Arena* arena) {
    assert(arena != nullptr);
    if (!arena->owns_blocks) {
        return arena->inline_block.used;
    }
    uint64_t total = 0;
    const ArenaBlock* block = arena->head;
    while (block != nullptr) {
        total += block->used;
        block = block->next;
    }
    return total;
}
