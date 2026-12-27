/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <string.h>

typedef struct Arena Arena;

typedef struct {
    const void* block;
    u64 used;
} ArenaMark;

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
[[nodiscard]] ExecStatus arena_create(u64 default_capacity, Arena** out_arena);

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
[[nodiscard]] ExecStatus arena_create_fixed(MutByteSlice backing, Arena** out_arena);

/**
 * capture the current allocation watermark of an arena.
 *
 * @param arena non-null initialized arena handle
 * @return opaque watermark token suitable for arena_rewind on the same arena
 */
[[nodiscard]] ArenaMark arena_mark(const Arena* arena);

/**
 * rewind an arena to a previously captured watermark without freeing blocks.
 *
 * clears usage counters on blocks allocated after the mark so subsequent allocations reuse them.
 *
 * @param arena non-null initialized arena handle
 * @param mark watermark previously returned by arena_mark on the same arena
 */
void arena_rewind(Arena* arena, ArenaMark mark);

/**
 * reset all blocks in an arena to zero bytes used without releasing memory.
 *
 * @param arena non-null initialized arena handle
 */
void arena_reset(Arena* arena);

/**
 * destroy an arena handle, releasing owned blocks when heap-backed.
 *
 * safely ignores a null pointer. for fixed arenas created with arena_create_fixed, this is a
 * no-op and never frees the caller-owned backing buffer.
 *
 * @param arena arena handle to destroy, or null for a no-op
 */
void arena_destroy(Arena* arena);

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
[[nodiscard]] ExecStatus arena_alloc(Arena* arena, u64 size, u64 alignment, void** out_memory);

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
[[nodiscard]] ExecStatus arena_alloc_zero(Arena* arena, u64 size, u64 alignment, void** out_memory);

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
[[nodiscard]] ExecStatus arena_copy_slice(Arena* arena, ByteSlice source, ByteSlice* out_slice);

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
[[nodiscard]] ExecStatus arena_push_cstr(Arena* arena, ByteSlice source, const char** out_text);

/**
 * return the total number of bytes currently used across all arena blocks.
 *
 * @param arena non-null initialized arena handle
 * @return sum of used bytes including alignment padding
 */
[[nodiscard]] u64 arena_bytes_used(const Arena* arena);

/**
 * allocate a zero-initialized single object from an arena and copy its pointer into out_ptr.
 *
 * @param arena non-null initialized arena handle
 * @param size number of bytes to allocate and zero
 * @param alignment required power-of-two byte alignment
 * @param out_ptr non-null pointer to caller typed pointer slot
 * @return execution status; STATUS_OK on success or error status
 */
[[nodiscard]] static inline ExecStatus arena_new_raw(
    Arena* arena,
    u64 size,
    u64 alignment,
    void* out_ptr
) {
    assert(out_ptr != nullptr);
    void* memory = nullptr;
    ExecStatus status = arena_alloc_zero(arena, size, alignment, &memory);
    if (status == STATUS_OK) {
        memcpy(out_ptr, &memory, sizeof(memory));
    }
    return status;
}

/**
 * allocate an overflow-checked zeroed array from an arena and copy its pointer into out_ptr.
 *
 * @param arena non-null initialized arena handle
 * @param count number of elements to allocate
 * @param element_size nonzero byte size of each element
 * @param alignment required power-of-two byte alignment
 * @param out_ptr non-null pointer to caller typed pointer slot
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on overflow, or error status
 */
[[nodiscard]] static inline ExecStatus arena_array_raw(
    Arena* arena,
    u64 count,
    u64 element_size,
    u64 alignment,
    void* out_ptr
) {
    assert(out_ptr != nullptr);
    if (element_size == 0) {
        return STATUS_ERR_INVALID;
    }
    if (count > UINT64_MAX / element_size) {
        return STATUS_ERR_OVERFLOW;
    }
    void* memory = nullptr;
    ExecStatus status = arena_alloc_zero(arena, count * element_size, alignment, &memory);
    if (status == STATUS_OK) {
        memcpy(out_ptr, &memory, sizeof(memory));
    }
    return status;
}

/**
 * allocate a zero-initialized single object of type from an arena and store it in out_ptr.
 *
 * @param arena non-null initialized arena handle
 * @param type object type to allocate
 * @param out_ptr non-null pointer of type type** receiving the allocated object
 */
/* NOLINTBEGIN(bugprone-macro-parentheses) */
#define arena_new(arena, type, out_ptr) \
    (static_cast(void, (true ? (out_ptr) : static_cast(type**, nullptr))), \
     arena_new_raw( \
         (arena), static_cast(u64, sizeof(type)), static_cast(u64, alignof(type)), (out_ptr) \
     ))

/**
 * allocate an overflow-checked array of count elements of type from an arena.
 *
 * @param arena non-null initialized arena handle
 * @param type element type to allocate
 * @param count number of elements to allocate
 * @param out_ptr non-null pointer of type type** receiving the allocated array
 */
#define arena_array(arena, type, count, out_ptr) \
    (static_cast(void, (true ? (out_ptr) : static_cast(type**, nullptr))), \
     arena_array_raw( \
         (arena), (count), static_cast(u64, sizeof(type)), static_cast(u64, alignof(type)), \
         (out_ptr) \
     ))
/* NOLINTEND(bugprone-macro-parentheses) */
