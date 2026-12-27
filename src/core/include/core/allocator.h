/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"

#include <stdint.h>

typedef struct Arena Arena;

typedef struct {
    void* (*alloc)(void* context, uint64_t size, uint64_t alignment);
    void* (*realloc)(
        void* context,
        void* memory,
        uint64_t old_size,
        uint64_t new_size,
        uint64_t alignment
    );
    void (*free)(void* context, void* memory, uint64_t size);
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
    uint64_t size,
    uint64_t alignment,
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
    uint64_t size,
    uint64_t alignment,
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
    uint64_t old_size,
    uint64_t new_size,
    uint64_t alignment,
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
void allocator_free(Allocator allocator, void* memory, uint64_t size);
