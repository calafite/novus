/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"

/**
 * maximum number of entries retained in a jump history list before older
 * entries are evicted from the front.
 */
constexpr u32 JUMPS_MAX = 100;

/**
 * single recorded cursor location in a jump list, storing a byte offset and
 * the raw buffer identifier.
 */
typedef struct {
    u64 pos;
    u32 buffer;
} JumpEntry;

/**
 * linear cursor navigation history arranged like browser history: the entry at
 * the current index holds the active location, earlier entries hold backward
 * targets, and later entries hold forward targets. recording a new jump drops
 * any forward tail, positions follow buffer edits, and closing a buffer removes
 * its entries.
 */
typedef struct {
    Allocator allocator;
    ByteBuffer* entries;
    u64 cur;
} JumpList;

/**
 * initializes an empty jump history list.
 *
 * @param list jump list to initialize, must not be null.
 * @param allocator allocator used for jump entry storage.
 */
void jumps_init(JumpList* list, Allocator allocator);

/**
 * releases all heap storage owned by a jump history list and resets its cursor
 * index.
 *
 * @param list jump list to destroy, must not be null.
 */
void jumps_destroy(JumpList* list);

/**
 * returns the number of entries currently stored in a jump history list.
 *
 * @param list jump list to inspect, must not be null.
 * @return number of stored jump entries.
 */
[[nodiscard]] u64 jumps_count(const JumpList* list);

/**
 * returns a read-only pointer to the contiguous array of stored jump entries.
 *
 * @param list jump list to inspect, must not be null.
 * @return pointer to the jump entry array, or null when empty.
 */
[[nodiscard]] const JumpEntry* jumps_items(const JumpList* list);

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
[[nodiscard]] ExecStatus jumps_leave(JumpList* list, JumpEntry from, JumpEntry to);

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
[[nodiscard]] bool jumps_step(JumpList* list, bool forward, JumpEntry current, JumpEntry* out);

/**
 * remaps all jump entries belonging to a buffer through a committed change set.
 *
 * @param list jump list to update, must not be null.
 * @param buffer raw identifier of the edited buffer.
 * @param changes committed change set to map through, must not be null.
 */
void jumps_map(JumpList* list, u32 buffer, const ChangeSet* changes);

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
);

/**
 * removes all jump entries referencing a closed buffer and keeps the current
 * index valid within the remaining entries.
 *
 * @param list jump list to prune, must not be null.
 * @param buffer raw identifier of the removed buffer.
 */
void jumps_forget(JumpList* list, u32 buffer);
