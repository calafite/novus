/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"

#include <string.h>

typedef struct Arena Arena;

typedef struct {
    void* (*alloc)(void* context, u64 size, u64 alignment);
    void* (*realloc)(void* context, void* memory, u64 old_size, u64 new_size, u64 alignment);
    void (*free)(void* context, void* memory, u64 size);
} AllocatorVtable;

typedef struct {
    const AllocatorVtable* vtable;
    void* context;
} Allocator;

/**
 * return an allocator backed by the core heap wrappers.
 *
 * supports power-of-two alignments up to alignof(max_align_t); larger alignments fail allocation.
 *
 * @return allocator delegating to core_alloc, core_realloc, and core_free
 */
[[nodiscard]] Allocator allocator_heap(void);

/**
 * return an allocator backed by an existing arena.
 *
 * arena memory is reclaimed only on rewind, reset, or destroy; free is a no-op and realloc
 * copies the overlapping prefix into a fresh slice without reclaiming the previous slice.
 * returns an invalid allocator if arena is null.
 *
 * @param arena backing arena pointer, or null to produce an invalid allocator
 * @return allocator backed by arena
 */
[[nodiscard]] Allocator allocator_from_arena(Arena* arena);

/**
 * test whether an allocator has a complete vtable with all callbacks populated.
 *
 * @param allocator allocator handle to validate
 * @return true when vtable and all three callback pointers are non-null
 */
[[nodiscard]] bool allocator_is_valid(Allocator allocator);

/**
 * allocate aligned memory through an allocator vtable.
 *
 * writes null to out_memory and returns STATUS_OK when size is zero.
 * leaves out_memory unchanged on error.
 *
 * @param allocator valid allocator handle
 * @param size number of bytes to allocate
 * @param alignment required power-of-two byte alignment
 * @param out_memory non-null output receiving the allocated pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid allocator or
 * alignment, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus allocator_alloc(
    Allocator allocator,
    u64 size,
    u64 alignment,
    void** out_memory
);

/**
 * allocate zero-initialized aligned memory through an allocator vtable.
 *
 * writes null to out_memory and returns STATUS_OK when size is zero.
 * leaves out_memory unchanged on error.
 *
 * @param allocator valid allocator handle
 * @param size number of bytes to allocate and zero
 * @param alignment required power-of-two byte alignment
 * @param out_memory non-null output receiving the zeroed pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid allocator or
 * alignment, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus allocator_alloc_zero(
    Allocator allocator,
    u64 size,
    u64 alignment,
    void** out_memory
);

/**
 * resize or replace a previously allocated block through an allocator vtable.
 *
 * allocates a fresh block when memory is null; frees memory and writes null when new_size is zero.
 * leaves out_memory unchanged and retains ownership of memory when reallocation fails.
 *
 * @param allocator valid allocator handle
 * @param memory existing allocation pointer, or null to allocate fresh storage
 * @param old_size size in bytes of the existing allocation
 * @param new_size requested size in bytes of the replacement allocation
 * @param alignment required power-of-two byte alignment
 * @param out_memory non-null output receiving the resized pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid allocator or
 * alignment, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus allocator_realloc(
    Allocator allocator,
    void* memory,
    u64 old_size,
    u64 new_size,
    u64 alignment,
    void** out_memory
);

/**
 * release memory previously obtained from the same allocator.
 *
 * safely ignores null memory pointers even when allocator is invalid.
 *
 * @param allocator allocator handle that produced memory
 * @param memory pointer to release, or null for a no-op
 * @param size size in bytes originally requested
 */
void allocator_free(Allocator allocator, void* memory, u64 size);

/**
 * allocate an aligned array checking for element count multiplication overflow.
 *
 * writes null to out_memory and returns STATUS_OK when count is zero.
 * leaves out_memory unchanged on error.
 *
 * @param allocator valid allocator handle
 * @param count number of elements to allocate
 * @param element_size nonzero byte size of each element
 * @param alignment required power-of-two byte alignment
 * @param out_memory non-null output receiving the allocated pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid allocator,
 * zero element_size, or alignment, STATUS_ERR_OVERFLOW on multiplication overflow, or
 * STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus allocator_alloc_array(
    Allocator allocator,
    u64 count,
    u64 element_size,
    u64 alignment,
    void** out_memory
);

/**
 * allocate a zero-initialized object and copy its pointer into out_ptr without aliasing casts.
 *
 * @param allocator valid allocator handle
 * @param size number of bytes to allocate and zero
 * @param alignment required power-of-two byte alignment
 * @param out_ptr non-null pointer to caller typed pointer slot
 * @return execution status; STATUS_OK on success or error status
 */
[[nodiscard]] static inline ExecStatus allocator_new_raw(
    Allocator allocator,
    u64 size,
    u64 alignment,
    void* out_ptr
) {
    assert(out_ptr != nullptr);
    void* memory = nullptr;
    ExecStatus status = allocator_alloc_zero(allocator, size, alignment, &memory);
    if (status == STATUS_OK) {
        memcpy(out_ptr, &memory, sizeof(memory));
    }
    return status;
}

/**
 * allocate an overflow-checked array and copy its pointer into out_ptr without aliasing casts.
 *
 * @param allocator valid allocator handle
 * @param count number of elements to allocate
 * @param element_size nonzero byte size of each element
 * @param alignment required power-of-two byte alignment
 * @param out_ptr non-null pointer to caller typed pointer slot
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on overflow, or error status
 */
[[nodiscard]] static inline ExecStatus allocator_array_raw(
    Allocator allocator,
    u64 count,
    u64 element_size,
    u64 alignment,
    void* out_ptr
) {
    assert(out_ptr != nullptr);
    void* memory = nullptr;
    ExecStatus status = allocator_alloc_array(allocator, count, element_size, alignment, &memory);
    if (status == STATUS_OK) {
        memcpy(out_ptr, &memory, sizeof(memory));
    }
    return status;
}

/**
 * allocate a zero-initialized single object of type and store its pointer in out_ptr.
 *
 * @param allocator valid allocator handle
 * @param type object type to allocate
 * @param out_ptr non-null pointer of type type** receiving the allocated object
 */
/* NOLINTBEGIN(bugprone-macro-parentheses) */
#define allocator_new(allocator, type, out_ptr) \
    (static_cast(void, (true ? (out_ptr) : static_cast(type**, nullptr))), \
     allocator_new_raw( \
         (allocator), static_cast(u64, sizeof(type)), static_cast(u64, alignof(type)), (out_ptr) \
     ))

/**
 * allocate an overflow-checked array of count elements of type and store it in out_ptr.
 *
 * @param allocator valid allocator handle
 * @param type element type to allocate
 * @param count number of elements to allocate
 * @param out_ptr non-null pointer of type type** receiving the allocated array
 */
#define allocator_array(allocator, type, count, out_ptr) \
    (static_cast(void, (true ? (out_ptr) : static_cast(type**, nullptr))), \
     allocator_array_raw( \
         (allocator), (count), static_cast(u64, sizeof(type)), static_cast(u64, alignof(type)), \
         (out_ptr) \
     ))
/* NOLINTEND(bugprone-macro-parentheses) */

/**
 * release a single object of type allocated by the same allocator.
 *
 * @param allocator allocator handle that produced pointer
 * @param type object type matching the allocation
 * @param pointer pointer to release, or null for a no-op
 */
#define allocator_delete(allocator, type, pointer) \
    allocator_free((allocator), (pointer), static_cast(u64, sizeof(type)))
