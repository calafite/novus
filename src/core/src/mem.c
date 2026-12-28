/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-27
 */
#include "core/mem.h"

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

constexpr u64 HEAP_BUF_INITIAL_CAP = 64;

struct MappedBuffer {
    Allocator allocator;
    const u8* data;
    u64 length;
    bool is_mapped;
};

/**
 * read exactly size bytes from offset zero of descriptor into allocator-owned memory.
 *
 * retries interrupted pread calls and frees partial storage on read failure.
 *
 * @param allocator valid allocator owning the resulting byte block
 * @param descriptor open readable file descriptor
 * @param size exact number of bytes to read
 * @param out_data non-null output receiving the populated byte pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW if size exceeds SIZE_MAX or
 * INT64_MAX, STATUS_ERR_OOM on allocation failure, or STATUS_ERR_IO on short read or read error
 */
[[nodiscard]] static ExecStatus read_descriptor_bytes(
    Allocator allocator,
    i32 descriptor,
    u64 size,
    u8** out_data
) {
    if (size > static_cast(u64, SIZE_MAX) || size > static_cast(u64, INT64_MAX)) {
        return STATUS_ERR_OVERFLOW;
    }
    void* raw_data = nullptr;
    ExecStatus status = allocator_alloc(allocator, size, 1, &raw_data);
    if (status != STATUS_OK) {
        return status;
    }
    u8* bytes = static_cast(u8*, raw_data);
    u64 total_read = 0;
    while (total_read < size) {
        i64 read_count = static_cast(
            i64, pread(
                     static_cast(int, descriptor), bytes + total_read,
                     static_cast(usize, size - total_read), static_cast(off_t, total_read)
                 )
        );
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            allocator_free(allocator, bytes, size);
            return STATUS_ERR_IO;
        }
        if (read_count == 0) {
            allocator_free(allocator, bytes, size);
            return STATUS_ERR_IO;
        }
        total_read += static_cast(u64, read_count);
    }
    *out_data = bytes;
    return STATUS_OK;
}

/**
 * allocate an uninitialized heap block of the requested byte length.
 *
 * @param length number of bytes to allocate
 * @return allocated pointer, or null on overflow or out-of-memory
 */
[[nodiscard]] void* core_alloc(u64 length) {
    if (length > static_cast(u64, SIZE_MAX)) {
        return nullptr;
    }
    return malloc(static_cast(usize, length));
}

/**
 * allocate a zero-initialized array from the system heap.
 *
 * @param count number of elements to allocate
 * @param element_size byte size of each element
 * @return allocated pointer, or null on overflow or out-of-memory
 */
[[nodiscard]] void* core_calloc(u64 count, u64 element_size) {
    if (count > static_cast(u64, SIZE_MAX) || element_size > static_cast(u64, SIZE_MAX)) {
        return nullptr;
    }
    return calloc(static_cast(usize, count), static_cast(usize, element_size));
}

/**
 * resize an existing heap allocation to length bytes.
 *
 * @param memory previously allocated block, or null to allocate fresh storage
 * @param length desired new byte length
 * @return resized pointer, or null on overflow or out-of-memory
 */
[[nodiscard]] void* core_realloc(void* memory, u64 length) {
    if (length > static_cast(u64, SIZE_MAX)) {
        return nullptr;
    }
    return realloc(memory, static_cast(usize, length));
}

/**
 * release a block previously allocated by the core heap wrappers.
 *
 * safely ignores a null pointer.
 *
 * @param memory pointer to release, or null for a no-op
 */
void core_free(void* memory) {
    free(memory);
}

/**
 * copy length non-overlapping bytes from source to target.
 *
 * no-op when length is zero.
 *
 * @param target destination memory pointer, must be non-null when length is nonzero
 * @param source source memory pointer, must be non-null when length is nonzero
 * @param length number of bytes to copy
 */
void core_memcpy(void* target, const void* source, u64 length) {
    if (length == 0) {
        return;
    }
    assert(target != nullptr && source != nullptr);
    assert(length <= static_cast(u64, SIZE_MAX));
    memcpy(target, source, static_cast(usize, length));
}

/**
 * copy length possibly overlapping bytes from source to target.
 *
 * no-op when length is zero.
 *
 * @param target destination memory pointer, must be non-null when length is nonzero
 * @param source source memory pointer, must be non-null when length is nonzero
 * @param length number of bytes to move
 */
void core_memmove(void* target, const void* source, u64 length) {
    if (length == 0) {
        return;
    }
    assert(target != nullptr && source != nullptr);
    assert(length <= static_cast(u64, SIZE_MAX));
    memmove(target, source, static_cast(usize, length));
}

/**
 * fill length bytes starting at target with the specified byte value.
 *
 * no-op when length is zero.
 *
 * @param target destination memory pointer, must be non-null when length is nonzero
 * @param value byte value to write
 * @param length number of bytes to fill
 */
void core_memset(void* target, u8 value, u64 length) {
    if (length == 0) {
        return;
    }
    assert(target != nullptr);
    assert(length <= static_cast(u64, SIZE_MAX));
    memset(target, static_cast(int, value), static_cast(usize, length));
}

/**
 * initialize a transitional HeapBuf to the empty state.
 *
 * @param buffer non-null buffer to initialize
 */
void heap_buf_init(HeapBuf* buffer) {
    assert(buffer != nullptr);
    *buffer = (HeapBuf){ 0 };
}

/**
 * reserve capacity for at least needed_capacity bytes in a transitional HeapBuf.
 *
 * @param buffer non-null buffer to grow
 * @param needed_capacity minimum byte capacity required
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus heap_buf_reserve(HeapBuf* buffer, u64 needed_capacity) {
    assert(buffer != nullptr);
    if (needed_capacity <= buffer->cap) {
        return STATUS_OK;
    }
    if (needed_capacity > static_cast(u64, SIZE_MAX)) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 new_capacity = buffer->cap;
    if (new_capacity == 0) {
        new_capacity = HEAP_BUF_INITIAL_CAP;
    }
    if (new_capacity < needed_capacity) {
        if (buffer->cap > static_cast(u64, SIZE_MAX) / 2) {
            new_capacity = needed_capacity;
        } else {
            u64 doubled = HEAP_BUF_INITIAL_CAP;
            if (buffer->cap != 0) {
                doubled = buffer->cap * 2;
            }
            new_capacity = max_u64(needed_capacity, doubled);
        }
    }
    u8* next_data = realloc(buffer->data, static_cast(usize, new_capacity));
    if (next_data == nullptr) {
        return STATUS_ERR_OOM;
    }
    buffer->data = next_data;
    buffer->cap = new_capacity;
    return STATUS_OK;
}

/**
 * resize a transitional HeapBuf to new_length bytes, zero-filling newly grown bytes.
 *
 * @param buffer non-null buffer to resize
 * @param new_length desired logical length in bytes
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus heap_buf_resize(HeapBuf* buffer, u64 new_length) {
    assert(buffer != nullptr);
    if (new_length > buffer->cap) {
        ExecStatus status = heap_buf_reserve(buffer, new_length);
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (new_length > buffer->len && buffer->data != nullptr) {
        memset(buffer->data + buffer->len, 0, static_cast(usize, new_length - buffer->len));
    }
    buffer->len = new_length;
    return STATUS_OK;
}

/**
 * append length raw bytes to a transitional HeapBuf.
 *
 * @param buffer non-null destination buffer
 * @param data source bytes, must be non-null when length is nonzero
 * @param length number of bytes to append
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus heap_buf_append(HeapBuf* buffer, const void* data, u64 length) {
    assert(buffer != nullptr);
    if (length == 0) {
        return STATUS_OK;
    }
    assert(data != nullptr);
    if (buffer->len > UINT64_MAX - length) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus status = heap_buf_reserve(buffer, buffer->len + length);
    if (status != STATUS_OK) {
        return status;
    }
    assert(length <= static_cast(u64, SIZE_MAX));
    memcpy(buffer->data + buffer->len, data, static_cast(usize, length));
    buffer->len += length;
    return STATUS_OK;
}

/**
 * release backing storage of a transitional HeapBuf and reset its fields to zero.
 *
 * @param buffer non-null buffer to destroy
 */
void heap_buf_destroy(HeapBuf* buffer) {
    assert(buffer != nullptr);
    free(buffer->data);
    *buffer = (HeapBuf){ 0 };
}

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
[[nodiscard]] ExecStatus mapped_buffer_create_empty(
    Allocator allocator,
    MappedBuffer** out_buffer
) {
    if (out_buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_buffer = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    void* raw_buffer = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(MappedBuffer)), static_cast(u64, alignof(MappedBuffer)),
        &raw_buffer
    );
    if (status != STATUS_OK) {
        return status;
    }
    MappedBuffer* buffer = static_cast(MappedBuffer*, raw_buffer);
    buffer->allocator = allocator;
    *out_buffer = buffer;
    return STATUS_OK;
}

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
    i32 descriptor,
    u64 size,
    u64 mmap_threshold,
    MappedBuffer** out_buffer
) {
    if (out_buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_buffer = nullptr;
    bool missing_fd = size > 0 && descriptor < 0;
    if (!allocator_is_valid(allocator) || missing_fd) {
        return STATUS_ERR_INVALID;
    }
    if (size > static_cast(u64, SIZE_MAX)) {
        return STATUS_ERR_OVERFLOW;
    }
    MappedBuffer* buffer = nullptr;
    ExecStatus status = mapped_buffer_create_empty(allocator, &buffer);
    if (status != STATUS_OK) {
        return status;
    }
    if (size == 0) {
        *out_buffer = buffer;
        return STATUS_OK;
    }
    if (size >= mmap_threshold) {
        void* mapped = mmap(
            nullptr, static_cast(usize, size), PROT_READ, MAP_PRIVATE, static_cast(int, descriptor),
            0
        );
        if (mapped != MAP_FAILED) {
            buffer->data = static_cast(const u8*, mapped);
            buffer->length = size;
            buffer->is_mapped = true;
            *out_buffer = buffer;
            return STATUS_OK;
        }
    }
    u8* heap_data = nullptr;
    status = read_descriptor_bytes(allocator, descriptor, size, &heap_data);
    if (status != STATUS_OK) {
        allocator_free(allocator, buffer, static_cast(u64, sizeof(MappedBuffer)));
        return status;
    }
    buffer->data = heap_data;
    buffer->length = size;
    buffer->is_mapped = false;
    *out_buffer = buffer;
    return STATUS_OK;
}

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
) {
    if (out_buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_buffer = nullptr;
    bool null_data = source.len > 0 && source.ptr == nullptr;
    if (!allocator_is_valid(allocator) || null_data) {
        return STATUS_ERR_INVALID;
    }
    if (source.len > static_cast(u64, SIZE_MAX)) {
        return STATUS_ERR_OVERFLOW;
    }
    MappedBuffer* buffer = nullptr;
    ExecStatus status = mapped_buffer_create_empty(allocator, &buffer);
    if (status != STATUS_OK) {
        return status;
    }
    if (source.len == 0) {
        *out_buffer = buffer;
        return STATUS_OK;
    }
    void* copy = nullptr;
    status = allocator_alloc(allocator, source.len, 1, &copy);
    if (status != STATUS_OK) {
        allocator_free(allocator, buffer, static_cast(u64, sizeof(MappedBuffer)));
        return status;
    }
    memcpy(copy, source.ptr, static_cast(usize, source.len));
    buffer->data = static_cast(const u8*, copy);
    buffer->length = source.len;
    buffer->is_mapped = false;
    *out_buffer = buffer;
    return STATUS_OK;
}

/**
 * copy a memory-mapped buffer into allocator-owned heap storage and unmap the file mapping.
 *
 * no-op when the buffer is already backed by allocator memory or empty.
 *
 * @param buffer target mapped buffer handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID if buffer is null, or
 * STATUS_ERR_OOM when copying fails while leaving the original mapping intact
 */
[[nodiscard]] ExecStatus mapped_buffer_promote(MappedBuffer* buffer) {
    if (buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (!buffer->is_mapped) {
        return STATUS_OK;
    }
    if (buffer->length == 0 || buffer->data == nullptr) {
        buffer->is_mapped = false;
        return STATUS_OK;
    }
    assert(buffer->length <= static_cast(u64, SIZE_MAX));
    void* copy = nullptr;
    ExecStatus status = allocator_alloc(buffer->allocator, buffer->length, 1, &copy);
    if (status != STATUS_OK) {
        return status;
    }
    memcpy(copy, buffer->data, static_cast(usize, buffer->length));
    munmap(const_cast(void*, buffer->data), static_cast(usize, buffer->length));
    buffer->data = static_cast(const u8*, copy);
    buffer->is_mapped = false;
    return STATUS_OK;
}

/**
 * return a read-only slice over the bytes owned or mapped by buffer.
 *
 * @param buffer target mapped buffer handle, or null
 * @return byte slice over the contents, or an empty slice when null or empty
 */
[[nodiscard]] ByteSlice mapped_buffer_slice(const MappedBuffer* buffer) {
    if (buffer == nullptr || buffer->length == 0) {
        return slice_empty();
    }
    if (buffer->data == nullptr) {
        return slice_empty();
    }
    return slice_from_parts(buffer->data, buffer->length);
}

/**
 * report whether buffer currently holds a live memory mapping.
 *
 * @param buffer target mapped buffer handle, or null
 * @return true when backed by mmap, false otherwise
 */
[[nodiscard]] bool mapped_buffer_is_mapped(const MappedBuffer* buffer) {
    return buffer != nullptr && buffer->is_mapped;
}

/**
 * unmap or free the backing storage of a MappedBuffer and release the handle itself.
 *
 * safely ignores a null buffer pointer.
 *
 * @param buffer handle to destroy, or null for a no-op
 */
void mapped_buffer_destroy(MappedBuffer* buffer) {
    if (buffer == nullptr) {
        return;
    }
    Allocator allocator = buffer->allocator;
    if (buffer->data != nullptr && buffer->length > 0) {
        assert(buffer->length <= static_cast(u64, SIZE_MAX));
        if (buffer->is_mapped) {
            munmap(const_cast(void*, buffer->data), static_cast(usize, buffer->length));
        } else {
            allocator_free(allocator, const_cast(void*, buffer->data), buffer->length);
        }
    }
    allocator_free(allocator, buffer, static_cast(u64, sizeof(MappedBuffer)));
}
