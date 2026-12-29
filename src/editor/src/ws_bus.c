/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "ws_bus.h"

#include "core/allocator.h"
#include "core/types.h"

#include <limits.h>

static constexpr u32 WS_BUS_INIT_CAP = 8U;

typedef struct {
    WsObserver observer;
    u32 id;
    bool active;
} WsSubEntry;

struct WsBus {
    Allocator allocator;
    WsSubEntry* entries;
    u32 count;
    u32 cap;
    u32 live_count;
    u32 next_id;
    u32 depth;
    bool dirty;
};

/**
 * find the array index holding subscription id, or UINT32_MAX when absent.
 *
 * @param bus non-null bus handle.
 * @param id nonzero subscription identifier to locate.
 * @return slot index when active, or UINT32_MAX if not found.
 */
[[nodiscard]] static u32 find_active(const WsBus* bus, u32 id) {
    for (u32 idx = 0; idx < bus->count; idx += 1U) {
        if (bus->entries[idx].active && bus->entries[idx].id == id) {
            return idx;
        }
    }
    return UINT32_MAX;
}

/**
 * compact inactive tombstoned slots while preserving subscriber order.
 *
 * caller must ensure dispatch depth is zero so no active emit loop holds indices.
 *
 * @param bus non-null bus handle.
 */
static void compact_entries(WsBus* bus) {
    u32 write = 0;
    for (u32 read = 0; read < bus->count; read += 1U) {
        if (!bus->entries[read].active) {
            continue;
        }
        if (write != read) {
            bus->entries[write] = bus->entries[read];
        }
        write += 1U;
    }
    bus->count = write;
    bus->dirty = false;
}

/**
 * reserve the next unique nonzero subscription identifier.
 *
 * @param bus non-null bus handle.
 * @param out_id non-null destination for the assigned identifier.
 * @return success status STATUS_OK, or STATUS_ERR_OVERFLOW if the id space is full.
 */
[[nodiscard]] static ExecStatus alloc_sub_id(WsBus* bus, u32* out_id) {
    if (bus->live_count == UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 candidate = bus->next_id;
    for (;;) {
        if (candidate == 0U) {
            candidate = 1U;
        }
        if (find_active(bus, candidate) == UINT32_MAX) {
            bus->next_id = candidate + 1U;
            *out_id = candidate;
            return STATUS_OK;
        }
        candidate += 1U;
    }
}

/**
 * grow the subscriber backing array so at least one more slot is available.
 *
 * @param bus non-null bus handle.
 * @return success status STATUS_OK, or an overflow or out-of-memory error.
 */
[[nodiscard]] static ExecStatus grow_entries(WsBus* bus) {
    if (bus->count < bus->cap) {
        return STATUS_OK;
    }
    u32 next_cap = WS_BUS_INIT_CAP;
    if (bus->cap > 0U) {
        if (bus->cap > UINT32_MAX / 2U) {
            return STATUS_ERR_OVERFLOW;
        }
        next_cap = bus->cap * 2U;
    }
    u64 elem_size = static_cast(u64, sizeof(WsSubEntry));
    u64 old_bytes = static_cast(u64, bus->cap) * elem_size;
    u64 new_bytes = static_cast(u64, next_cap) * elem_size;
    ReallocSpec spec = {
        .memory = bus->entries,
        .old_size = old_bytes,
        .new_size = new_bytes,
        .alignment = static_cast(u64, alignof(WsSubEntry)),
    };
    void* resized = nullptr;
    TRY(allocator_realloc(bus->allocator, spec, &resized));
    bus->entries = static_cast(WsSubEntry*, resized);
    bus->cap = next_cap;
    return STATUS_OK;
}

/**
 * allocate and initialize an empty workspace event bus.
 *
 * leaves out_bus unchanged on failure.
 *
 * @param allocator allocator used for bus and subscriber storage.
 * @param out_bus non-null output receiving the created bus handle.
 * @return success status STATUS_OK, or an allocation or invalid-input error.
 */
[[nodiscard]] ExecStatus ws_bus_create(Allocator allocator, WsBus** out_bus) {
    if (out_bus == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    WsBus* bus = nullptr;
    TRY(allocator_new(allocator, WsBus, &bus));
    bus->allocator = allocator;
    bus->next_id = 1U;
    *out_bus = bus;
    return STATUS_OK;
}

/**
 * release all storage owned by a workspace event bus.
 *
 * safely ignores null pointers.
 *
 * @param bus bus handle to tear down, or null for a no-op.
 */
void ws_bus_destroy(WsBus* bus) {
    if (bus == nullptr) {
        return;
    }
    Allocator allocator = bus->allocator;
    u64 cap_bytes = static_cast(u64, bus->cap) * static_cast(u64, sizeof(WsSubEntry));
    allocator_free(allocator, bus->entries, cap_bytes);
    allocator_delete(allocator, WsBus, bus);
}

/**
 * register an observer and return its unique nonzero subscription identifier.
 *
 * observers added during dispatch do not receive the in-flight event.
 *
 * @param bus non-null bus handle.
 * @param observer callback record with non-null on_event function.
 * @param out_id non-null output receiving the assigned subscription id.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus ws_bus_subscribe(WsBus* bus, WsObserver observer, u32* out_id) {
    if (bus == nullptr || out_id == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (observer.on_event == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 id = 0U;
    TRY(alloc_sub_id(bus, &id));
    TRY(grow_entries(bus));
    bus->entries[bus->count] = (WsSubEntry){
        .observer = observer,
        .id = id,
        .active = true,
    };
    bus->count += 1U;
    bus->live_count += 1U;
    *out_id = id;
    return STATUS_OK;
}

/**
 * remove a subscription by identifier.
 *
 * safe to call during dispatch for either the running observer or a sibling;
 * tombstoned slots are compacted once the outermost emit returns. unknown or
 * zero identifiers are ignored.
 *
 * @param bus bus handle, or null for a no-op.
 * @param id subscription identifier returned by ws_bus_subscribe.
 */
void ws_bus_unsubscribe(WsBus* bus, u32 id) {
    if (bus == nullptr || id == 0U) {
        return;
    }
    u32 idx = find_active(bus, id);
    if (idx == UINT32_MAX) {
        return;
    }
    bus->entries[idx].active = false;
    bus->entries[idx].observer = (WsObserver){ 0 };
    bus->live_count -= 1U;
    bus->dirty = true;
    if (bus->depth == 0U) {
        compact_entries(bus);
    }
}

/**
 * broadcast an event synchronously to every currently live observer in order.
 *
 * tolerates reentrant subscribe, unsubscribe, and nested emit calls without
 * dangling pointers or skipped callbacks.
 *
 * @param bus bus handle, or null for a no-op.
 * @param event event payload, or null for a no-op.
 */
void ws_bus_emit(WsBus* bus, const WsEvent* event) {
    if (bus == nullptr || event == nullptr) {
        return;
    }
    u32 limit = bus->count;
    bus->depth += 1U;
    for (u32 idx = 0; idx < limit; idx += 1U) {
        if (!bus->entries[idx].active) {
            continue;
        }
        WsObserver observer = bus->entries[idx].observer;
        observer.on_event(observer.context, event);
    }
    bus->depth -= 1U;
    if (bus->depth == 0U && bus->dirty) {
        compact_entries(bus);
    }
}

/**
 * return the number of currently live subscribers.
 *
 * @param bus bus handle, or null.
 * @return live subscriber count, or zero when bus is null.
 */
[[nodiscard]] u32 ws_bus_count(const WsBus* bus) {
    if (bus == nullptr) {
        return 0U;
    }
    return bus->live_count;
}

/**
 * return the borrowed name of the live subscriber at index.
 *
 * @param bus bus handle, or null.
 * @param index zero-based index below ws_bus_count(bus).
 * @return borrowed subscriber name, empty string when unnamed, or null if out of range.
 */
[[nodiscard]] const char* ws_bus_name_at(const WsBus* bus, u32 index) {
    if (bus == nullptr || index >= bus->live_count) {
        return nullptr;
    }
    u32 seen = 0U;
    for (u32 idx = 0; idx < bus->count; idx += 1U) {
        if (!bus->entries[idx].active) {
            continue;
        }
        if (seen == index) {
            const char* name = bus->entries[idx].observer.name;
            if (name == nullptr) {
                return "";
            }
            return name;
        }
        seen += 1U;
    }
    return nullptr;
}
