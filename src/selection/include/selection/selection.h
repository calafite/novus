/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/change.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct {
    u64 anchor;
    u64 head;
} Selection;

typedef struct SelectionSet SelectionSet;

typedef enum : u8 {
    SEL_MAP_FORWARD = 0,
    SEL_MAP_INVERSE = 1,
} SelMapDir;

constexpr u8 SEL_BLOB_VERSION = 1;

/**
 * return the lower byte offset of a selection regardless of direction.
 *
 * @param selection selection range to inspect
 * @return minimum of anchor and head
 */
[[nodiscard]] static inline u64 sel_start(Selection selection) {
    if (selection.anchor < selection.head) {
        return selection.anchor;
    }
    return selection.head;
}

/**
 * return the upper byte offset of a selection regardless of direction.
 *
 * @param selection selection range to inspect
 * @return maximum of anchor and head
 */
[[nodiscard]] static inline u64 sel_end(Selection selection) {
    if (selection.anchor < selection.head) {
        return selection.head;
    }
    return selection.anchor;
}

/**
 * return the byte span length of a selection.
 *
 * @param selection selection range to measure
 * @return distance between start and end offsets
 */
[[nodiscard]] static inline u64 sel_len(Selection selection) {
    return sel_end(selection) - sel_start(selection);
}

/**
 * report whether a selection spans zero bytes.
 *
 * @param selection selection range to inspect
 * @return true when anchor equals head
 */
[[nodiscard]] static inline bool sel_is_empty(Selection selection) {
    return selection.anchor == selection.head;
}

/**
 * report whether a selection is oriented forward or empty.
 *
 * @param selection selection range to inspect
 * @return true when head is at or after anchor
 */
[[nodiscard]] static inline bool sel_is_forward(Selection selection) {
    return selection.head >= selection.anchor;
}

/**
 * construct a zero-width selection positioned at a single byte offset.
 *
 * @param position byte offset for both anchor and head
 * @return empty selection at position
 */
[[nodiscard]] static inline Selection sel_point(u64 position) {
    return (Selection){ .anchor = position, .head = position };
}

/**
 * construct a selection covering start to end with the requested direction.
 *
 * @param start lower byte offset
 * @param end upper byte offset
 * @param forward true to place head at end, false to place head at start
 * @return directed selection range
 */
[[nodiscard]] static inline Selection sel_from_range(u64 start, u64 end, bool forward) {
    if (forward) {
        return (Selection){ .anchor = start, .head = end };
    }
    return (Selection){ .anchor = end, .head = start };
}

/**
 * collapse a selection to a zero-width point at its head offset.
 *
 * @param selection selection range to collapse
 * @return zero-width selection at head
 */
[[nodiscard]] static inline Selection sel_collapse(Selection selection) {
    return sel_point(selection.head);
}

/**
 * extend a selection to a new head offset while preserving its anchor.
 *
 * @param selection selection range to extend
 * @param new_head replacement head byte offset
 * @return selection with the original anchor and new head
 */
[[nodiscard]] static inline Selection sel_extend(Selection selection, u64 new_head) {
    return (Selection){ .anchor = selection.anchor, .head = new_head };
}

/**
 * swap the anchor and head offsets of a selection.
 *
 * @param selection selection range to reverse
 * @return selection with anchor and head exchanged
 */
[[nodiscard]] static inline Selection sel_flip(Selection selection) {
    return (Selection){ .anchor = selection.head, .head = selection.anchor };
}

/**
 * convert a selection to its ordered half-open byte range.
 *
 * @param selection selection range to convert
 * @return byte range covering start to end
 */
[[nodiscard]] static inline ByteRange sel_range(Selection selection) {
    return range_new(byte_offset(sel_start(selection)), byte_offset(sel_end(selection)));
}

/**
 * test whether a byte offset falls inside the half-open span of a selection.
 *
 * @param selection selection range to test
 * @param offset byte offset to check
 * @return true when start is at most offset and offset is less than end
 */
[[nodiscard]] static inline bool sel_contains(Selection selection, u64 offset) {
    return offset >= sel_start(selection) && offset < sel_end(selection);
}

/**
 * allocate an empty selection set backed by the given allocator.
 *
 * leaves out_set set to null on error.
 *
 * @param allocator allocator owning the handle and backing storage
 * @param out_set non-null output receiving the created selection set
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus sel_set_create(Allocator allocator, SelectionSet** out_set);

/**
 * clear all entries from a selection set while retaining allocated capacity.
 *
 * safely ignores a null set pointer.
 *
 * @param set selection set to clear, or null for a no-op
 */
void sel_set_clear(SelectionSet* set);

/**
 * release a selection set and its backing storage.
 *
 * safely ignores a null set pointer.
 *
 * @param set selection set to destroy, or null for a no-op
 */
void sel_set_destroy(SelectionSet* set);

/**
 * allocate a deep copy of a selection set using the provided allocator.
 *
 * leaves out_dest set to null on error.
 *
 * @param allocator allocator owning the cloned handle and backing storage
 * @param source non-null selection set to copy
 * @param out_dest non-null output receiving the cloned selection set
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus sel_set_clone(
    Allocator allocator,
    const SelectionSet* source,
    SelectionSet** out_dest
);

/**
 * exchange the selections and primary index of two sets.
 *
 * @param first non-null selection set
 * @param second non-null selection set distinct from first
 */
void sel_set_swap(SelectionSet* first, SelectionSet* second);

/**
 * return the number of selections currently stored in a set.
 *
 * @param set non-null selection set to inspect
 * @return selection count
 */
[[nodiscard]] u64 sel_set_count(const SelectionSet* set);

/**
 * return a read-only pointer to the contiguous selection array.
 *
 * @param set non-null selection set to inspect
 * @return pointer to selection entries, or null when empty
 */
[[nodiscard]] const Selection* sel_set_items(const SelectionSet* set);

/**
 * return a mutable pointer to the contiguous selection array.
 *
 * @param set non-null selection set to mutate
 * @return pointer to mutable selection entries, or null when empty
 */
[[nodiscard]] Selection* sel_set_items_mut(SelectionSet* set);

/**
 * return the primary selection in a non-empty set.
 *
 * @param set non-null selection set containing at least one selection
 * @return primary selection value
 */
[[nodiscard]] Selection sel_set_primary(const SelectionSet* set);

/**
 * return the zero-based index of the primary selection.
 *
 * @param set non-null selection set to inspect
 * @return primary selection index
 */
[[nodiscard]] u64 sel_set_primary_index(const SelectionSet* set);

/**
 * update the primary selection index within a non-empty set.
 *
 * @param set non-null selection set to update
 * @param index valid zero-based selection index
 */
void sel_set_set_primary(SelectionSet* set, u64 index);

/**
 * append a selection to the end of a set.
 *
 * @param set non-null selection set to append to
 * @param selection selection value to store
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus sel_set_push(SelectionSet* set, Selection selection);

/**
 * replace all entries in a set with a single selection as primary.
 *
 * @param set non-null selection set to replace
 * @param selection single selection to store
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus sel_set_assign_single(SelectionSet* set, Selection selection);

/**
 * test whether two selection sets have identical items and primary indices.
 *
 * @param left first non-null selection set
 * @param right second non-null selection set
 * @return true when counts, primary indices, and all selections match
 */
[[nodiscard]] bool sel_set_equal(const SelectionSet* left, const SelectionSet* right);

/**
 * test whether a selection set satisfies sorted non-overlapping invariants.
 *
 * @param set non-null selection set to validate
 * @return true when normalized
 */
[[nodiscard]] bool sel_set_is_normalized(const SelectionSet* set);

/**
 * sort selections by start and end, merging overlaps and identical points.
 *
 * two selections merge when the later starts before the earlier ends or when both are identical
 * zero-width points. a zero-width point strictly inside a range is absorbed, while touching points
 * and adjacent ranges remain separate. merged direction follows the primary when non-empty and
 * otherwise the furthest-right constituent, breaking ties toward the later entry. a set that was
 * edited in place is never left unsorted: without scratch memory the sort runs slower instead.
 *
 * @param set non-null selection set to normalize in place
 * @return execution status; always STATUS_OK, as it only shrinks the set
 */
[[nodiscard]] ExecStatus sel_set_normalize(SelectionSet* set);

/**
 * clamp every selection endpoint to at most limit and re-normalize.
 *
 * @param set non-null selection set to clamp
 * @param limit maximum allowed byte offset
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM during normalization
 */
[[nodiscard]] ExecStatus sel_set_clamp(SelectionSet* set, u64 limit);

/**
 * map a normalized selection set through a change set and re-normalize.
 *
 * non-empty ranges map start with ASSOC_AFTER and end with ASSOC_BEFORE so boundary insertions
 * remain outside, while zero-width points use point_assoc. direction is preserved.
 *
 * @param set non-null normalized selection set to transform
 * @param changes non-null change set defining the coordinate mapping
 * @param direction forward or inverse mapping direction
 * @param point_assoc association mode for zero-width selections
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM during normalization
 */
[[nodiscard]] ExecStatus sel_set_map(
    SelectionSet* set,
    const ChangeSet* changes,
    SelMapDir direction,
    PosAssoc point_assoc
);

/**
 * serialize a normalized selection set into a byte buffer.
 *
 * writes version byte, varint count, varint primary, and per-selection gap and packed length
 * with direction bit.
 *
 * @param set non-null normalized selection set to encode
 * @param out_buffer non-null byte buffer appended with encoded bytes
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus sel_set_encode(const SelectionSet* set, ByteBuffer* out_buffer);

/**
 * deserialize a selection set from an encoded byte slice.
 *
 * clears set before decoding and leaves it empty on error.
 *
 * @param set non-null destination selection set
 * @param blob encoded selection set payload
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for malformed blobs, or
 * STATUS_ERR_OOM on buffer growth failure
 */
[[nodiscard]] ExecStatus sel_set_decode(SelectionSet* set, ByteSlice blob);
