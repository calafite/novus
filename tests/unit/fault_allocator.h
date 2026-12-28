/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

#include <assert.h>

typedef struct {
    Allocator backing;
    u64 live_allocs;
    u64 live_bytes;
    u64 total_allocs;
    u64 total_failures;
    u64 fail_after;
    bool armed;
} FaultAllocator;

/**
 * check whether the next allocation request should inject an out-of-memory failure.
 *
 * once armed countdown reaches zero, subsequent requests continue failing until disarmed.
 *
 * @param fault non-null fault allocator state
 * @return true when the request should fail, false when it may proceed
 */
[[nodiscard]] static inline bool fault_should_fail(FaultAllocator* fault) {
    if (!fault->armed) {
        return false;
    }
    if (fault->fail_after == 0) {
        fault->total_failures += 1U;
        return true;
    }
    fault->fail_after -= 1U;
    return false;
}

/**
 * allocate memory through the backing allocator unless a fail point fires.
 *
 * tracks live allocation counts and byte totals on success.
 *
 * @param context non-null pointer to FaultAllocator state
 * @param size number of bytes requested
 * @param alignment required power-of-two byte alignment
 * @return allocated block pointer, or null on zero size, injected failure, or backing failure
 */
static inline void* fault_alloc_cb(void* context, u64 size, u64 alignment) {
    FaultAllocator* fault = static_cast(FaultAllocator*, context);
    if (size == 0) {
        return nullptr;
    }
    if (fault_should_fail(fault)) {
        return nullptr;
    }
    void* memory = fault->backing.vtable->alloc(fault->backing.context, size, alignment);
    if (memory == nullptr) {
        fault->total_failures += 1U;
        return nullptr;
    }
    fault->live_allocs += 1U;
    fault->live_bytes += size;
    fault->total_allocs += 1U;
    return memory;
}

/**
 * release memory through the backing allocator and decrement live tracking totals.
 *
 * asserts that live counters can cover the freed block to catch double frees and size mismatches.
 *
 * @param context non-null pointer to FaultAllocator state
 * @param memory block pointer to release, or null for a no-op
 * @param size original requested block size in bytes
 */
static inline void fault_free_cb(void* context, void* memory, u64 size) {
    if (memory == nullptr) {
        return;
    }
    FaultAllocator* fault = static_cast(FaultAllocator*, context);
    assert(fault->live_allocs > 0);
    assert(fault->live_bytes >= size);
    fault->live_allocs -= 1U;
    fault->live_bytes -= size;
    fault->backing.vtable->free(fault->backing.context, memory, size);
}

/**
 * resize memory through the backing allocator, injecting failures only on growth.
 *
 * shrinking, same-size resizes, and frees remain permitted under OOM pressure. leaves the
 * original block and live counters intact when reallocation returns null.
 *
 * @param context non-null pointer to FaultAllocator state
 * @param memory existing block pointer, or null to allocate fresh storage
 * @param old_size previous block size in bytes
 * @param new_size requested block size in bytes
 * @param alignment required power-of-two byte alignment
 * @return resized pointer, or null when freed or when growth fails
 */
static inline void* fault_realloc_cb(
    void* context,
    void* memory,
    u64 old_size,
    u64 new_size,
    u64 alignment
) {
    FaultAllocator* fault = static_cast(FaultAllocator*, context);
    if (new_size == 0) {
        fault_free_cb(context, memory, old_size);
        return nullptr;
    }
    if (memory == nullptr) {
        return fault_alloc_cb(context, new_size, alignment);
    }
    if (new_size > old_size) {
        if (fault_should_fail(fault)) {
            return nullptr;
        }
    }
    void* next = fault->backing.vtable->realloc(
        fault->backing.context, memory, old_size, new_size, alignment
    );
    if (next == nullptr) {
        fault->total_failures += 1U;
        return nullptr;
    }
    assert(fault->live_bytes >= old_size);
    fault->live_bytes -= old_size;
    fault->live_bytes += new_size;
    if (new_size > old_size) {
        fault->total_allocs += 1U;
    }
    return next;
}

/**
 * initialize a disarmed fault allocator wrapping backing, or the heap allocator when null.
 *
 * asserts that fault is non-null and that the resolved backing allocator is valid.
 *
 * @param fault non-null fault allocator state to initialize
 * @param backing optional backing allocator pointer, or null to wrap allocator_heap()
 */
static inline void fault_allocator_init(FaultAllocator* fault, const Allocator* backing) {
    assert(fault != nullptr);
    if (backing != nullptr) {
        fault->backing = *backing;
    } else {
        fault->backing = allocator_heap();
    }
    assert(allocator_is_valid(fault->backing));
    fault->live_allocs = 0;
    fault->live_bytes = 0;
    fault->total_allocs = 0;
    fault->total_failures = 0;
    fault->fail_after = 0;
    fault->armed = false;
}

/**
 * arm OOM injection to fail after fail_after successful allocations or growing reallocs.
 *
 * @param fault non-null fault allocator state
 * @param fail_after number of allocations allowed to proceed before failing
 */
static inline void fault_allocator_arm(FaultAllocator* fault, u64 fail_after) {
    assert(fault != nullptr);
    fault->fail_after = fail_after;
    fault->armed = true;
}

/**
 * disable OOM injection so subsequent allocation requests delegate normally.
 *
 * @param fault non-null fault allocator state
 */
static inline void fault_allocator_disarm(FaultAllocator* fault) {
    assert(fault != nullptr);
    fault->armed = false;
    fault->fail_after = 0;
}

/**
 * return an Allocator interface bound to the given fault allocator instance.
 *
 * the fault allocator must outlive all allocations made through the returned handle.
 *
 * @param fault non-null initialized fault allocator state
 * @return allocator handle forwarding requests through fault
 */
[[nodiscard]] static inline Allocator fault_allocator_iface(FaultAllocator* fault) {
    assert(fault != nullptr);
    static const AllocatorVtable vtable = {
        .alloc = fault_alloc_cb,
        .realloc = fault_realloc_cb,
        .free = fault_free_cb,
    };
    return (Allocator){ .vtable = &vtable, .context = fault };
}

/**
 * report whether all tracked allocations have been released with zero live bytes remaining.
 *
 * @param fault non-null fault allocator state
 * @return true when both live_allocs and live_bytes are zero
 */
[[nodiscard]] static inline bool fault_allocator_is_clean(const FaultAllocator* fault) {
    assert(fault != nullptr);
    return fault->live_allocs == 0 && fault->live_bytes == 0;
}

/**
 * clear cumulative allocation and failure counters without altering live leak tracking.
 *
 * @param fault non-null fault allocator state
 */
static inline void fault_allocator_reset_stats(FaultAllocator* fault) {
    assert(fault != nullptr);
    fault->total_allocs = 0;
    fault->total_failures = 0;
}
