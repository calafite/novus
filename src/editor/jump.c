/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-10
 */
#include "editor/jump.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

/**
 * returns a mutable pointer to the jump list entry array.
 *
 * @param list jump list to access, must not be null.
 * @return mutable pointer to stored jump entries.
 */
[[nodiscard]] static JumpEntry* entries_mut(JumpList* list) {
    assert(list != nullptr);

    return (JumpEntry*)list->entries.data;
}

/**
 * initializes an empty jump history list.
 *
 * @param list jump list to initialize, must not be null.
 */
void jumps_init(JumpList* list) {
    assert(list != nullptr);

    *list = (JumpList){ 0 };
    heap_buf_init(&list->entries);
}

/**
 * releases all heap storage owned by a jump history list and resets its cursor
 * index.
 *
 * @param list jump list to destroy, must not be null.
 */
void jumps_destroy(JumpList* list) {
    assert(list != nullptr);

    heap_buf_destroy(&list->entries);
    list->cur = 0;
}

/**
 * returns the number of entries currently stored in a jump history list.
 *
 * @param list jump list to inspect, must not be null.
 * @return number of stored jump entries.
 */
[[nodiscard]] uint64_t jumps_count(const JumpList* list) {
    assert(list != nullptr);

    return list->entries.len / (uint64_t)sizeof(JumpEntry);
}

/**
 * returns a read-only pointer to the contiguous array of stored jump entries.
 *
 * @param list jump list to inspect, must not be null.
 * @return pointer to the jump entry array, or null when empty.
 */
[[nodiscard]] const JumpEntry* jumps_items(const JumpList* list) {
    assert(list != nullptr);

    return (const JumpEntry*)list->entries.data;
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

    const uint64_t entry_size = (uint64_t)sizeof(JumpEntry);
    const uint64_t count = jumps_count(list);
    if (count == 0) {
        const ExecStatus status = heap_buf_append(&list->entries, &from, entry_size);
        if (status != STATUS_OK) {
            return status;
        }
        list->cur = 0;
    } else {
        assert(list->cur < count);
        entries_mut(list)[list->cur] = from;
        list->entries.len = (list->cur + 1U) * entry_size;
    }

    const ExecStatus status = heap_buf_append(&list->entries, &to, entry_size);
    if (status != STATUS_OK) {
        return status;
    }

    const uint64_t updated_count = jumps_count(list);
    list->cur = updated_count - 1U;
    if (updated_count > JUMPS_MAX) {
        core_memmove(
            list->entries.data, list->entries.data + entry_size, (updated_count - 1U) * entry_size
        );
        list->entries.len -= entry_size;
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

    const uint64_t count = jumps_count(list);
    if (count == 0) {
        return false;
    }
    assert(list->cur < count);
    const bool at_limit = forward ? list->cur + 1U >= count : list->cur == 0;
    if (at_limit) {
        return false;
    }

    JumpEntry* items = entries_mut(list);
    items[list->cur] = current;
    list->cur = forward ? list->cur + 1U : list->cur - 1U;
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
void jumps_map(JumpList* list, uint32_t buffer, const ChangeSet* changes) {
    assert(list != nullptr);
    assert(changes != nullptr);

    JumpEntry* items = entries_mut(list);
    const uint64_t count = jumps_count(list);
    for (uint64_t index = 0; index < count; index += 1U) {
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
    uint32_t buffer,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
) {
    assert(list != nullptr);
    assert(undo != nullptr);
    assert(count == 0 || steps != nullptr);

    JumpEntry* items = entries_mut(list);
    const uint64_t total = jumps_count(list);
    for (uint64_t index = 0; index < total; index += 1U) {
        if (items[index].buffer == buffer) {
            items[index].pos =
                undo_steps_map_pos(undo, steps, count, items[index].pos, ASSOC_BEFORE);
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
void jumps_forget(JumpList* list, uint32_t buffer) {
    assert(list != nullptr);

    JumpEntry* items = entries_mut(list);
    const uint64_t total = jumps_count(list);
    uint64_t kept = 0;
    uint64_t updated_cur = 0;
    for (uint64_t index = 0; index < total; index += 1U) {
        if (index == list->cur) {
            updated_cur = kept;
        }
        if (items[index].buffer != buffer) {
            items[kept] = items[index];
            kept += 1U;
        }
    }
    list->entries.len = kept * (uint64_t)sizeof(JumpEntry);
    list->cur = kept == 0 ? 0 : min_u64(updated_cur, kept - 1U);
}
