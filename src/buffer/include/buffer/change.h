/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

typedef struct ChangeSet ChangeSet;

typedef enum : u8 {
    ASSOC_BEFORE = 0,
    ASSOC_AFTER = 1,
} PosAssoc;

typedef struct {
    u64 pos;
    u64 deleted_len;
    u64 inserted_len;
} Change;

typedef struct {
    const ChangeSet* changes;
    u64 index;
    u64 last_offset;
    bool inverse;
} ChangeCursor;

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
[[nodiscard]] ExecStatus change_set_create(Allocator allocator, ChangeSet** out_changes);

/**
 * release a change set and all backing storage.
 *
 * safely ignores a null handle.
 *
 * @param changes handle to destroy, or null for a no-op
 */
void change_set_destroy(ChangeSet* changes);

/**
 * remove all recorded edits while retaining allocated buffer capacity.
 *
 * safely ignores a null handle.
 *
 * @param changes target change set, or null for a no-op
 */
void change_set_clear(ChangeSet* changes);

/**
 * return the number of disjoint normalized change records.
 *
 * @param changes change set to inspect, or null
 * @return record count, or zero when changes is null
 */
[[nodiscard]] u64 change_set_count(const ChangeSet* changes);

/**
 * return a read-only pointer to the sorted change record array.
 *
 * @param changes change set to inspect, or null
 * @return pointer to the first record, or null when changes is null or empty
 */
[[nodiscard]] const Change* change_set_items(const ChangeSet* changes);

/**
 * return a read-only pointer to the post-edit start offset for each change record.
 *
 * @param changes change set to inspect, or null
 * @return pointer to the first shifted offset, or null when changes is null or empty
 */
[[nodiscard]] const u64* change_set_new_starts(const ChangeSet* changes);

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
);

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
);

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
);

/**
 * map a single pre-edit byte offset into post-edit coordinates.
 *
 * @param changes non-null change set defining the edit mapping
 * @param offset byte offset before the edits
 * @param assoc side bias applied to positions inside a deleted span or at an insertion point
 * @return corresponding byte offset after the edits
 */
[[nodiscard]] u64 change_map_pos(const ChangeSet* changes, u64 offset, PosAssoc assoc);

/**
 * map a single post-edit byte offset back into pre-edit coordinates.
 *
 * @param changes non-null change set defining the edit mapping
 * @param offset byte offset after the edits
 * @param assoc side bias applied to positions inside an inserted span or at a deletion point
 * @return corresponding byte offset before the edits
 */
[[nodiscard]] u64 change_map_pos_inverse(const ChangeSet* changes, u64 offset, PosAssoc assoc);

/**
 * map a non-decreasing array of pre-edit byte offsets in place.
 *
 * @param changes non-null change set defining the edit mapping
 * @param positions sorted array of byte offsets to update in place
 * @param count number of elements in positions
 * @param assoc side bias applied at edit boundaries
 */
void change_map_positions(const ChangeSet* changes, u64* positions, u64 count, PosAssoc assoc);

/**
 * initialize a monotonic stack cursor over a change set.
 *
 * @param cursor non-null cursor state to initialize
 * @param changes non-null change set to scan
 * @param inverse true to map post-edit offsets back to pre-edit coordinates
 */
void change_cursor_init(ChangeCursor* cursor, const ChangeSet* changes, bool inverse);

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
[[nodiscard]] u64 change_cursor_map(ChangeCursor* cursor, u64 offset, PosAssoc assoc);
