/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/* Transitional dynamic buffer retained until upper modules migrate to ByteBuffer. */
typedef struct {
    uint8_t* data;
    uint64_t len;
    uint64_t cap;
} HeapBuf;

typedef struct MappedBuffer MappedBuffer;

/**
 * allocate an uninitialized heap block of the requested byte length.
 *
 * @param length number of bytes to allocate
 * @return allocated pointer, or null on overflow or out-of-memory
 */
[[nodiscard]] void* core_alloc(uint64_t length);

/**
 * allocate a zero-initialized array from the system heap.
 *
 * @param count number of elements to allocate
 * @param element_size byte size of each element
 * @return allocated pointer, or null on overflow or out-of-memory
 */
[[nodiscard]] void* core_calloc(uint64_t count, uint64_t element_size);

/**
 * resize an existing heap allocation to length bytes.
 *
 * @param memory previously allocated block, or null to allocate fresh storage
 * @param length desired new byte length
 * @return resized pointer, or null on overflow or out-of-memory
 */
[[nodiscard]] void* core_realloc(void* memory, uint64_t length);

/**
 * release a block previously allocated by the core heap wrappers.
 *
 * safely ignores a null pointer.
 *
 * @param memory pointer to release, or null for a no-op
 */
void core_free(void* memory);

/**
 * copy length non-overlapping bytes from source to target.
 *
 * no-op when length is zero.
 *
 * @param target destination memory pointer, must be non-null when length is nonzero
 * @param source source memory pointer, must be non-null when length is nonzero
 * @param length number of bytes to copy
 */
void core_memcpy(void* target, const void* source, uint64_t length);

/**
 * copy length possibly overlapping bytes from source to target.
 *
 * no-op when length is zero.
 *
 * @param target destination memory pointer, must be non-null when length is nonzero
 * @param source source memory pointer, must be non-null when length is nonzero
 * @param length number of bytes to move
 */
void core_memmove(void* target, const void* source, uint64_t length);

/**
 * fill length bytes starting at target with the specified byte value.
 *
 * no-op when length is zero.
 *
 * @param target destination memory pointer, must be non-null when length is nonzero
 * @param value byte value to write
 * @param length number of bytes to fill
 */
void core_memset(void* target, uint8_t value, uint64_t length);

/**
 * initialize a transitional HeapBuf to the empty state.
 *
 * @param buffer non-null buffer to initialize
 */
void heap_buf_init(HeapBuf* buffer);

/**
 * reserve capacity for at least needed_capacity bytes in a transitional HeapBuf.
 *
 * @param buffer non-null buffer to grow
 * @param needed_capacity minimum byte capacity required
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus heap_buf_reserve(HeapBuf* buffer, uint64_t needed_capacity);

/**
 * resize a transitional HeapBuf to new_length bytes, zero-filling newly grown bytes.
 *
 * @param buffer non-null buffer to resize
 * @param new_length desired logical length in bytes
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus heap_buf_resize(HeapBuf* buffer, uint64_t new_length);

/**
 * append length raw bytes to a transitional HeapBuf.
 *
 * @param buffer non-null destination buffer
 * @param data source bytes, must be non-null when length is nonzero
 * @param length number of bytes to append
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus heap_buf_append(HeapBuf* buffer, const void* data, uint64_t length);

/**
 * release backing storage of a transitional HeapBuf and reset its fields to zero.
 *
 * @param buffer non-null buffer to destroy
 */
void heap_buf_destroy(HeapBuf* buffer);

/**
 * create an empty MappedBuffer handle owned by allocator.
 *
 * leaves out_buffer set to null on error.
 *
 * @param allocator valid allocator owning the handle and any future promoted backing bytes
 * @param out_buffer non-null output receiving the created handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus mapped_buffer_create_empty(Allocator allocator, MappedBuffer** out_buffer);

/**
 * load size bytes from a file descriptor into a new MappedBuffer.
 *
 * uses a read-only private memory mapping when size meets or exceeds mmap_threshold, falling back
 * to reading into allocator-owned memory if smaller or if mmap fails.
 *
 * @param allocator valid allocator owning the handle and non-mapped backing storage
 * @param descriptor open readable file descriptor, required nonnegative when size is nonzero
 * @param size exact number of bytes to map or read from offset zero
 * @param mmap_threshold minimum byte size required to attempt mmap
 * @param out_buffer non-null output receiving the created handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW if size exceeds SIZE_MAX or INT64_MAX, STATUS_ERR_OOM on allocation failure,
 * or STATUS_ERR_IO on read failure
 */
[[nodiscard]] ExecStatus mapped_buffer_load_descriptor(
    Allocator allocator,
    int32_t descriptor,
    uint64_t size,
    uint64_t mmap_threshold,
    MappedBuffer** out_buffer
);

/**
 * create a MappedBuffer holding an owned copy of source bytes.
 *
 * leaves out_buffer set to null on error.
 *
 * @param allocator valid allocator owning the handle and copied bytes
 * @param source byte slice to copy into owned memory
 * @param out_buffer non-null output receiving the created handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW if source exceeds SIZE_MAX, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus mapped_buffer_from_slice(
    Allocator allocator,
    ByteSlice source,
    MappedBuffer** out_buffer
);

/**
 * copy a memory-mapped buffer into allocator-owned heap storage and unmap the file mapping.
 *
 * no-op when the buffer is already backed by allocator memory or empty.
 *
 * @param buffer target mapped buffer handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID if buffer is null, or
 * STATUS_ERR_OOM when copying fails while leaving the original mapping intact
 */
[[nodiscard]] ExecStatus mapped_buffer_promote(MappedBuffer* buffer);

/**
 * return a read-only slice over the bytes owned or mapped by buffer.
 *
 * @param buffer target mapped buffer handle, or null
 * @return byte slice over the contents, or an empty slice when null or empty
 */
[[nodiscard]] ByteSlice mapped_buffer_slice(const MappedBuffer* buffer);

/**
 * report whether buffer currently holds a live memory mapping.
 *
 * @param buffer target mapped buffer handle, or null
 * @return true when backed by mmap, false otherwise
 */
[[nodiscard]] bool mapped_buffer_is_mapped(const MappedBuffer* buffer);

/**
 * unmap or free the backing storage of a MappedBuffer and release the handle itself.
 *
 * safely ignores a null buffer pointer.
 *
 * @param buffer handle to destroy, or null for a no-op
 */
void mapped_buffer_destroy(MappedBuffer* buffer);
