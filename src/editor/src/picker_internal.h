/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/picker.h"

/**
 * lazily allocate a byte buffer using allocator when slot is null.
 *
 * @param slot pointer to a byte buffer handle slot, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static inline ExecStatus picker_ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * append length raw bytes from data onto buffer.
 *
 * @param buffer destination byte buffer, must not be null.
 * @param data source bytes pointer, must be non-null when length is nonzero.
 * @param length number of bytes to append.
 * @return success on completion, overflow, or an allocation error.
 */
[[nodiscard]] static inline ExecStatus picker_append_raw(
    ByteBuffer* buffer,
    const void* data,
    u64 length
) {
    return byte_buffer_append(buffer, slice_from_parts(reinterpret_cast(const u8*, data), length));
}

/**
 * rebuild and sort picker's filtered match list against the current query text.
 *
 * @param picker picker state to refilter, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_refilter(PickerState* picker);
