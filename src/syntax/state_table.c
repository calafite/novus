#include "syntax/state_table.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t SLOTS_MIN_CAP = 16;
constexpr uint32_t FNV_OFFSET = 2166136261U;
constexpr uint32_t FNV_PRIME = 16777619U;

static uint32_t hash_record(ByteSlice record) {
    uint32_t hash = FNV_OFFSET;
    for (uint64_t i = 0; i < record.len; i += 1U) {
        hash = (hash ^ record.ptr[i]) * FNV_PRIME;
    }
    return hash;
}

static const StateEntry* entries_of(const StateTable* table) {
    return (const StateEntry*)table->entries.data;
}

static uint32_t* slots_of(StateTable* table) {
    return (uint32_t*)table->slots.data;
}

static uint32_t slot_cap(const StateTable* table) {
    return u32_from_u64(table->slots.len / (uint64_t)sizeof(uint32_t));
}

static ByteSlice entry_bytes(const StateTable* table, const StateEntry* entry) {
    return slice_from_parts(table->bytes.data + entry->off, entry->len);
}

void state_table_init(StateTable* table) {
    assert(table != nullptr);
    heap_buf_init(&table->entries);
    heap_buf_init(&table->bytes);
    heap_buf_init(&table->slots);
}

void state_table_destroy(StateTable* table) {
    assert(table != nullptr);
    heap_buf_destroy(&table->entries);
    heap_buf_destroy(&table->bytes);
    heap_buf_destroy(&table->slots);
}

void state_table_clear(StateTable* table) {
    assert(table != nullptr);
    table->entries.len = 0;
    table->bytes.len = 0;
    table->slots.len = 0;
}

uint32_t state_table_count(const StateTable* table) {
    assert(table != nullptr);
    return u32_from_u64(table->entries.len / (uint64_t)sizeof(StateEntry));
}

static uint32_t find_handle(const StateTable* table, ByteSlice record, uint32_t hash) {
    uint32_t cap = slot_cap(table);
    if (cap == 0) {
        return 0;
    }
    const uint32_t* slots = (const uint32_t*)table->slots.data;
    uint32_t mask = cap - 1U;
    for (uint32_t idx = hash & mask;; idx = (idx + 1U) & mask) {
        uint32_t handle = slots[idx];
        if (handle == 0) {
            return 0;
        }
        const StateEntry* entry = &entries_of(table)[handle - 1U];
        if (entry->hash == hash && slice_eq(entry_bytes(table, entry), record)) {
            return handle;
        }
    }
}

static void slots_insert(StateTable* table, uint32_t handle, uint32_t hash) {
    uint32_t* slots = slots_of(table);
    uint32_t mask = slot_cap(table) - 1U;
    uint32_t idx = hash & mask;
    while (slots[idx] != 0) {
        idx = (idx + 1U) & mask;
    }
    slots[idx] = handle;
}

static ExecStatus slots_grow(StateTable* table) {
    uint32_t cap = slot_cap(table);
    uint32_t next_cap = cap == 0 ? SLOTS_MIN_CAP : cap * 2U;
    uint64_t next_bytes = (uint64_t)next_cap * sizeof(uint32_t);
    ExecStatus st = heap_buf_reserve(&table->slots, next_bytes);
    if (st != STATUS_OK) {
        return st;
    }
    table->slots.len = 0;
    st = heap_buf_resize(&table->slots, next_bytes);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t count = state_table_count(table);
    for (uint32_t i = 0; i < count; i += 1U) {
        slots_insert(table, i + 1U, entries_of(table)[i].hash);
    }
    return STATUS_OK;
}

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
    uint32_t hash = hash_record(record);
    uint32_t found = find_handle(table, record, hash);
    if (found != 0) {
        *out = (LineState){ .raw = found };
        return STATUS_OK;
    }
    uint32_t count = state_table_count(table);
    if (count >= STATE_TABLE_MAX_RECORDS) {
        return STATUS_ERR_OVERFLOW;
    }
    if ((uint64_t)(count + 1U) * 2U > slot_cap(table)) {
        ExecStatus st = slots_grow(table);
        if (st != STATUS_OK) {
            return st;
        }
    }
    StateEntry entry = {
        .off = u32_from_u64(table->bytes.len),
        .len = u32_from_u64(record.len),
        .hash = hash,
    };
    ExecStatus st = heap_buf_append(&table->bytes, record.ptr, record.len);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(&table->entries, &entry, sizeof(entry));
    if (st != STATUS_OK) {
        table->bytes.len = entry.off;
        return st;
    }
    slots_insert(table, count + 1U, hash);
    *out = (LineState){ .raw = count + 1U };
    return STATUS_OK;
}

ByteSlice state_table_get(const StateTable* table, LineState state) {
    assert(table != nullptr);
    if (state.raw == 0) {
        return slice_empty();
    }
    assert(state.raw <= state_table_count(table));
    return entry_bytes(table, &entries_of(table)[state.raw - 1U]);
}
