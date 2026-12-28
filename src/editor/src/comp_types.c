/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-27
 */
#include "editor/comp_types.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

/**
 * initializes an empty completion state and all owned buffers.
 *
 * @param comp completion state to initialize, must not be null.
 */
void comp_state_init(CompState* comp) {
    assert(comp != nullptr);

    *comp = (CompState){ 0 };
    heap_buf_init(&comp->strings);
    heap_buf_init(&comp->items);
    heap_buf_init(&comp->extras);
    heap_buf_init(&comp->matches);
    heap_buf_init(&comp->dirs);
}

/**
 * releases all heap buffers owned by a completion state.
 *
 * @param comp completion state to destroy, must not be null.
 */
void comp_state_destroy(CompState* comp) {
    assert(comp != nullptr);

    heap_buf_destroy(&comp->strings);
    heap_buf_destroy(&comp->items);
    heap_buf_destroy(&comp->extras);
    heap_buf_destroy(&comp->matches);
    heap_buf_destroy(&comp->dirs);
}

/**
 * drops candidates and closes the popup while keeping the directory cache
 * and pending auto-open flag intact.
 *
 * @param comp completion state to reset, must not be null.
 */
void comp_state_reset(CompState* comp) {
    assert(comp != nullptr);

    comp->strings.len = 0;
    comp->items.len = 0;
    comp->extras.len = 0;
    comp->matches.len = 0;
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

    return comp->items.len / static_cast(u64, sizeof(CompItem));
}

/**
 * returns a read-only pointer to the contiguous candidate array.
 *
 * @param comp completion state to inspect, must not be null.
 * @return pointer to stored completion items, or null when empty.
 */
[[nodiscard]] const CompItem* comp_items(const CompState* comp) {
    assert(comp != nullptr);

    return reinterpret_cast(const CompItem*, comp->items.data);
}

/**
 * returns the number of ranked match entries in the completion state.
 *
 * @param comp completion state to inspect, must not be null.
 * @return stored match count.
 */
[[nodiscard]] u64 comp_match_count(const CompState* comp) {
    assert(comp != nullptr);

    return comp->matches.len / static_cast(u64, sizeof(CompMatch));
}

/**
 * returns a read-only pointer to the contiguous ranked match array.
 *
 * @param comp completion state to inspect, must not be null.
 * @return pointer to stored match entries, or null when empty.
 */
[[nodiscard]] const CompMatch* comp_matches(const CompState* comp) {
    assert(comp != nullptr);

    return reinterpret_cast(const CompMatch*, comp->matches.data);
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

    return slice_from_parts(comp->strings.data + offset, length);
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

    if (comp->strings.len + text.len > COMP_STRINGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    *offset = u32_from_u64(comp->strings.len);
    ExecStatus status = STATUS_OK;
    if (text.len > 0) {
        status = heap_buf_append(&comp->strings, text.ptr, text.len);
    }
    *length = u32_from_u64(comp->strings.len - *offset);
    return status;
}
