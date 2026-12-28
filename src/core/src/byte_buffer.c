/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-28
 */
#include "core/byte_buffer.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stddef.h>

static constexpr u64 BYTE_BUFFER_INITIAL_CAPACITY = 64;

struct ByteBuffer {
    Allocator allocator;
    u8* data;
    u64 length;
    u64 capacity;
};

/**
 * allocate an empty dynamic byte buffer backed by the given allocator.
 *
 * pre-reserves storage when initial_capacity is nonzero. leaves out_buffer set to null on error.
 *
 * @param allocator valid allocator owning both the handle and its backing bytes
 * @param initial_capacity initial byte capacity to reserve, or zero to defer allocation
 * @param out_buffer non-null output receiving the created buffer handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW if initial_capacity exceeds SIZE_MAX, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus byte_buffer_create(
    Allocator allocator,
    u64 initial_capacity,
    ByteBuffer** out_buffer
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
        allocator, static_cast(u64, sizeof(ByteBuffer)), static_cast(u64, alignof(ByteBuffer)),
        &raw_buffer
    );
    if (status != STATUS_OK) {
        return status;
    }
    ByteBuffer* buffer = static_cast(ByteBuffer*, raw_buffer);
    buffer->allocator = allocator;
    if (initial_capacity > 0) {
        status = byte_buffer_reserve(buffer, initial_capacity);
        if (status != STATUS_OK) {
            allocator_free(allocator, buffer, static_cast(u64, sizeof(ByteBuffer)));
            return status;
        }
    }
    *out_buffer = buffer;
    return STATUS_OK;
}

/**
 * release a byte buffer and its backing storage.
 *
 * safely ignores a null buffer pointer.
 *
 * @param buffer handle to destroy, or null for a no-op
 */
void byte_buffer_destroy(ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return;
    }
    Allocator allocator = buffer->allocator;
    allocator_free(allocator, buffer->data, buffer->capacity);
    allocator_free(allocator, buffer, static_cast(u64, sizeof(ByteBuffer)));
}

/**
 * ensure capacity for at least needed_capacity bytes without changing logical length.
 *
 * grows storage geometrically when reallocation is required.
 *
 * @param buffer target byte buffer handle
 * @param needed_capacity minimum byte capacity required
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID if buffer is null,
 * STATUS_ERR_OVERFLOW if needed_capacity exceeds SIZE_MAX, or STATUS_ERR_OOM when reallocation
 * fails
 */
[[nodiscard]] ExecStatus byte_buffer_reserve(ByteBuffer* buffer, u64 needed_capacity) {
    if (buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (needed_capacity <= buffer->capacity) {
        return STATUS_OK;
    }
    if (needed_capacity > static_cast(u64, SIZE_MAX)) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 new_capacity = buffer->capacity;
    if (new_capacity == 0) {
        new_capacity = BYTE_BUFFER_INITIAL_CAPACITY;
    }
    if (new_capacity < needed_capacity) {
        if (buffer->capacity > static_cast(u64, SIZE_MAX) / 2) {
            new_capacity = needed_capacity;
        } else {
            u64 doubled = BYTE_BUFFER_INITIAL_CAPACITY;
            if (buffer->capacity != 0) {
                doubled = buffer->capacity * 2;
            }
            new_capacity = max_u64(needed_capacity, doubled);
        }
    }
    void* next_data = nullptr;
    ReallocSpec spec = {
        .memory = buffer->data,
        .old_size = buffer->capacity,
        .new_size = new_capacity,
        .alignment = static_cast(u64, alignof(max_align_t)),
    };
    ExecStatus status = allocator_realloc(buffer->allocator, spec, &next_data);
    if (status != STATUS_OK) {
        return status;
    }
    buffer->data = static_cast(u8*, next_data);
    buffer->capacity = new_capacity;
    return STATUS_OK;
}

/**
 * resize the logical length of a byte buffer, zero-filling any newly exposed bytes.
 *
 * preserves existing capacity when shrinking.
 *
 * @param buffer target byte buffer handle
 * @param new_length desired logical length in bytes
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID if buffer is null,
 * STATUS_ERR_OVERFLOW if new_length exceeds SIZE_MAX, or STATUS_ERR_OOM when growth fails
 */
[[nodiscard]] ExecStatus byte_buffer_resize(ByteBuffer* buffer, u64 new_length) {
    if (buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (new_length > buffer->capacity) {
        ExecStatus status = byte_buffer_reserve(buffer, new_length);
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (new_length > buffer->length && buffer->data != nullptr) {
        core_memset(buffer->data + buffer->length, 0, new_length - buffer->length);
    }
    buffer->length = new_length;
    return STATUS_OK;
}

/**
 * reset logical length to zero while retaining allocated capacity.
 *
 * safely ignores a null buffer pointer.
 *
 * @param buffer target byte buffer handle, or null for a no-op
 */
void byte_buffer_clear(ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return;
    }
    buffer->length = 0;
}

/**
 * append bytes from a slice to the end of a byte buffer.
 *
 * treats an empty slice as a no-op when buffer is valid.
 *
 * @param buffer target byte buffer handle
 * @param source byte slice whose contents are copied to the end
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null buffer or null
 * non-empty source, STATUS_ERR_OVERFLOW on length or allocation overflow, or STATUS_ERR_OOM when
 * growth fails
 */
[[nodiscard]] ExecStatus byte_buffer_append(ByteBuffer* buffer, ByteSlice source) {
    if (buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (source.len == 0) {
        return STATUS_OK;
    }
    if (source.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (buffer->length > UINT64_MAX - source.len) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus status = byte_buffer_reserve(buffer, buffer->length + source.len);
    if (status != STATUS_OK) {
        return status;
    }
    core_memcpy(buffer->data + buffer->length, source.ptr, source.len);
    buffer->length += source.len;
    return STATUS_OK;
}

/**
 * return a read-only pointer to the buffer backing storage.
 *
 * @param buffer target byte buffer handle, or null
 * @return pointer to the first byte, or null when buffer is null or unallocated
 */
[[nodiscard]] const u8* byte_buffer_data(const ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return nullptr;
    }
    return buffer->data;
}

/**
 * return a mutable pointer to the buffer backing storage.
 *
 * @param buffer target byte buffer handle, or null
 * @return mutable pointer to the first byte, or null when buffer is null or unallocated
 */
[[nodiscard]] u8* byte_buffer_mutable_data(ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return nullptr;
    }
    return buffer->data;
}

/**
 * return the current logical length of a byte buffer in bytes.
 *
 * @param buffer target byte buffer handle, or null
 * @return byte length, or zero when buffer is null
 */
[[nodiscard]] u64 byte_buffer_length(const ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return 0;
    }
    return buffer->length;
}

/**
 * return the currently reserved capacity of a byte buffer in bytes.
 *
 * @param buffer target byte buffer handle, or null
 * @return byte capacity, or zero when buffer is null
 */
[[nodiscard]] u64 byte_buffer_capacity(const ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return 0;
    }
    return buffer->capacity;
}

/**
 * return a read-only slice covering the live bytes of a byte buffer.
 *
 * @param buffer target byte buffer handle, or null
 * @return byte slice over the buffer contents, or an empty slice when null or empty
 */
[[nodiscard]] ByteSlice byte_buffer_slice(const ByteBuffer* buffer) {
    if (buffer == nullptr || buffer->length == 0) {
        return slice_empty();
    }
    if (buffer->data == nullptr) {
        return slice_empty();
    }
    return slice_from_parts(buffer->data, buffer->length);
}

/**
 * return the allocator backing a byte buffer, or an invalid allocator when null.
 *
 * @param buffer target byte buffer handle, or null
 * @return owning allocator copy, or a zero-initialized invalid allocator when buffer is null
 */
[[nodiscard]] Allocator byte_buffer_allocator(const ByteBuffer* buffer) {
    if (buffer == nullptr) {
        return (Allocator){ 0 };
    }
    return buffer->allocator;
}
