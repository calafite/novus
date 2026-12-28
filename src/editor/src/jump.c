/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "jump.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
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
 * returns a mutable pointer to the jump list entry array.
 *
 * @param list jump list to access, must not be null.
 * @return mutable pointer to stored jump entries.
 */
[[nodiscard]] static JumpEntry* entries_mut(JumpList* list) {
    assert(list != nullptr);

    return reinterpret_cast(
        JumpEntry*, reinterpret_cast(void*, byte_buffer_mutable_data(list->entries))
    );
}

/**
 * initializes an empty jump history list.
 *
 * @param list jump list to initialize, must not be null.
 * @param allocator allocator used for jump entry storage.
 */
void jumps_init(JumpList* list, Allocator allocator) {
    assert(list != nullptr);

    *list = (JumpList){ .allocator = allocator };
}

/**
 * releases all heap storage owned by a jump history list and resets its cursor
 * index.
 *
 * @param list jump list to destroy, must not be null.
 */
void jumps_destroy(JumpList* list) {
    assert(list != nullptr);

    byte_buffer_destroy(list->entries);
    list->entries = nullptr;
    list->cur = 0;
}

/**
 * returns the number of entries currently stored in a jump history list.
 *
 * @param list jump list to inspect, must not be null.
 * @return number of stored jump entries.
 */
[[nodiscard]] u64 jumps_count(const JumpList* list) {
    assert(list != nullptr);

    return byte_buffer_length(list->entries) / static_cast(u64, sizeof(JumpEntry));
}

/**
 * returns a read-only pointer to the contiguous array of stored jump entries.
 *
 * @param list jump list to inspect, must not be null.
 * @return pointer to the jump entry array, or null when empty.
 */
[[nodiscard]] const JumpEntry* jumps_items(const JumpList* list) {
    assert(list != nullptr);

    return reinterpret_cast(
        const JumpEntry*, reinterpret_cast(const void*, byte_buffer_data(list->entries))
    );
}

/**
 * records a jump from an origin location to a destination location, truncating
 * any forward history past the current index and evicting the oldest entry if
 * the list exceeds its capacity.
 *
 * @param list jump list to update, must not be null.
 * @param from location left by the cursor.
 * @param to destination location reached by the cursor.
 * @return success on update, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus jumps_leave(JumpList* list, JumpEntry from, JumpEntry to) {
    assert(list != nullptr);

    TRY(ensure_buf(&list->entries, list->allocator));
    const u64 entry_size = static_cast(u64, sizeof(JumpEntry));
    const u64 count = jumps_count(list);
    if (count == 0) {
        TRY(byte_buffer_append(
            list->entries, slice_from_parts(reinterpret_cast(const u8*, &from), entry_size)
        ));
        list->cur = 0;
    } else {
        assert(list->cur < count);
        entries_mut(list)[list->cur] = from;
        TRY(byte_buffer_resize(list->entries, (list->cur + 1U) * entry_size));
    }

    TRY(byte_buffer_append(
        list->entries, slice_from_parts(reinterpret_cast(const u8*, &to), entry_size)
    ));

    const u64 updated_count = jumps_count(list);
    list->cur = updated_count - 1U;
    if (updated_count > JUMPS_MAX) {
        u8* data = byte_buffer_mutable_data(list->entries);
        core_memmove(data, data + entry_size, (updated_count - 1U) * entry_size);
        TRY(byte_buffer_resize(list->entries, (updated_count - 1U) * entry_size));
        list->cur -= 1U;
    }
    return STATUS_OK;
}

/**
 * moves one entry backward or forward in the jump history, updating the entry
 * being left with the current cursor location.
 *
 * @param list jump list to step through, must not be null.
 * @param forward true to step forward toward newer jumps, false to step backward.
 * @param current current cursor location saved into the departed entry.
 * @param out destination receiving the target jump entry, must not be null.
 * @return true if a step succeeded, or false if the list is empty or at the end.
 */
[[nodiscard]] bool jumps_step(JumpList* list, bool forward, JumpEntry current, JumpEntry* out) {
    assert(list != nullptr);
    assert(out != nullptr);

    const u64 count = jumps_count(list);
    if (count == 0) {
        return false;
    }
    assert(list->cur < count);
    if (forward && list->cur + 1U >= count) {
        return false;
    }
    if (!forward && list->cur == 0) {
        return false;
    }

    JumpEntry* items = entries_mut(list);
    items[list->cur] = current;
    if (forward) {
        list->cur += 1U;
    } else {
        list->cur -= 1U;
    }
    *out = items[list->cur];
    return true;
}

/**
 * remaps all jump entries belonging to a buffer through a committed change set.
 *
 * @param list jump list to update, must not be null.
 * @param buffer raw identifier of the edited buffer.
 * @param changes committed change set to map through, must not be null.
 */
void jumps_map(JumpList* list, u32 buffer, const ChangeSet* changes) {
    assert(list != nullptr);
    assert(changes != nullptr);

    JumpEntry* items = entries_mut(list);
    const u64 count = jumps_count(list);
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].buffer == buffer) {
            items[index].pos = change_map_pos(changes, items[index].pos, ASSOC_BEFORE);
        }
    }
}

/**
 * remaps all jump entries belonging to a buffer through a chain of undo or
 * redo steps.
 *
 * @param list jump list to update, must not be null.
 * @param buffer raw identifier of the edited buffer.
 * @param undo undo tree owning the step nodes, must not be null.
 * @param steps array of undo steps to apply, required when count is nonzero.
 * @param count number of entries in the undo step array.
 */
void jumps_map_steps(
    JumpList* list,
    u32 buffer,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count
) {
    assert(list != nullptr);
    assert(undo != nullptr);
    assert(count == 0 || steps != nullptr);

    JumpEntry* items = entries_mut(list);
    const u64 total = jumps_count(list);
    for (u64 index = 0; index < total; index += 1U) {
        if (items[index].buffer == buffer) {
            UndoStepSlice step_slice = { .items = steps, .count = count };
            items[index].pos = undo_steps_map_pos(undo, step_slice, items[index].pos, ASSOC_BEFORE);
        }
    }
}

/**
 * removes all jump entries referencing a closed buffer and keeps the current
 * index valid within the remaining entries.
 *
 * @param list jump list to prune, must not be null.
 * @param buffer raw identifier of the removed buffer.
 */
void jumps_forget(JumpList* list, u32 buffer) {
    assert(list != nullptr);

    JumpEntry* items = entries_mut(list);
    const u64 total = jumps_count(list);
    u64 kept = 0;
    u64 updated_cur = 0;
    for (u64 index = 0; index < total; index += 1U) {
        if (index == list->cur) {
            updated_cur = kept;
        }
        if (items[index].buffer != buffer) {
            items[kept] = items[index];
            kept += 1U;
        }
    }
    if (list->entries != nullptr) {
        const ExecStatus status =
            byte_buffer_resize(list->entries, kept * static_cast(u64, sizeof(JumpEntry)));
        assert(status == STATUS_OK);
        static_cast(void, status);
    }
    if (kept == 0) {
        list->cur = 0;
    } else {
        list->cur = min_u64(updated_cur, kept - 1U);
    }
}
