/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#include "core/allocator.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>
#include <stddef.h>

/**
 * allocate aligned heap memory via core_alloc.
 *
 * rejects zero sizes, non-power-of-two alignments, and alignments exceeding alignof(max_align_t).
 *
 * @param context unused heap context pointer
 * @param size number of bytes requested
 * @param alignment required power-of-two byte alignment
 * @return allocated pointer, or null when unsupported or out of memory
 */
static void* heap_alloc(void* context, u64 size, u64 alignment) {
    static_cast(void, context);
    bool align_ok = is_pow2_u64(alignment) && alignment <= static_cast(u64, alignof(max_align_t));
    if (size == 0 || !align_ok) {
        return nullptr;
    }
    return core_alloc(size);
}

/**
 * resize heap memory via core_realloc, or free it when new_size is zero.
 *
 * rejects non-power-of-two alignments and alignments exceeding alignof(max_align_t).
 *
 * @param context unused heap context pointer
 * @param memory existing allocation pointer, or null
 * @param old_size unused previous allocation size
 * @param new_size requested allocation size in bytes
 * @param alignment required power-of-two byte alignment
 * @return resized pointer, or null when freed, unsupported, or out of memory
 */
static void* heap_realloc(void* context, void* memory, u64 old_size, u64 new_size, u64 alignment) {
    static_cast(void, context);
    static_cast(void, old_size);
    if (!is_pow2_u64(alignment) || alignment > static_cast(u64, alignof(max_align_t))) {
        return nullptr;
    }
    if (new_size == 0) {
        core_free(memory);
        return nullptr;
    }
    return core_realloc(memory, new_size);
}

/**
 * release heap memory via core_free.
 *
 * @param context unused heap context pointer
 * @param memory pointer to release, or null
 * @param size unused allocation size
 */
static void heap_free(void* context, void* memory, u64 size) {
    static_cast(void, context);
    static_cast(void, size);
    core_free(memory);
}

/**
 * allocate aligned memory from a backing arena.
 *
 * @param context non-null pointer to an initialized Arena
 * @param size number of bytes requested
 * @param alignment required power-of-two byte alignment
 * @return allocated pointer, or null when context is null, arguments are invalid, or arena fails
 */
static void* arena_vtable_alloc(void* context, u64 size, u64 alignment) {
    if (context == nullptr || size == 0) {
        return nullptr;
    }
    if (!is_pow2_u64(alignment)) {
        return nullptr;
    }
    void* memory = nullptr;
    if (arena_alloc(static_cast(Arena*, context), size, alignment, &memory) != STATUS_OK) {
        return nullptr;
    }
    return memory;
}

/**
 * allocate a fresh arena slice and copy the overlapping prefix from memory.
 *
 * does not reclaim the previous slice; arena storage is freed on rewind, reset, or destroy.
 *
 * @param context non-null pointer to an initialized Arena
 * @param memory previous allocation pointer, or null
 * @param old_size byte length of memory
 * @param new_size requested byte length of the new slice
 * @param alignment required power-of-two byte alignment
 * @return replacement pointer, or null when context is null, arguments are invalid, or arena fails
 */
static void* arena_vtable_realloc(
    void* context,
    void* memory,
    u64 old_size,
    u64 new_size,
    u64 alignment
) {
    if (context == nullptr || new_size == 0) {
        return nullptr;
    }
    if (!is_pow2_u64(alignment)) {
        return nullptr;
    }
    void* replacement = nullptr;
    if (arena_alloc(static_cast(Arena*, context), new_size, alignment, &replacement) != STATUS_OK) {
        return nullptr;
    }
    if (memory != nullptr && old_size > 0) {
        u64 copy_size = min_u64(old_size, new_size);
        core_memcpy(replacement, memory, copy_size);
    }
    return replacement;
}

/**
 * ignore individual frees for arena-backed allocations.
 *
 * arena memory is reclaimed collectively on rewind, reset, or destroy.
 *
 * @param context unused arena context pointer
 * @param memory unused allocation pointer
 * @param size unused allocation size
 */
static void arena_vtable_free(void* context, void* memory, u64 size) {
    static_cast(void, context);
    static_cast(void, memory);
    static_cast(void, size);
}

static const AllocatorVtable HEAP_VTABLE = {
    .alloc = heap_alloc,
    .realloc = heap_realloc,
    .free = heap_free,
};

static const AllocatorVtable ARENA_VTABLE = {
    .alloc = arena_vtable_alloc,
    .realloc = arena_vtable_realloc,
    .free = arena_vtable_free,
};

/**
 * return an allocator backed by the core heap wrappers.
 *
 * supports power-of-two alignments up to alignof(max_align_t); larger alignments fail allocation.
 *
 * @return allocator delegating to core_alloc, core_realloc, and core_free
 */
[[nodiscard]] Allocator allocator_heap(void) {
    return (Allocator){ .vtable = &HEAP_VTABLE, .context = nullptr };
}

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
[[nodiscard]] Allocator allocator_from_arena(Arena* arena) {
    if (arena == nullptr) {
        return (Allocator){ .vtable = nullptr, .context = nullptr };
    }
    return (Allocator){ .vtable = &ARENA_VTABLE, .context = arena };
}

/**
 * test whether an allocator has a complete vtable with all callbacks populated.
 *
 * @param allocator allocator handle to validate
 * @return true when vtable and all three callback pointers are non-null
 */
[[nodiscard]] bool allocator_is_valid(Allocator allocator) {
    return allocator.vtable != nullptr && allocator.vtable->alloc != nullptr
           && allocator.vtable->realloc != nullptr && allocator.vtable->free != nullptr;
}

/**
 * allocate aligned memory through an allocator vtable.
 *
 * asserts out_memory is non-null. writes null to out_memory when size is zero.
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
) {
    assert(out_memory != nullptr);
    if (!allocator_is_valid(allocator) || !is_pow2_u64(alignment)) {
        return STATUS_ERR_INVALID;
    }
    if (size == 0) {
        *out_memory = nullptr;
        return STATUS_OK;
    }
    void* memory = allocator.vtable->alloc(allocator.context, size, alignment);
    if (memory == nullptr) {
        return STATUS_ERR_OOM;
    }
    *out_memory = memory;
    return STATUS_OK;
}

/**
 * allocate zero-initialized aligned memory through an allocator vtable.
 *
 * asserts out_memory is non-null. writes null to out_memory when size is zero.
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
) {
    ExecStatus status = allocator_alloc(allocator, size, alignment, out_memory);
    if (status != STATUS_OK) {
        return status;
    }
    if (size > 0) {
        core_memset(*out_memory, 0, size);
    }
    return STATUS_OK;
}

/**
 * allocate an aligned array checking for element count multiplication overflow.
 *
 * asserts out_memory is non-null. writes null to out_memory when count is zero.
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
) {
    assert(out_memory != nullptr);
    if (!allocator_is_valid(allocator) || element_size == 0) {
        return STATUS_ERR_INVALID;
    }
    if (!is_pow2_u64(alignment)) {
        return STATUS_ERR_INVALID;
    }
    if (count == 0) {
        *out_memory = nullptr;
        return STATUS_OK;
    }
    if (count > UINT64_MAX / element_size) {
        return STATUS_ERR_OVERFLOW;
    }
    return allocator_alloc(allocator, count * element_size, alignment, out_memory);
}

/**
 * resize or replace a previously allocated block through an allocator vtable.
 *
 * asserts out_memory is non-null. allocates a fresh block when spec.memory is null; frees
 * spec.memory and writes null when spec.new_size is zero. leaves out_memory unchanged and retains
 * ownership of spec.memory when reallocation fails.
 *
 * @param allocator valid allocator handle
 * @param spec reallocation parameters containing existing pointer, sizes, and alignment
 * @param out_memory non-null output receiving the resized pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid allocator or
 * alignment, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus allocator_realloc(
    Allocator allocator,
    ReallocSpec spec,
    void** out_memory
) {
    assert(out_memory != nullptr);
    if (!allocator_is_valid(allocator) || !is_pow2_u64(spec.alignment)) {
        return STATUS_ERR_INVALID;
    }
    if (spec.new_size == 0) {
        if (spec.memory != nullptr) {
            allocator.vtable->free(allocator.context, spec.memory, spec.old_size);
        }
        *out_memory = nullptr;
        return STATUS_OK;
    }
    if (spec.memory == nullptr) {
        return allocator_alloc(allocator, spec.new_size, spec.alignment, out_memory);
    }
    void* replacement = allocator.vtable->realloc(
        allocator.context, spec.memory, spec.old_size, spec.new_size, spec.alignment
    );
    if (replacement == nullptr) {
        return STATUS_ERR_OOM;
    }
    *out_memory = replacement;
    return STATUS_OK;
}

/**
 * release memory previously obtained from the same allocator.
 *
 * safely ignores null memory pointers. asserts allocator is valid when memory is non-null.
 *
 * @param allocator allocator handle that produced memory
 * @param memory pointer to release, or null for a no-op
 * @param size size in bytes originally requested
 */
void allocator_free(Allocator allocator, void* memory, u64 size) {
    if (memory == nullptr) {
        return;
    }
    assert(allocator_is_valid(allocator));
    allocator.vtable->free(allocator.context, memory, size);
}
