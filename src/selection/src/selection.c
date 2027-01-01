/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2026-12-31
 */
#include "selection/selection.h"

#include "buffer/change.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

static constexpr u64 VARINT_MAX_BYTES = 10U;
static constexpr u64 BLOB_MIN_SEL_BYTES = 2U;
static constexpr u64 POSITION_LIMIT = UINT64_MAX >> 1U;
static constexpr u64 SORT_INLINE_COUNT = 32U;

struct SelectionSet {
    Allocator allocator;
    ByteBuffer* items;
    u64 primary;
};

typedef struct {
    Selection selection;
    u64 order;
} SortEntry;

typedef struct {
    u64 start;
    u64 end;
    u64 dir_end;
    bool dir_set;
    bool dir_forward;
    bool has_primary;
    bool primary_directed;
    bool primary_forward;
} MergeGroup;

/**
 * allocate an empty selection set backed by the given allocator.
 *
 * @param allocator allocator owning the handle and backing storage
 * @param out_set non-null output receiving the created selection set
 * @return execution status; STATUS_OK on success or invalid/OOM error
 */
[[nodiscard]] ExecStatus sel_set_create(Allocator allocator, SelectionSet** out_set) {
    if (out_set == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_set = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }

    SelectionSet* set = nullptr;
    TRY(allocator_new(allocator, SelectionSet, &set));
    ByteBuffer* items = nullptr;
    const ExecStatus status = byte_buffer_create(allocator, 0U, &items);
    if (status != STATUS_OK) {
        allocator_delete(allocator, SelectionSet, set);
        return status;
    }

    *set = (SelectionSet){
        .allocator = allocator,
        .items = items,
        .primary = 0U,
    };
    *out_set = set;
    return STATUS_OK;
}

/**
 * clear all entries from a selection set while retaining capacity.
 *
 * @param set selection set to clear, or null for a no-op
 */
void sel_set_clear(SelectionSet* set) {
    if (set == nullptr) {
        return;
    }
    byte_buffer_clear(set->items);
    set->primary = 0U;
}

/**
 * release a selection set and its backing storage.
 *
 * @param set selection set to destroy, or null for a no-op
 */
void sel_set_destroy(SelectionSet* set) {
    if (set == nullptr) {
        return;
    }
    const Allocator allocator = set->allocator;
    byte_buffer_destroy(set->items);
    set->items = nullptr;
    allocator_delete(allocator, SelectionSet, set);
}

/**
 * allocate a deep copy of a selection set using the provided allocator.
 *
 * @param allocator allocator owning the cloned handle and storage
 * @param source non-null selection set to copy
 * @param out_dest non-null output receiving the cloned selection set
 * @return execution status; STATUS_OK on success or invalid/OOM error
 */
[[nodiscard]] ExecStatus sel_set_clone(
    Allocator allocator,
    const SelectionSet* source,
    SelectionSet** out_dest
) {
    if (out_dest == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_dest = nullptr;
    if (source == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }

    SelectionSet* copy = nullptr;
    TRY(sel_set_create(allocator, &copy));
    const ExecStatus status = byte_buffer_append(copy->items, byte_buffer_slice(source->items));
    if (status != STATUS_OK) {
        sel_set_destroy(copy);
        return status;
    }
    copy->primary = source->primary;
    *out_dest = copy;
    return STATUS_OK;
}

/**
 * exchange the selections and primary index of two sets.
 *
 * @param first non-null selection set
 * @param second non-null selection set distinct from first
 */
void sel_set_swap(SelectionSet* first, SelectionSet* second) {
    assert(first != nullptr);
    assert(second != nullptr);
    ByteBuffer* items = first->items;
    const u64 primary = first->primary;
    first->items = second->items;
    first->primary = second->primary;
    second->items = items;
    second->primary = primary;
}

/**
 * return the number of selections currently stored in a set.
 *
 * @param set non-null selection set to inspect
 * @return selection count
 */
[[nodiscard]] u64 sel_set_count(const SelectionSet* set) {
    assert(set != nullptr);
    return byte_buffer_length(set->items) / static_cast(u64, sizeof(Selection));
}

/**
 * return a read-only pointer to the contiguous selection array.
 *
 * @param set non-null selection set to inspect
 * @return pointer to selection entries, or null when empty
 */
[[nodiscard]] const Selection* sel_set_items(const SelectionSet* set) {
    assert(set != nullptr);
    return reinterpret_cast(const Selection*, byte_buffer_data(set->items));
}

/**
 * return a mutable pointer to the contiguous selection array.
 *
 * @param set non-null selection set to mutate
 * @return pointer to mutable selection entries, or null when empty
 */
[[nodiscard]] Selection* sel_set_items_mut(SelectionSet* set) {
    assert(set != nullptr);
    return reinterpret_cast(Selection*, byte_buffer_mutable_data(set->items));
}

/**
 * return the primary selection in a non-empty set.
 *
 * @param set non-null selection set containing at least one selection
 * @return primary selection value
 */
[[nodiscard]] Selection sel_set_primary(const SelectionSet* set) {
    assert(sel_set_count(set) > 0U);
    assert(set->primary < sel_set_count(set));
    return sel_set_items(set)[set->primary];
}

/**
 * return the zero-based index of the primary selection.
 *
 * @param set non-null selection set to inspect
 * @return primary selection index
 */
[[nodiscard]] u64 sel_set_primary_index(const SelectionSet* set) {
    assert(set != nullptr);
    return set->primary;
}

/**
 * update the primary selection index within a non-empty set.
 *
 * @param set non-null selection set to update
 * @param index valid zero-based selection index
 */
void sel_set_set_primary(SelectionSet* set, u64 index) {
    assert(index < sel_set_count(set));
    set->primary = index;
}

/**
 * append a selection to the end of a set.
 *
 * @param set non-null selection set to append to
 * @param selection selection value to store
 * @return execution status; STATUS_OK on success or growth error
 */
[[nodiscard]] ExecStatus sel_set_push(SelectionSet* set, Selection selection) {
    assert(set != nullptr);
    const ByteSlice bytes = slice_from_parts(
        reinterpret_cast(const u8*, &selection), static_cast(u64, sizeof(Selection))
    );
    return byte_buffer_append(set->items, bytes);
}

/**
 * replace all entries in a set with a single selection as primary.
 *
 * @param set non-null selection set to replace
 * @param selection single selection to store
 * @return execution status; STATUS_OK on success or growth error
 */
[[nodiscard]] ExecStatus sel_set_assign_single(SelectionSet* set, Selection selection) {
    assert(set != nullptr);
    sel_set_clear(set);
    return sel_set_push(set, selection);
}

/**
 * test whether two selection sets have identical items and primary indices.
 *
 * @param left first non-null selection set
 * @param right second non-null selection set
 * @return true when counts, primary indices, and all selections match
 */
[[nodiscard]] bool sel_set_equal(const SelectionSet* left, const SelectionSet* right) {
    assert(left != nullptr);
    assert(right != nullptr);
    const u64 count = sel_set_count(left);
    if (count != sel_set_count(right) || left->primary != right->primary) {
        return false;
    }
    const Selection* left_items = sel_set_items(left);
    const Selection* right_items = sel_set_items(right);
    for (u64 index = 0U; index < count; index += 1U) {
        const bool same_anchor = left_items[index].anchor == right_items[index].anchor;
        const bool same_head = left_items[index].head == right_items[index].head;
        if (!same_anchor || !same_head) {
            return false;
        }
    }
    return true;
}

/**
 * compare two selections by start offset and then end offset.
 *
 * @param left first selection
 * @param right second selection
 * @return true when left strictly precedes right
 */
[[nodiscard]] static bool entry_precedes(Selection left, Selection right) {
    const u64 left_start = sel_start(left);
    const u64 right_start = sel_start(right);
    return left_start < right_start
           || (left_start == right_start && sel_end(left) < sel_end(right));
}

/**
 * test whether a selection set satisfies sorted non-overlapping invariants.
 *
 * @param set non-null selection set to validate
 * @return true when normalized
 */
[[nodiscard]] bool sel_set_is_normalized(const SelectionSet* set) {
    assert(set != nullptr);
    const u64 count = sel_set_count(set);
    if (count == 0U) {
        return set->primary == 0U;
    }
    if (set->primary >= count) {
        return false;
    }
    const Selection* items = sel_set_items(set);
    for (u64 index = 1U; index < count; index += 1U) {
        const u64 prev_end = sel_end(items[index - 1U]);
        const u64 start = sel_start(items[index]);
        if (start < prev_end) {
            return false;
        }
        const bool both_empty = sel_is_empty(items[index]) && sel_is_empty(items[index - 1U]);
        if (start == prev_end && both_empty) {
            return false;
        }
    }
    return true;
}

/**
 * report whether an array of selections is already sorted in ascending order.
 *
 * @param items selection array to inspect
 * @param count number of entries in items
 * @return true when non-decreasing by start and end
 */
[[nodiscard]] static bool is_sorted(const Selection* items, u64 count) {
    for (u64 index = 1U; index < count; index += 1U) {
        if (entry_precedes(items[index], items[index - 1U])) {
            return false;
        }
    }
    return true;
}

/**
 * merge two adjacent sorted runs into the destination buffer stably.
 *
 * @param source source entry buffer
 * @param dest destination entry buffer
 * @param count total number of entries
 * @param width current sorted run width
 */
static void merge_pass(const SortEntry* source, SortEntry* dest, u64 count, u64 width) {
    for (u64 low = 0U; low < count; low += 2U * width) {
        const u64 mid = min_u64(low + width, count);
        const u64 high = min_u64(low + 2U * width, count);
        u64 left = low;
        u64 right = mid;
        u64 out = low;
        while (left < mid && right < high) {
            if (entry_precedes(source[right].selection, source[left].selection)) {
                dest[out] = source[right];
                right += 1U;
            } else {
                dest[out] = source[left];
                left += 1U;
            }
            out += 1U;
        }
        while (left < mid) {
            dest[out] = source[left];
            left += 1U;
            out += 1U;
        }
        while (right < high) {
            dest[out] = source[right];
            right += 1U;
            out += 1U;
        }
    }
}

/**
 * stably sort selections without allocating, while updating the primary index.
 *
 * costs one move per inverted pair, so it only stands in when a merge sort has no scratch memory.
 *
 * @param set selection set to sort
 */
static void insertion_sort(SelectionSet* set) {
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 1U; index < count; index += 1U) {
        const Selection moving = items[index];
        u64 slot = index;
        while (slot > 0U && entry_precedes(moving, items[slot - 1U])) {
            items[slot] = items[slot - 1U];
            slot -= 1U;
        }
        items[slot] = moving;
        if (set->primary == index) {
            set->primary = slot;
        } else if (set->primary >= slot && set->primary < index) {
            set->primary += 1U;
        }
    }
}

/**
 * stably merge sort selections through scratch entries while updating the primary index.
 *
 * @param set selection set to sort
 * @param source scratch storage holding two entries per selection
 */
static void merge_sort(SelectionSet* set, SortEntry* source) {
    const u64 count = sel_set_count(set);
    SortEntry* dest = source + count;
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        source[index] = (SortEntry){ .selection = items[index], .order = index };
    }
    for (u64 width = 1U; width < count; width *= 2U) {
        merge_pass(source, dest, count, width);
        SortEntry* swap = source;
        source = dest;
        dest = swap;
    }
    const u64 old_primary = set->primary;
    for (u64 index = 0U; index < count; index += 1U) {
        items[index] = source[index].selection;
        if (source[index].order == old_primary) {
            set->primary = index;
        }
    }
}

/**
 * stably sort selections in place while updating the primary index.
 *
 * never fails, because callers have already moved the selections when they sort them.
 *
 * @param set selection set to sort
 */
static void stable_sort(SelectionSet* set) {
    const u64 count = sel_set_count(set);
    if (count <= SORT_INLINE_COUNT) {
        SortEntry inline_entries[SORT_INLINE_COUNT * 2U] = { 0 };
        merge_sort(set, inline_entries);
        return;
    }
    const u64 bytes = 2U * count * static_cast(u64, sizeof(SortEntry));
    void* scratch = nullptr;
    if (allocator_alloc(set->allocator, bytes, alignof(SortEntry), &scratch) != STATUS_OK) {
        insertion_sort(set);
        return;
    }
    merge_sort(set, static_cast(SortEntry*, scratch));
    allocator_free(set->allocator, scratch, bytes);
}

/**
 * open a merge group initialized with the first constituent selection.
 *
 * @param selection initial selection value
 * @param is_primary true when selection is the old primary entry
 * @return initialized merge group
 */
[[nodiscard]] static MergeGroup group_open(Selection selection, bool is_primary) {
    const bool directed = !sel_is_empty(selection);
    return (MergeGroup){
        .start = sel_start(selection),
        .end = sel_end(selection),
        .dir_end = sel_end(selection),
        .dir_set = directed,
        .dir_forward = sel_is_forward(selection),
        .has_primary = is_primary,
        .primary_directed = is_primary && directed,
        .primary_forward = sel_is_forward(selection),
    };
}

/**
 * test whether a sorted selection overlaps or duplicates an open merge group.
 *
 * @param group active merge group
 * @param selection next sorted selection
 * @return true when selection merges into group
 */
[[nodiscard]] static bool group_accepts(const MergeGroup* group, Selection selection) {
    const u64 start = sel_start(selection);
    if (start < group->end) {
        return true;
    }
    return start == group->end && sel_is_empty(selection) && group->start == group->end;
}

/**
 * absorb a selection into an active merge group and track direction priority.
 *
 * @param group active merge group updated in place
 * @param selection selection being merged
 * @param is_primary true when selection is the old primary entry
 */
static void group_absorb(MergeGroup* group, Selection selection, bool is_primary) {
    const u64 end = sel_end(selection);
    const bool directed = !sel_is_empty(selection);
    const bool replace_dir = !group->dir_set || end >= group->dir_end;
    if (directed && replace_dir) {
        group->dir_set = true;
        group->dir_end = end;
        group->dir_forward = sel_is_forward(selection);
    }
    if (is_primary) {
        group->has_primary = true;
        group->primary_directed = directed;
        group->primary_forward = sel_is_forward(selection);
    }
    group->end = max_u64(group->end, end);
}

/**
 * finalize a merge group into a single normalized selection.
 *
 * @param group completed merge group
 * @return merged selection with resolved direction
 */
[[nodiscard]] static Selection group_close(const MergeGroup* group) {
    bool forward = true;
    if (group->primary_directed) {
        forward = group->primary_forward;
    } else if (group->dir_set) {
        forward = group->dir_forward;
    }
    return sel_from_range(group->start, group->end, forward);
}

/**
 * sort selections by start and end, merging overlaps and identical points.
 *
 * @param set non-null selection set to normalize in place
 * @return execution status; always STATUS_OK, as it only shrinks the set
 */
[[nodiscard]] ExecStatus sel_set_normalize(SelectionSet* set) {
    assert(set != nullptr);
    const u64 count = sel_set_count(set);
    if (count == 0U) {
        set->primary = 0U;
        return STATUS_OK;
    }
    assert(set->primary < count);
    Selection* items = sel_set_items_mut(set);
    if (!is_sorted(items, count)) {
        stable_sort(set);
    }

    const u64 old_primary = set->primary;
    u64 new_primary = 0U;
    u64 write = 0U;
    MergeGroup group = group_open(items[0], old_primary == 0U);
    for (u64 read = 1U; read < count; read += 1U) {
        const Selection current = items[read];
        const bool is_primary = read == old_primary;
        if (group_accepts(&group, current)) {
            group_absorb(&group, current, is_primary);
            continue;
        }
        if (group.has_primary) {
            new_primary = write;
        }
        items[write] = group_close(&group);
        write += 1U;
        group = group_open(current, is_primary);
    }
    if (group.has_primary) {
        new_primary = write;
    }
    items[write] = group_close(&group);
    write += 1U;
    TRY(byte_buffer_resize(set->items, write * static_cast(u64, sizeof(Selection))));
    set->primary = new_primary;
    return STATUS_OK;
}

/**
 * clamp every selection endpoint to at most limit and re-normalize.
 *
 * @param set non-null selection set to clamp
 * @param limit maximum allowed byte offset
 * @return execution status; STATUS_OK on success or normalization error
 */
[[nodiscard]] ExecStatus sel_set_clamp(SelectionSet* set, u64 limit) {
    assert(set != nullptr);
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        items[index].anchor = min_u64(items[index].anchor, limit);
        items[index].head = min_u64(items[index].head, limit);
    }
    return sel_set_normalize(set);
}

/**
 * map a normalized selection set through a change set and re-normalize.
 *
 * @param set non-null normalized selection set to transform
 * @param changes non-null change set defining the coordinate mapping
 * @param direction forward or inverse mapping direction
 * @param point_assoc association mode for zero-width selections
 * @return execution status; STATUS_OK on success or normalization error
 */
[[nodiscard]] ExecStatus sel_set_map(
    SelectionSet* set,
    const ChangeSet* changes,
    SelMapDir direction,
    PosAssoc point_assoc
) {
    assert(set != nullptr);
    assert(changes != nullptr);
    assert(sel_set_is_normalized(set));
    const u64 count = sel_set_count(set);
    if (count == 0U || change_set_count(changes) == 0U) {
        return STATUS_OK;
    }
    ChangeCursor cursor = { 0 };
    change_cursor_init(&cursor, changes, direction == SEL_MAP_INVERSE);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        const Selection current = items[index];
        if (sel_is_empty(current)) {
            items[index] = sel_point(change_cursor_map(&cursor, current.head, point_assoc));
            continue;
        }
        const u64 start = change_cursor_map(&cursor, sel_start(current), ASSOC_AFTER);
        const u64 end = change_cursor_map(&cursor, sel_end(current), ASSOC_BEFORE);
        items[index] =
            sel_from_range(min_u64(start, end), max_u64(start, end), sel_is_forward(current));
    }
    return sel_set_normalize(set);
}

/**
 * encode an unsigned 64-bit integer as LEB128 varint bytes into a byte buffer.
 *
 * @param out_buffer destination byte buffer
 * @param value integer value to encode
 * @return execution status; STATUS_OK on success or growth error
 */
[[nodiscard]] static ExecStatus put_varint(ByteBuffer* out_buffer, u64 value) {
    u8 bytes[VARINT_MAX_BYTES] = { 0 };
    u64 count = 0U;
    while (value >= 0x80U) {
        bytes[count] = narrow_u8((value & 0x7FU) | 0x80U);
        count += 1U;
        value >>= 7U;
    }
    bytes[count] = narrow_u8(value);
    count += 1U;
    return byte_buffer_append(out_buffer, slice_from_parts(bytes, count));
}

/**
 * decode a canonical LEB128 varint from blob starting at cursor.
 *
 * @param blob input byte slice
 * @param cursor in-out byte offset advanced past the decoded varint
 * @param out_value non-null output receiving the decoded integer
 * @return true when a canonical varint was decoded
 */
[[nodiscard]] static bool get_varint(ByteSlice blob, u64* cursor, u64* out_value) {
    u64 value = 0U;
    for (u64 index = 0U; index < VARINT_MAX_BYTES; index += 1U) {
        if (*cursor >= blob.len) {
            return false;
        }
        const u8 byte = blob.ptr[*cursor];
        *cursor += 1U;
        const u64 payload = static_cast(u64, byte & 0x7FU);
        if (index == VARINT_MAX_BYTES - 1U && payload > 1U) {
            return false;
        }
        value |= payload << (7U * index);
        if ((byte & 0x80U) == 0U) {
            if (byte == 0U && index > 0U) {
                return false;
            }
            *out_value = value;
            return true;
        }
    }
    return false;
}

/**
 * serialize a normalized selection set into a byte buffer.
 *
 * @param set non-null normalized selection set to encode
 * @param out_buffer non-null byte buffer appended with encoded bytes
 * @return execution status; STATUS_OK on success or growth error
 */
[[nodiscard]] ExecStatus sel_set_encode(const SelectionSet* set, ByteBuffer* out_buffer) {
    assert(set != nullptr);
    assert(out_buffer != nullptr);
    assert(sel_set_is_normalized(set));
    const u64 count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    const u8 version = SEL_BLOB_VERSION;
    TRY(byte_buffer_append(out_buffer, slice_from_parts(&version, 1U)));
    TRY(put_varint(out_buffer, count));
    TRY(put_varint(out_buffer, set->primary));
    u64 prev_end = 0U;
    for (u64 index = 0U; index < count; index += 1U) {
        const u64 start = sel_start(items[index]);
        const u64 length = sel_len(items[index]);
        assert(sel_end(items[index]) <= POSITION_LIMIT);
        u64 backward = 0U;
        if (!sel_is_empty(items[index]) && !sel_is_forward(items[index])) {
            backward = 1U;
        }
        TRY(put_varint(out_buffer, start - prev_end));
        TRY(put_varint(out_buffer, (length << 1U) | backward));
        prev_end = sel_end(items[index]);
    }
    return STATUS_OK;
}

/**
 * decode one selection entry from an encoded blob relative to prev_end.
 *
 * @param blob encoded byte slice
 * @param cursor in-out byte offset into blob
 * @param prev_end in-out previous selection end offset
 * @param out_selection non-null output receiving the decoded selection
 * @return true when a valid entry was decoded
 */
[[nodiscard]] static bool decode_entry(
    ByteSlice blob,
    u64* cursor,
    u64* prev_end,
    Selection* out_selection
) {
    u64 gap = 0U;
    u64 packed = 0U;
    if (!get_varint(blob, cursor, &gap) || !get_varint(blob, cursor, &packed)) {
        return false;
    }
    const u64 length = packed >> 1U;
    if (gap > POSITION_LIMIT - *prev_end || length > POSITION_LIMIT - *prev_end - gap) {
        return false;
    }
    const u64 start = *prev_end + gap;
    *out_selection = sel_from_range(start, start + length, (packed & 1U) == 0U);
    *prev_end = start + length;
    return true;
}

/**
 * deserialize a selection set from an encoded byte slice.
 *
 * @param set non-null destination selection set
 * @param blob encoded selection set payload
 * @return execution status; STATUS_OK on success or invalid/OOM error
 */
[[nodiscard]] ExecStatus sel_set_decode(SelectionSet* set, ByteSlice blob) {
    assert(set != nullptr);
    sel_set_clear(set);
    if (blob.len == 0U || blob.ptr[0] != SEL_BLOB_VERSION) {
        return STATUS_ERR_INVALID;
    }
    u64 cursor = 1U;
    u64 count = 0U;
    u64 primary = 0U;
    if (!get_varint(blob, &cursor, &count) || !get_varint(blob, &cursor, &primary)) {
        return STATUS_ERR_INVALID;
    }
    if (count > (blob.len - cursor) / BLOB_MIN_SEL_BYTES) {
        return STATUS_ERR_INVALID;
    }
    if (count == 0U && primary != 0U) {
        return STATUS_ERR_INVALID;
    }
    if (count > 0U && primary >= count) {
        return STATUS_ERR_INVALID;
    }
    TRY(byte_buffer_reserve(set->items, count * static_cast(u64, sizeof(Selection))));
    u64 prev_end = 0U;
    for (u64 index = 0U; index < count; index += 1U) {
        Selection entry = { 0 };
        if (!decode_entry(blob, &cursor, &prev_end, &entry)) {
            sel_set_clear(set);
            return STATUS_ERR_INVALID;
        }
        const ExecStatus status = sel_set_push(set, entry);
        if (status != STATUS_OK) {
            sel_set_clear(set);
            return status;
        }
    }
    if (cursor != blob.len) {
        sel_set_clear(set);
        return STATUS_ERR_INVALID;
    }
    set->primary = primary;
    if (!sel_set_is_normalized(set)) {
        sel_set_clear(set);
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}
