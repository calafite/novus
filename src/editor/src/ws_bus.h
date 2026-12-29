/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "workspace.h"

/**
 * typed lifecycle events broadcast by the workspace event bus.
 */
typedef enum : u8 {
    WS_EVT_BUF_OPENED = 0,
    WS_EVT_BUF_RELOADED,
    WS_EVT_BUF_SAVED,
    WS_EVT_BUF_CLOSED,
    WS_EVT_FOCUS_CHANGED,
    WS_EVT_THEME_CHANGED,
    WS_EVT_OPTIONS_CHANGED,
    WS_EVT_DIRTY_CHANGED,
    WS_EVT_CURSOR_MOVED,
} WsEventKind;

/**
 * immutable event payload borrowed for the duration of dispatch.
 */
typedef struct {
    WsEventKind kind;
    BufferId buffer;
    ViewId view;
    ByteSlice path;
} WsEvent;

/**
 * subscriber record registered with the workspace event bus.
 *
 * name is borrowed and must remain valid until unsubscribed or destroyed.
 */
typedef struct {
    void* context;
    void (*on_event)(void* context, const WsEvent* event);
    const char* name;
} WsObserver;

/**
 * allocate and initialize an empty workspace event bus.
 *
 * leaves out_bus unchanged on failure.
 *
 * @param allocator allocator used for bus and subscriber storage.
 * @param out_bus non-null output receiving the created bus handle.
 * @return success status STATUS_OK, or an allocation or invalid-input error.
 */
[[nodiscard]] ExecStatus ws_bus_create(Allocator allocator, WsBus** out_bus);

/**
 * release all storage owned by a workspace event bus.
 *
 * safely ignores null pointers.
 *
 * @param bus bus handle to tear down, or null for a no-op.
 */
void ws_bus_destroy(WsBus* bus);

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
[[nodiscard]] ExecStatus ws_bus_subscribe(WsBus* bus, WsObserver observer, u32* out_id);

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
void ws_bus_unsubscribe(WsBus* bus, u32 id);

/**
 * broadcast an event synchronously to every currently live observer in order.
 *
 * tolerates reentrant subscribe, unsubscribe, and nested emit calls without
 * dangling pointers or skipped callbacks.
 *
 * @param bus bus handle, or null for a no-op.
 * @param event event payload, or null for a no-op.
 */
void ws_bus_emit(WsBus* bus, const WsEvent* event);

/**
 * return the number of currently live subscribers.
 *
 * @param bus bus handle, or null.
 * @return live subscriber count, or zero when bus is null.
 */
[[nodiscard]] u32 ws_bus_count(const WsBus* bus);

/**
 * return the borrowed name of the live subscriber at index.
 *
 * @param bus bus handle, or null.
 * @param index zero-based index below ws_bus_count(bus).
 * @return borrowed subscriber name, empty string when unnamed, or null if out of range.
 */
[[nodiscard]] const char* ws_bus_name_at(const WsBus* bus, u32 index);
