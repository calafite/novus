/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-31
 */
#include "buffer/change.h"
#include "change_internal.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>

struct ChangeSet {
    Allocator allocator;
    ByteBuffer* buffer;
    ByteBuffer* prefix_offsets;
};

/**
 * compute the byte size needed to store count elements of element_size.
 *
 * @param count element count to multiply
 * @param element_size byte size of one element
 * @param out_bytes output receiving the byte size on success
 * @return execution status; STATUS_OK on success or STATUS_ERR_OVERFLOW on overflow
 */
[[nodiscard]] static ExecStatus checked_byte_size(u64 count, u64 element_size, u64* out_bytes) {
    if (element_size != 0 && count > UINT64_MAX / element_size) {
        return STATUS_ERR_OVERFLOW;
    }
    *out_bytes = count * element_size;
    return STATUS_OK;
}

/**
 * return a mutable pointer to the change records stored in changes.
 *
 * @param changes non-null target change set
 * @return mutable record array pointer, or null when empty
 */
[[nodiscard]] static Change* mutable_items(ChangeSet* changes) {
    return reinterpret_cast(Change*, byte_buffer_mutable_data(changes->buffer));
}

/**
 * return a mutable pointer to the prefix post-edit offset array in changes.
 *
 * @param changes non-null target change set
 * @return mutable offset array pointer, or null when empty
 */
[[nodiscard]] static u64* mutable_offsets(ChangeSet* changes) {
    return reinterpret_cast(u64*, byte_buffer_mutable_data(changes->prefix_offsets));
}

/**
 * recompute cached post-edit start offsets starting at start_index.
 *
 * @param changes non-null change set to update
 * @param start_index first record index whose cached offset must be recomputed
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus rebuild_prefix_from(ChangeSet* changes, u64 start_index) {
    u64 count = change_set_count(changes);
    u64 offset_bytes = 0;
    ExecStatus status = checked_byte_size(count, static_cast(u64, sizeof(u64)), &offset_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_resize(changes->prefix_offsets, offset_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    if (start_index >= count) {
        return STATUS_OK;
    }
    const Change* items = change_set_items(changes);
    u64* starts = mutable_offsets(changes);
    u64 index = start_index;
    if (index == 0) {
        starts[0] = items[0].pos;
        index = 1;
    }
    for (; index < count; index += 1) {
        u64 prev_old_end = items[index - 1].pos + items[index - 1].deleted_len;
        assert(items[index].pos >= prev_old_end);
        starts[index] =
            starts[index - 1] + items[index - 1].inserted_len + (items[index].pos - prev_old_end);
    }
    return STATUS_OK;
}

/**
 * recompute all cached post-edit start offsets from the first record.
 *
 * @param changes non-null change set to update
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus rebuild_prefix(ChangeSet* changes) {
    return rebuild_prefix_from(changes, 0);
}

typedef struct {
    u64 index;
    u64 offset;
    PosAssoc assoc;
} MapQuery;

/**
 * map a pre-edit offset against the change record at query.index.
 *
 * @param items sorted change records
 * @param starts cached post-edit start offsets matching items
 * @param query record index, pre-edit byte offset, and boundary association
 * @return mapped post-edit byte offset
 */
[[nodiscard]] static u64 map_at_index(const Change* items, const u64* starts, MapQuery query) {
    Change record = items[query.index];
    u64 new_start = starts[query.index];
    u64 old_end = record.pos + record.deleted_len;
    if (record.deleted_len == 0 && query.offset == record.pos) {
        if (query.assoc == ASSOC_BEFORE) {
            return new_start;
        }
        return new_start + record.inserted_len;
    }
    if (query.offset >= old_end) {
        return new_start + record.inserted_len + (query.offset - old_end);
    }
    if (query.offset == record.pos) {
        return new_start;
    }
    if (query.assoc == ASSOC_BEFORE) {
        return new_start;
    }
    return new_start + record.inserted_len;
}

/**
 * map a post-edit offset back to pre-edit coordinates against the record at query.index.
 *
 * @param items sorted change records
 * @param starts cached post-edit start offsets matching items
 * @param query record index, post-edit byte offset, and boundary association
 * @return mapped pre-edit byte offset
 */
[[nodiscard]] static u64 map_inverse_at(const Change* items, const u64* starts, MapQuery query) {
    Change inverted = {
        .pos = starts[query.index],
        .deleted_len = items[query.index].inserted_len,
        .inserted_len = items[query.index].deleted_len,
    };
    u64 inv_start = items[query.index].pos;
    MapQuery inverted_query = { .index = 0, .offset = query.offset, .assoc = query.assoc };
    return map_at_index(&inverted, &inv_start, inverted_query);
}

/**
 * append or merge an edit starting at or after the final recorded change span.
 *
 * @param changes non-null change set with at least one existing record
 * @param edit_start start offset of the edit in current coordinates
 * @param deleted_length number of bytes removed
 * @param inserted_length number of bytes inserted
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus record_at_tail(
    ChangeSet* changes,
    u64 edit_start,
    u64 deleted_length,
    u64 inserted_length
) {
    u64 count = change_set_count(changes);
    Change* items = mutable_items(changes);
    u64* starts = mutable_offsets(changes);
    Change last = items[count - 1];
    u64 last_start = starts[count - 1];
    u64 last_end = last_start + last.inserted_len;

    if (edit_start > last_end) {
        u64 shift_after = (last_start - last.pos) + last.inserted_len - last.deleted_len;
        u64 next_change_bytes = 0;
        u64 next_offset_bytes = 0;
        ExecStatus status =
            checked_byte_size(count + 1, static_cast(u64, sizeof(Change)), &next_change_bytes);
        if (status == STATUS_OK) {
            status =
                checked_byte_size(count + 1, static_cast(u64, sizeof(u64)), &next_offset_bytes);
        }
        if (status != STATUS_OK) {
            return status;
        }
        status = byte_buffer_resize(changes->buffer, next_change_bytes);
        if (status != STATUS_OK) {
            return status;
        }
        status = byte_buffer_resize(changes->prefix_offsets, next_offset_bytes);
        if (status != STATUS_OK) {
            u64 rollback_bytes = count * static_cast(u64, sizeof(Change));
            ExecStatus ignore = byte_buffer_resize(changes->buffer, rollback_bytes);
            assert(ignore == STATUS_OK);
            static_cast(void, ignore);
            return status;
        }
        mutable_items(changes)[count] = (Change){
            .pos = edit_start - shift_after,
            .deleted_len = deleted_length,
            .inserted_len = inserted_length,
        };
        mutable_offsets(changes)[count] = edit_start;
        return STATUS_OK;
    }

    u64 edit_end = edit_start + deleted_length;
    u64 orig_after = 0;
    if (edit_end > last_end) {
        orig_after = edit_end - last_end;
    }
    u64 span_len = max_u64(last_end, edit_end) - last_start;
    u64 merged_del = last.deleted_len + orig_after;
    u64 merged_ins = (span_len - deleted_length) + inserted_length;
    if (merged_del == 0 && merged_ins == 0) {
        u64 shrunk_changes = (count - 1) * static_cast(u64, sizeof(Change));
        u64 shrunk_offsets = (count - 1) * static_cast(u64, sizeof(u64));
        ExecStatus st_buf = byte_buffer_resize(changes->buffer, shrunk_changes);
        ExecStatus st_off = byte_buffer_resize(changes->prefix_offsets, shrunk_offsets);
        assert(st_buf == STATUS_OK && st_off == STATUS_OK);
        static_cast(void, st_buf);
        static_cast(void, st_off);
        return STATUS_OK;
    }
    items[count - 1].deleted_len = merged_del;
    items[count - 1].inserted_len = merged_ins;
    return STATUS_OK;
}

/**
 * allocate an empty change set backed by the given allocator.
 *
 * leaves out_changes set to null on error.
 *
 * @param allocator valid allocator owning the change set handle and backing buffers
 * @param out_changes non-null output receiving the created change set handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_create(Allocator allocator, ChangeSet** out_changes) {
    if (out_changes == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_changes = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    void* raw = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(ChangeSet)), static_cast(u64, alignof(ChangeSet)), &raw
    );
    if (status != STATUS_OK) {
        return status;
    }
    ChangeSet* changes = static_cast(ChangeSet*, raw);
    changes->allocator = allocator;
    status = byte_buffer_create(allocator, 0, &changes->buffer);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &changes->prefix_offsets);
    }
    if (status != STATUS_OK) {
        change_set_destroy(changes);
        return status;
    }
    *out_changes = changes;
    return STATUS_OK;
}

/**
 * release a change set and all backing storage.
 *
 * safely ignores a null handle.
 *
 * @param changes handle to destroy, or null for a no-op
 */
void change_set_destroy(ChangeSet* changes) {
    if (changes == nullptr) {
        return;
    }
    Allocator allocator = changes->allocator;
    byte_buffer_destroy(changes->prefix_offsets);
    byte_buffer_destroy(changes->buffer);
    allocator_free(allocator, changes, static_cast(u64, sizeof(ChangeSet)));
}

/**
 * remove all recorded edits while retaining allocated buffer capacity.
 *
 * safely ignores a null handle.
 *
 * @param changes target change set, or null for a no-op
 */
void change_set_clear(ChangeSet* changes) {
    if (changes == nullptr) {
        return;
    }
    byte_buffer_clear(changes->buffer);
    byte_buffer_clear(changes->prefix_offsets);
}

/**
 * return the number of disjoint normalized change records.
 *
 * @param changes change set to inspect, or null
 * @return record count, or zero when changes is null
 */
[[nodiscard]] u64 change_set_count(const ChangeSet* changes) {
    if (changes == nullptr) {
        return 0;
    }
    return byte_buffer_length(changes->buffer) / static_cast(u64, sizeof(Change));
}

/**
 * return a read-only pointer to the sorted change record array.
 *
 * @param changes change set to inspect, or null
 * @return pointer to the first record, or null when changes is null or empty
 */
[[nodiscard]] const Change* change_set_items(const ChangeSet* changes) {
    if (changes == nullptr) {
        return nullptr;
    }
    return reinterpret_cast(const Change*, byte_buffer_data(changes->buffer));
}

/**
 * return a read-only pointer to the post-edit start offset for each change record.
 *
 * @param changes change set to inspect, or null
 * @return pointer to the first shifted offset, or null when changes is null or empty
 */
[[nodiscard]] const u64* change_set_new_starts(const ChangeSet* changes) {
    if (changes == nullptr) {
        return nullptr;
    }
    return reinterpret_cast(const u64*, byte_buffer_data(changes->prefix_offsets));
}

/**
 * allocate an independent copy of an existing change set.
 *
 * leaves out_dest set to null on error.
 *
 * @param allocator valid allocator owning the cloned handle and backing buffers
 * @param source non-null change set to copy
 * @param out_dest non-null output receiving the cloned change set handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_clone(
    Allocator allocator,
    const ChangeSet* source,
    ChangeSet** out_dest
) {
    if (out_dest == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_dest = nullptr;
    if (source == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    ChangeSet* dest = nullptr;
    ExecStatus status = change_set_create(allocator, &dest);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(dest->buffer, byte_buffer_slice(source->buffer));
    if (status == STATUS_OK) {
        status =
            byte_buffer_append(dest->prefix_offsets, byte_buffer_slice(source->prefix_offsets));
    }
    if (status != STATUS_OK) {
        change_set_destroy(dest);
        return status;
    }
    *out_dest = dest;
    return STATUS_OK;
}

typedef struct {
    u64 start;
    u64 deleted_len;
    u64 inserted_len;
} ChangeEdit;

/**
 * locate the first change record whose post-edit end reaches or passes edit_start.
 *
 * @param changes non-null change set to search
 * @param edit_start starting offset in current post-edit coordinates
 * @return index in [0, count] of the first candidate overlapping record
 */
[[nodiscard]] static u64 first_candidate_change(const ChangeSet* changes, u64 edit_start) {
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    u64 left = 0;
    u64 right = change_set_count(changes);
    while (left < right) {
        u64 mid = left + (right - left) / 2;
        if (starts[mid] + items[mid].inserted_len < edit_start) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }
    return left;
}

/**
 * locate the last change record whose post-edit start is at or before edit_end.
 *
 * @param changes non-null change set to search
 * @param low index of the first overlapping record
 * @param edit_end inclusive end offset in current post-edit coordinates
 * @return index in [low, count - 1] of the last overlapping record
 */
[[nodiscard]] static u64 last_overlapping_change(const ChangeSet* changes, u64 low, u64 edit_end) {
    const u64* starts = change_set_new_starts(changes);
    u64 high_low = low;
    u64 high_bound = change_set_count(changes);
    while (high_low + 1 < high_bound) {
        u64 mid = high_low + (high_bound - high_low) / 2;
        if (starts[mid] <= edit_end) {
            high_low = mid;
        } else {
            high_bound = mid;
        }
    }
    return high_low;
}

/**
 * insert a new disjoint change record at insert_index and rebuild following prefix offsets.
 *
 * @param changes non-null change set to mutate
 * @param insert_index sorted insertion slot in [0, count]
 * @param edit incoming edit span in current post-edit coordinates
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus insert_disjoint_change(
    ChangeSet* changes,
    u64 insert_index,
    ChangeEdit edit
) {
    u64 count = change_set_count(changes);
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    u64 pre_pos = edit.start;
    if (insert_index > 0) {
        u64 prev = insert_index - 1;
        u64 prev_new_end = starts[prev] + items[prev].inserted_len;
        u64 prev_old_end = items[prev].pos + items[prev].deleted_len;
        assert(edit.start >= prev_new_end);
        pre_pos = prev_old_end + (edit.start - prev_new_end);
    }
    Change added = {
        .pos = pre_pos,
        .deleted_len = edit.deleted_len,
        .inserted_len = edit.inserted_len,
    };
    u64 next_bytes = 0;
    ExecStatus status = checked_byte_size(count + 1, static_cast(u64, sizeof(Change)), &next_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_resize(changes->buffer, next_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    Change* mut = mutable_items(changes);
    if (insert_index < count) {
        core_memmove(
            mut + insert_index + 1, mut + insert_index,
            (count - insert_index) * static_cast(u64, sizeof(Change))
        );
    }
    mut[insert_index] = added;
    return rebuild_prefix_from(changes, insert_index);
}

/**
 * coalesce records [low..high] with edit, removing the span entirely when it cancels out.
 *
 * @param changes non-null change set to mutate
 * @param low index of the first overlapping record
 * @param high index of the last overlapping record
 * @param edit incoming edit span in current post-edit coordinates
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus merge_overlapping_changes(
    ChangeSet* changes,
    u64 low,
    u64 high,
    ChangeEdit edit
) {
    u64 count = change_set_count(changes);
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    u64 edit_end = edit.start + edit.deleted_len;
    u64 low_start = starts[low];
    u64 high_end = starts[high] + items[high].inserted_len;
    u64 orig_before = 0;
    if (edit.start < low_start) {
        orig_before = low_start - edit.start;
    }
    u64 orig_after = 0;
    if (edit_end > high_end) {
        orig_after = edit_end - high_end;
    }
    u64 merged_pos = items[low].pos - orig_before;
    u64 merged_del =
        orig_before + ((items[high].pos + items[high].deleted_len) - items[low].pos) + orig_after;
    u64 span_len = max_u64(high_end, edit_end) - min_u64(low_start, edit.start);
    u64 merged_ins = (span_len - edit.deleted_len) + edit.inserted_len;

    u64 span_count = (high - low) + 1;
    Change* mut = mutable_items(changes);
    if (merged_del == 0 && merged_ins == 0) {
        if (high + 1 < count) {
            core_memmove(
                mut + low, mut + high + 1, (count - (high + 1)) * static_cast(u64, sizeof(Change))
            );
        }
        ExecStatus status = byte_buffer_resize(
            changes->buffer, (count - span_count) * static_cast(u64, sizeof(Change))
        );
        assert(status == STATUS_OK);
        static_cast(void, status);
        return rebuild_prefix_from(changes, low);
    }

    mut[low] = (Change){
        .pos = merged_pos,
        .deleted_len = merged_del,
        .inserted_len = merged_ins,
    };
    if (span_count > 1) {
        if (high + 1 < count) {
            core_memmove(
                mut + low + 1, mut + high + 1,
                (count - (high + 1)) * static_cast(u64, sizeof(Change))
            );
        }
        ExecStatus status = byte_buffer_resize(
            changes->buffer, (count - (span_count - 1)) * static_cast(u64, sizeof(Change))
        );
        assert(status == STATUS_OK);
        static_cast(void, status);
    }
    return rebuild_prefix_from(changes, low);
}

/**
 * compose an edit applied in the current post-edit coordinate space into the change set.
 *
 * merges overlapping or adjacent spans and cancels net no-op edits automatically.
 *
 * @param changes target change set to update
 * @param current_offset start offset of the edit in current coordinates
 * @param deleted_length number of bytes removed starting at current_offset
 * @param inserted_length number of bytes inserted at current_offset
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null changes,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_record_open(
    ChangeSet* changes,
    u64 current_offset,
    u64 deleted_length,
    u64 inserted_length
) {
    if (changes == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (deleted_length == 0 && inserted_length == 0) {
        return STATUS_OK;
    }
    u64 count = change_set_count(changes);
    const u64* starts = change_set_new_starts(changes);
    if (count > 0 && current_offset >= starts[count - 1]) {
        return record_at_tail(changes, current_offset, deleted_length, inserted_length);
    }
    ChangeEdit edit = {
        .start = current_offset,
        .deleted_len = deleted_length,
        .inserted_len = inserted_length,
    };
    u64 edit_end = current_offset + deleted_length;
    u64 left = first_candidate_change(changes, current_offset);
    if (left >= count || starts[left] > edit_end) {
        return insert_disjoint_change(changes, left, edit);
    }
    u64 high = last_overlapping_change(changes, left, edit_end);
    return merge_overlapping_changes(changes, left, high, edit);
}

typedef struct {
    Change* items;
    u64* starts;
    u64 earlier;
    u64 earlier_end;
    const Change* later;
    u64 next;
    u64 later_end;
    u64 earlier_delta;
    u64 later_delta;
    u64 written;
} Composition;

typedef struct {
    u64 low;
    u64 high;
    u64 earlier_net;
    u64 later_net;
} Cluster;

/**
 * grow a cluster by the next earlier or later record that touches it.
 *
 * all spans are compared in the text between the two change sets.
 *
 * @param merge composition cursors advanced past the absorbed record
 * @param cluster touching span and net length changes accumulated so far
 * @return true when a record was absorbed
 */
[[nodiscard]] static bool absorb_record(Composition* merge, Cluster* cluster) {
    if (merge->earlier < merge->earlier_end && merge->starts[merge->earlier] <= cluster->high) {
        Change record = merge->items[merge->earlier];
        u64 end = merge->starts[merge->earlier] + record.inserted_len;
        cluster->high = max_u64(cluster->high, end);
        cluster->earlier_net += record.inserted_len - record.deleted_len;
        merge->earlier += 1U;
        return true;
    }
    if (merge->next < merge->later_end && merge->later[merge->next].pos <= cluster->high) {
        Change record = merge->later[merge->next];
        cluster->high = max_u64(cluster->high, record.pos + record.deleted_len);
        cluster->later_net += record.inserted_len - record.deleted_len;
        merge->next += 1U;
        return true;
    }
    return false;
}

/**
 * merge the next run of touching records into at most one composed record.
 *
 * the output never overtakes the unread earlier records, so both can share storage.
 *
 * @param merge composition cursors with at least one unread record
 */
static void compose_cluster(Composition* merge) {
    bool from_later = merge->earlier == merge->earlier_end;
    if (!from_later && merge->next < merge->later_end) {
        from_later = merge->later[merge->next].pos < merge->starts[merge->earlier];
    }
    Cluster cluster = { 0 };
    if (from_later) {
        cluster.low = merge->later[merge->next].pos;
    } else {
        cluster.low = merge->starts[merge->earlier];
    }
    cluster.high = cluster.low;
    while (absorb_record(merge, &cluster)) {
    }
    u64 span = cluster.high - cluster.low;
    Change composed = {
        .pos = cluster.low - merge->earlier_delta,
        .deleted_len = span - cluster.earlier_net,
        .inserted_len = span + cluster.later_net,
    };
    if (composed.deleted_len != 0 || composed.inserted_len != 0) {
        merge->items[merge->written] = composed;
        merge->starts[merge->written] = cluster.low + merge->later_delta;
        merge->written += 1U;
    }
    merge->earlier_delta += cluster.earlier_net;
    merge->later_delta += cluster.later_net;
}

/**
 * ensure capacity so that recording up to record_count records cannot fail.
 *
 * @param changes non-null change set to grow
 * @param record_count total number of records to make room for
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null changes,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_reserve(ChangeSet* changes, u64 record_count) {
    if (changes == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u64 change_bytes = 0;
    u64 offset_bytes = 0;
    TRY(checked_byte_size(record_count, static_cast(u64, sizeof(Change)), &change_bytes));
    TRY(checked_byte_size(record_count, static_cast(u64, sizeof(u64)), &offset_bytes));
    TRY(byte_buffer_reserve(changes->buffer, change_bytes));
    return byte_buffer_reserve(changes->prefix_offsets, offset_bytes);
}

/**
 * compose a later change set into an earlier one with one linear merge.
 *
 * the later records are positioned in the text the earlier set produces. the result matches
 * recording each later edit in ascending order: touching spans merge and net no-ops vanish.
 * leaves changes untouched on failure, and cannot fail once room for both has been reserved.
 *
 * @param changes non-null earlier change set replaced by the composition
 * @param later non-null later change set, distinct from changes
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_compose(ChangeSet* changes, const ChangeSet* later) {
    if (changes == nullptr || changes == later) {
        return STATUS_ERR_INVALID;
    }
    if (later == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u64 earlier_count = change_set_count(changes);
    u64 later_count = change_set_count(later);
    if (later_count == 0) {
        return STATUS_OK;
    }
    u64 total = earlier_count + later_count;
    TRY(change_set_reserve(changes, total));
    TRY(byte_buffer_resize(changes->buffer, total * static_cast(u64, sizeof(Change))));
    TRY(byte_buffer_resize(changes->prefix_offsets, total * static_cast(u64, sizeof(u64))));

    Composition merge = {
        .items = mutable_items(changes),
        .starts = mutable_offsets(changes),
        .earlier = later_count,
        .earlier_end = total,
        .later = change_set_items(later),
        .later_end = later_count,
    };
    core_memmove(
        merge.items + later_count, merge.items, earlier_count * static_cast(u64, sizeof(Change))
    );
    core_memmove(
        merge.starts + later_count, merge.starts, earlier_count * static_cast(u64, sizeof(u64))
    );
    while (merge.earlier < merge.earlier_end || merge.next < merge.later_end) {
        compose_cluster(&merge);
    }
    TRY(byte_buffer_resize(changes->buffer, merge.written * static_cast(u64, sizeof(Change))));
    return byte_buffer_resize(
        changes->prefix_offsets, merge.written * static_cast(u64, sizeof(u64))
    );
}

/**
 * allocate a change set representing the exact inverse edit transformation.
 *
 * leaves out_inverse set to null on error.
 *
 * @param allocator valid allocator owning the inverted handle and backing buffers
 * @param changes non-null source change set to invert
 * @param out_inverse non-null output receiving the inverted change set handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_invert(
    Allocator allocator,
    const ChangeSet* changes,
    ChangeSet** out_inverse
) {
    if (out_inverse == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_inverse = nullptr;
    if (changes == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    ChangeSet* inverse = nullptr;
    ExecStatus status = change_set_create(allocator, &inverse);
    if (status != STATUS_OK) {
        return status;
    }
    u64 count = change_set_count(changes);
    u64 byte_len = 0;
    status = checked_byte_size(count, static_cast(u64, sizeof(Change)), &byte_len);
    if (status == STATUS_OK) {
        status = byte_buffer_resize(inverse->buffer, byte_len);
    }
    if (status != STATUS_OK) {
        change_set_destroy(inverse);
        return status;
    }
    const Change* source = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    Change* dest = mutable_items(inverse);
    for (u64 index = 0; index < count; index += 1) {
        dest[index] = (Change){
            .pos = starts[index],
            .deleted_len = source[index].inserted_len,
            .inserted_len = source[index].deleted_len,
        };
    }
    status = rebuild_prefix(inverse);
    if (status != STATUS_OK) {
        change_set_destroy(inverse);
        return status;
    }
    *out_inverse = inverse;
    return STATUS_OK;
}

/**
 * map a single pre-edit byte offset into post-edit coordinates.
 *
 * @param changes non-null change set defining the edit mapping
 * @param offset byte offset before the edits
 * @param assoc side bias applied to positions inside a deleted span or at an insertion point
 * @return corresponding byte offset after the edits
 */
[[nodiscard]] u64 change_map_pos(const ChangeSet* changes, u64 offset, PosAssoc assoc) {
    assert(changes != nullptr);
    u64 count = change_set_count(changes);
    if (count == 0) {
        return offset;
    }
    const Change* items = change_set_items(changes);
    if (offset < items[0].pos) {
        return offset;
    }
    u64 low = 0;
    u64 high = count;
    while (low + 1 < high) {
        u64 mid = low + (high - low) / 2;
        if (items[mid].pos <= offset) {
            low = mid;
        } else {
            high = mid;
        }
    }
    MapQuery query = { .index = low, .offset = offset, .assoc = assoc };
    return map_at_index(items, change_set_new_starts(changes), query);
}

/**
 * map a single post-edit byte offset back into pre-edit coordinates.
 *
 * @param changes non-null change set defining the edit mapping
 * @param offset byte offset after the edits
 * @param assoc side bias applied to positions inside an inserted span or at a deletion point
 * @return corresponding byte offset before the edits
 */
[[nodiscard]] u64 change_map_inverse(const ChangeSet* changes, u64 offset, PosAssoc assoc) {
    assert(changes != nullptr);
    u64 count = change_set_count(changes);
    if (count == 0) {
        return offset;
    }
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    if (offset < starts[0]) {
        return offset;
    }
    u64 low = 0;
    u64 high = count;
    while (low + 1 < high) {
        u64 mid = low + (high - low) / 2;
        if (starts[mid] <= offset) {
            low = mid;
        } else {
            high = mid;
        }
    }
    MapQuery query = { .index = low, .offset = offset, .assoc = assoc };
    return map_inverse_at(items, starts, query);
}

/**
 * map a non-decreasing array of pre-edit byte offsets in place.
 *
 * @param changes non-null change set defining the edit mapping
 * @param positions sorted array of byte offsets to update in place
 * @param count number of elements in positions
 * @param assoc side bias applied at edit boundaries
 */
void change_map_positions(const ChangeSet* changes, u64* positions, u64 count, PosAssoc assoc) {
    assert(changes != nullptr);
    assert(positions != nullptr || count == 0);
    u64 change_count = change_set_count(changes);
    if (change_count == 0 || count == 0) {
        return;
    }
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    u64 record_index = 0;
    u64 prev_input = 0;
    static_cast(void, prev_input);
    for (u64 index = 0; index < count; index += 1) {
        u64 value = positions[index];
        if (index > 0) {
            assert(value >= prev_input);
        }
        prev_input = value;
        while (record_index + 1 < change_count && items[record_index + 1].pos <= value) {
            record_index += 1;
        }
        u64 mapped = value;
        if (value >= items[0].pos) {
            MapQuery query = { .index = record_index, .offset = value, .assoc = assoc };
            mapped = map_at_index(items, starts, query);
        }
        assert(mapped == change_map_pos(changes, value, assoc));
        positions[index] = mapped;
    }
}

/**
 * initialize a monotonic stack cursor over a change set.
 *
 * @param cursor non-null cursor state to initialize
 * @param changes non-null change set to scan
 * @param inverse true to map post-edit offsets back to pre-edit coordinates
 */
void change_cursor_init(ChangeCursor* cursor, const ChangeSet* changes, bool inverse) {
    assert(cursor != nullptr);
    assert(changes != nullptr);
    *cursor = (ChangeCursor){
        .changes = changes,
        .index = 0,
        .last_offset = 0,
        .inverse = inverse,
    };
}

/**
 * map a byte offset using a monotonic cursor and advance its cached record index.
 *
 * requires offset to be greater than or equal to the previous offset passed to cursor.
 *
 * @param cursor non-null initialized cursor state
 * @param offset byte offset to map in non-decreasing query order
 * @param assoc side bias applied at edit boundaries
 * @return mapped byte offset
 */
[[nodiscard]] u64 change_cursor_map(ChangeCursor* cursor, u64 offset, PosAssoc assoc) {
    assert(cursor != nullptr);
    assert(offset >= cursor->last_offset);
    cursor->last_offset = offset;
    const ChangeSet* changes = cursor->changes;
    u64 count = change_set_count(changes);
    if (count == 0) {
        return offset;
    }
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    if (cursor->inverse) {
        if (offset < starts[0]) {
            return offset;
        }
        while (cursor->index + 1 < count && starts[cursor->index + 1] <= offset) {
            cursor->index += 1;
        }
        MapQuery query = { .index = cursor->index, .offset = offset, .assoc = assoc };
        return map_inverse_at(items, starts, query);
    }
    if (offset < items[0].pos) {
        return offset;
    }
    while (cursor->index + 1 < count && items[cursor->index + 1].pos <= offset) {
        cursor->index += 1;
    }
    MapQuery query = { .index = cursor->index, .offset = offset, .assoc = assoc };
    return map_at_index(items, starts, query);
}
