/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 PIECE_MAX_BYTES = 65536U;

typedef struct OrigStore {
    Allocator allocator;
    MappedBuffer* backing;
} OrigStore;

typedef struct AddStore {
    Allocator allocator;
    ByteBuffer* pages;
} AddStore;

/**
 * initialize an original store to the empty state bound to allocator.
 *
 * @param store original store to initialize
 * @param allocator valid allocator owning backing allocations
 */
void orig_store_init_empty(OrigStore* store, Allocator allocator);

/**
 * replace an original store backing with bytes loaded or mapped from a file descriptor.
 *
 * @param store original store to populate
 * @param descriptor open readable file descriptor
 * @param size byte length of the file
 * @param mmap_threshold size threshold at or above which the file is mapped
 * @return execution status indicating success or load failure
 */
[[nodiscard]] ExecStatus orig_store_load_fd(
    OrigStore* store,
    i32 descriptor,
    u64 size,
    u64 mmap_threshold
);

/**
 * replace an original store backing with a heap copy of a byte slice.
 *
 * @param store original store to populate
 * @param source source byte slice to copy
 * @return execution status indicating success or allocation failure
 */
[[nodiscard]] ExecStatus orig_store_from_slice(OrigStore* store, ByteSlice source);

/**
 * promote a mapped original store backing to private heap memory.
 *
 * @param store original store to promote
 * @return execution status indicating success or copy failure
 */
[[nodiscard]] ExecStatus orig_store_promote_to_heap(OrigStore* store);

/**
 * return a byte slice viewing a subrange of an original store.
 *
 * @param store original store to view
 * @param offset starting byte offset within the backing store
 * @param length number of bytes to view
 * @return immutable byte slice referencing the requested range
 */
ByteSlice orig_store_slice(const OrigStore* store, u64 offset, u32 length);

/**
 * release resources owned by an original store.
 *
 * @param store original store to destroy
 */
void orig_store_destroy(OrigStore* store);

/**
 * initialize an append-only add store to the empty state bound to allocator.
 *
 * @param store add store to initialize
 * @param allocator valid allocator owning page buffers
 */
void add_store_init(AddStore* store, Allocator allocator);

/**
 * release all backing pages owned by an add store.
 *
 * @param store add store to destroy
 */
void add_store_destroy(AddStore* store);

/**
 * append bytes to an add store and return their packed source offset.
 *
 * @param store add store receiving the bytes
 * @param data byte slice to append
 * @param out_src_offset output receiving the packed page index and offset
 * @return execution status indicating success, overflow, or allocation failure
 */
[[nodiscard]] ExecStatus add_store_append(AddStore* store, ByteSlice data, u64* out_src_offset);

/**
 * report whether additional bytes can coalesce contiguously at the tail of an add store.
 *
 * @param store add store to inspect
 * @param end_src_offset packed source offset of the prior piece end
 * @param add_len number of bytes to append
 * @return true when add_len fits immediately after end_src_offset in the tail page
 */
bool add_store_can_coalesce(const AddStore* store, u64 end_src_offset, u64 add_len);

/**
 * return a byte slice viewing a subrange of an add store.
 *
 * @param store add store to view
 * @param src_offset packed page index and byte offset within that page
 * @param length number of bytes to view
 * @return immutable byte slice referencing the requested range
 */
ByteSlice add_store_slice(const AddStore* store, u64 src_offset, u32 length);
