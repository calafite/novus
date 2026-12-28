/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-28
 */
#include "editor/comp_types.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * initializes an empty completion state and all owned buffers.
 *
 * @param comp completion state to initialize, must not be null.
 * @param allocator allocator used for completion buffers.
 */
void comp_state_init(CompState* comp, Allocator allocator) {
    assert(comp != nullptr);

    *comp = (CompState){ .allocator = allocator };
}

/**
 * releases all heap buffers owned by a completion state.
 *
 * @param comp completion state to destroy, must not be null.
 */
void comp_state_destroy(CompState* comp) {
    assert(comp != nullptr);

    byte_buffer_destroy(comp->strings);
    byte_buffer_destroy(comp->items);
    byte_buffer_destroy(comp->extras);
    byte_buffer_destroy(comp->matches);
    byte_buffer_destroy(comp->dirs);
    comp->strings = nullptr;
    comp->items = nullptr;
    comp->extras = nullptr;
    comp->matches = nullptr;
    comp->dirs = nullptr;
}

/**
 * drops candidates and closes the popup while keeping the directory cache
 * and pending auto-open flag intact.
 *
 * @param comp completion state to reset, must not be null.
 */
void comp_state_reset(CompState* comp) {
    assert(comp != nullptr);

    byte_buffer_clear(comp->strings);
    byte_buffer_clear(comp->items);
    byte_buffer_clear(comp->extras);
    byte_buffer_clear(comp->matches);
    comp->selected = 0;
    comp->scroll = 0;
    comp->seq = 0;
    comp->lsp_items = 0;
    comp->lsp_strings = 0;
    comp->gather_plen = 0;
    comp->incomplete = false;
    comp->open = false;
}

/**
 * returns the number of candidates stored in the completion state.
 *
 * @param comp completion state to inspect, must not be null.
 * @return stored candidate count.
 */
[[nodiscard]] u64 comp_item_count(const CompState* comp) {
    assert(comp != nullptr);

    return byte_buffer_length(comp->items) / static_cast(u64, sizeof(CompItem));
}

/**
 * returns a read-only pointer to the contiguous candidate array.
 *
 * @param comp completion state to inspect, must not be null.
 * @return pointer to stored completion items, or null when empty.
 */
[[nodiscard]] const CompItem* comp_items(const CompState* comp) {
    assert(comp != nullptr);

    return reinterpret_cast(
        const CompItem*, reinterpret_cast(const void*, byte_buffer_data(comp->items))
    );
}

/**
 * returns the number of ranked match entries in the completion state.
 *
 * @param comp completion state to inspect, must not be null.
 * @return stored match count.
 */
[[nodiscard]] u64 comp_match_count(const CompState* comp) {
    assert(comp != nullptr);

    return byte_buffer_length(comp->matches) / static_cast(u64, sizeof(CompMatch));
}

/**
 * returns a read-only pointer to the contiguous ranked match array.
 *
 * @param comp completion state to inspect, must not be null.
 * @return pointer to stored match entries, or null when empty.
 */
[[nodiscard]] const CompMatch* comp_matches(const CompState* comp) {
    assert(comp != nullptr);

    return reinterpret_cast(
        const CompMatch*, reinterpret_cast(const void*, byte_buffer_data(comp->matches))
    );
}

/**
 * returns a byte slice into the completion string pool.
 *
 * @param comp completion state owning the string pool, must not be null.
 * @param offset byte offset within the string pool.
 * @param length byte length of the requested slice.
 * @return borrowed byte slice from the string pool.
 */
[[nodiscard]] ByteSlice comp_string(const CompState* comp, u32 offset, u32 length) {
    assert(comp != nullptr);

    if (length == 0) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(comp->strings) + offset, length);
}

/**
 * appends text to the completion string pool and writes its offset and length.
 *
 * @param comp completion state owning the string pool, must not be null.
 * @param text byte slice to copy into the pool.
 * @param offset destination for the appended byte offset, must not be null.
 * @param length destination for the appended byte length, must not be null.
 * @return success, overflow when the pool cap is exceeded, or out-of-memory.
 */
[[nodiscard]] ExecStatus comp_store(CompState* comp, ByteSlice text, u32* offset, u32* length) {
    assert(comp != nullptr);
    assert(offset != nullptr);
    assert(length != nullptr);

    const u64 cur_len = byte_buffer_length(comp->strings);
    if (cur_len + text.len > COMP_STRINGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    *offset = u32_from_u64(cur_len);
    ExecStatus status = STATUS_OK;
    if (text.len > 0) {
        TRY(ensure_buf(&comp->strings, comp->allocator));
        status = byte_buffer_append(comp->strings, text);
    }
    *length = u32_from_u64(byte_buffer_length(comp->strings) - *offset);
    return status;
}
