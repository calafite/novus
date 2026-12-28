/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-28
 */
#include "state_table.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 SLOTS_MIN_CAP = 16;
static constexpr u32 FNV_OFFSET = 2166136261U;
static constexpr u32 FNV_PRIME = 16777619U;

typedef struct {
    u32 offset;
    u32 length;
    u32 hash;
} StateEntry;

struct StateTable {
    Allocator allocator;
    ByteBuffer* entries;
    ByteBuffer* bytes;
    ByteBuffer* slots;
};

/**
 * compute the 32-bit FNV-1a hash of a serialized state record.
 *
 * @param record serialized state bytes
 * @return 32-bit hash value
 */
[[nodiscard]] static u32 hash_record(ByteSlice record) {
    u32 hash = FNV_OFFSET;
    for (u64 index = 0; index < record.len; index += 1U) {
        hash = (hash ^ record.ptr[index]) * FNV_PRIME;
    }
    return hash;
}

/**
 * return a read-only pointer to the table entry array.
 *
 * @param table non-null state table handle
 * @return typed entry array pointer, or null when empty
 */
[[nodiscard]] static const StateEntry* entries_of(const StateTable* table) {
    return reinterpret_cast(const StateEntry*, byte_buffer_data(table->entries));
}

/**
 * return a mutable pointer to the open-addressing hash slot array.
 *
 * @param table non-null state table handle
 * @return mutable slot array pointer, or null when unallocated
 */
[[nodiscard]] static u32* slots_of(StateTable* table) {
    return reinterpret_cast(u32*, byte_buffer_mutable_data(table->slots));
}

/**
 * return the current number of hash slots in table.
 *
 * @param table non-null state table handle
 * @return hash slot capacity
 */
[[nodiscard]] static u32 slot_capacity(const StateTable* table) {
    return narrow_u32(byte_buffer_length(table->slots) / static_cast(u64, sizeof(u32)));
}

/**
 * return the serialized byte slice referenced by entry.
 *
 * @param table non-null state table handle
 * @param entry entry describing an offset and length inside table->bytes
 * @return slice viewing the entry bytes
 */
[[nodiscard]] static ByteSlice entry_bytes(const StateTable* table, const StateEntry* entry) {
    return slice_from_parts(byte_buffer_data(table->bytes) + entry->offset, entry->length);
}

/**
 * locate an existing interned handle matching record and hash.
 *
 * @param table non-null state table handle
 * @param record serialized state bytes to match
 * @param hash precomputed FNV-1a hash of record
 * @return matching handle starting at one, or zero when absent
 */
[[nodiscard]] static u32 find_handle(const StateTable* table, ByteSlice record, u32 hash) {
    u32 capacity = slot_capacity(table);
    if (capacity == 0) {
        return 0;
    }
    const u32* slots = reinterpret_cast(const u32*, byte_buffer_data(table->slots));
    u32 mask = capacity - 1U;
    for (u32 slot_idx = hash & mask;; slot_idx = (slot_idx + 1U) & mask) {
        u32 handle = slots[slot_idx];
        if (handle == 0) {
            return 0;
        }
        const StateEntry* entry = &entries_of(table)[handle - 1U];
        if (entry->hash == hash && slice_eq(entry_bytes(table, entry), record)) {
            return handle;
        }
    }
}

/**
 * insert handle into the open-addressing hash table assuming free capacity.
 *
 * @param table non-null state table handle
 * @param handle nonzero handle to insert
 * @param hash precomputed FNV-1a hash for handle
 */
static void slots_insert(StateTable* table, u32 handle, u32 hash) {
    u32* slots = slots_of(table);
    u32 mask = slot_capacity(table) - 1U;
    u32 slot_idx = hash & mask;
    while (slots[slot_idx] != 0) {
        slot_idx = (slot_idx + 1U) & mask;
    }
    slots[slot_idx] = handle;
}

/**
 * double hash slot capacity and reindex all existing state entries.
 *
 * @param table non-null state table handle
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus slots_grow(StateTable* table) {
    u32 capacity = slot_capacity(table);
    u32 next_cap = SLOTS_MIN_CAP;
    if (capacity != 0) {
        next_cap = capacity * 2U;
    }
    u64 next_bytes = static_cast(u64, next_cap) * static_cast(u64, sizeof(u32));
    TRY(byte_buffer_reserve(table->slots, next_bytes));
    byte_buffer_clear(table->slots);
    TRY(byte_buffer_resize(table->slots, next_bytes));
    u32 count = state_table_count(table);
    for (u32 index = 0; index < count; index += 1U) {
        slots_insert(table, index + 1U, entries_of(table)[index].hash);
    }
    return STATUS_OK;
}

/**
 * allocate an empty opaque state table backed by allocator.
 *
 * @param allocator valid allocator owning the handle and backing storage
 * @param out_table non-null output receiving the created state table handle
 * @return execution status; STATUS_OK on success, or an allocation or argument error
 */
[[nodiscard]] ExecStatus syntax_state_table_create(Allocator allocator, StateTable** out_table) {
    if (out_table == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_table = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    StateTable* table = nullptr;
    TRY(allocator_new(allocator, StateTable, &table));
    table->allocator = allocator;
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &table->entries));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &table->bytes));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &table->slots));
    *out_table = table;
    return STATUS_OK;

cleanup:
    syntax_state_table_destroy(table);
    return status;
}

/**
 * release a state table and all backing buffers.
 *
 * @param table state table handle to destroy, or null for a no-op
 */
void syntax_state_table_destroy(StateTable* table) {
    if (table == nullptr) {
        return;
    }
    Allocator allocator = table->allocator;
    byte_buffer_destroy(table->entries);
    byte_buffer_destroy(table->bytes);
    byte_buffer_destroy(table->slots);
    allocator_delete(allocator, StateTable, table);
}

/**
 * discard all interned line states while retaining backing storage capacity.
 *
 * @param table state table handle to reset, or null for a no-op
 */
void syntax_state_table_reset(StateTable* table) {
    if (table == nullptr) {
        return;
    }
    state_table_clear(table);
}

/**
 * clear all interned records and hash slots while retaining allocated capacity.
 *
 * @param table non-null state table handle
 */
void state_table_clear(StateTable* table) {
    assert(table != nullptr);
    byte_buffer_clear(table->entries);
    byte_buffer_clear(table->bytes);
    byte_buffer_clear(table->slots);
}

/**
 * return the number of non-empty interned state records in table.
 *
 * @param table non-null state table handle
 * @return count of interned records excluding handle zero
 */
[[nodiscard]] u32 state_table_count(const StateTable* table) {
    assert(table != nullptr);
    return narrow_u32(byte_buffer_length(table->entries) / static_cast(u64, sizeof(StateEntry)));
}

/**
 * intern record into table and return its stable LineState handle.
 *
 * @param table non-null state table handle
 * @param record serialized lexer state bytes
 * @param out non-null output receiving the interned handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on limit, or STATUS_ERR_OOM
 * on growth failure
 */
[[nodiscard]] ExecStatus state_table_intern(StateTable* table, ByteSlice record, LineState* out) {
    assert(table != nullptr);
    assert(out != nullptr);
    *out = LINE_STATE_DEFAULT;
    if (record.len == 0) {
        return STATUS_OK;
    }
    if (record.len > STATE_RECORD_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 hash = hash_record(record);
    u32 found = find_handle(table, record, hash);
    if (found != 0) {
        *out = (LineState){ .raw = found };
        return STATUS_OK;
    }
    u32 count = state_table_count(table);
    if (count >= STATE_TABLE_MAX_RECORDS) {
        return STATUS_ERR_OVERFLOW;
    }
    if (static_cast(u64, count + 1U) * 2U > slot_capacity(table)) {
        TRY(slots_grow(table));
    }
    StateEntry entry = {
        .offset = narrow_u32(byte_buffer_length(table->bytes)),
        .length = narrow_u32(record.len),
        .hash = hash,
    };
    TRY(byte_buffer_append(table->bytes, record));
    ByteSlice entry_slice =
        slice_from_parts(reinterpret_cast(const u8*, &entry), static_cast(u64, sizeof(entry)));
    ExecStatus status = byte_buffer_append(table->entries, entry_slice);
    if (status != STATUS_OK) {
        static_cast(void, byte_buffer_resize(table->bytes, entry.offset));
        return status;
    }
    slots_insert(table, count + 1U, hash);
    *out = (LineState){ .raw = count + 1U };
    return STATUS_OK;
}

/**
 * retrieve the byte record associated with state.
 *
 * @param table non-null state table handle
 * @param state previously interned handle, or LINE_STATE_DEFAULT
 * @return slice viewing the interned bytes, or an empty slice for handle zero
 */
[[nodiscard]] ByteSlice state_table_get(const StateTable* table, LineState state) {
    assert(table != nullptr);
    if (state.raw == 0) {
        return slice_empty();
    }
    assert(state.raw <= state_table_count(table));
    return entry_bytes(table, &entries_of(table)[state.raw - 1U]);
}
