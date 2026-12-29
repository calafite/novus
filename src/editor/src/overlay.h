/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/types.h"
#include "term/grid.h"
#include "term/input.h"

typedef struct Workspace Workspace;
typedef struct OverlayStack OverlayStack;

/**
 * built-in overlay priorities governing event dispatch (high to low) and
 * render painting order (low to high).
 */
constexpr i32 OVERLAY_PRIO_SIGNATURE = 10;
constexpr i32 OVERLAY_PRIO_COMPLETION = 20;
constexpr i32 OVERLAY_PRIO_HOVER = 30;
constexpr i32 OVERLAY_PRIO_GITHUNK = 35;
constexpr i32 OVERLAY_PRIO_WHICH_KEY = 40;
constexpr i32 OVERLAY_PRIO_PROMPT = 90;
constexpr i32 OVERLAY_PRIO_PICKER = 100;

/**
 * virtual table describing one overlay layer registered with an OverlayStack.
 *
 * name is borrowed and must remain valid for the lifetime of the stack.
 */
typedef struct {
    const char* name;
    bool (*is_active)(const void* context);
    ExecStatus (*handle_event)(
        void* context,
        const InputEvent* event,
        Arena* frame,
        bool* out_consumed
    );
    ExecStatus (*render)(void* context, CellGrid* grid, Arena* frame);
    void (*dismiss)(void* context);
} OverlayVtable;

/**
 * overlay registration entry pairing an opaque context, vtable, and priority.
 *
 * higher priority receives input events first and paints last on top.
 */
typedef struct {
    void* context;
    const OverlayVtable* vtable;
    i32 priority;
} OverlayEntry;

/**
 * read-only snapshot of a registered overlay entry for introspection.
 */
typedef struct {
    const char* name;
    i32 priority;
    bool active;
} OverlayInfo;

/**
 * allocate and initialize an empty overlay stack.
 *
 * leaves out_stack unchanged on failure.
 *
 * @param allocator allocator used for stack and entry storage.
 * @param out_stack non-null output receiving the created stack handle.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus overlay_stack_create(Allocator allocator, OverlayStack** out_stack);

/**
 * release all storage owned by an overlay stack.
 *
 * safely ignores null pointers.
 *
 * @param stack stack handle to tear down, or null for a no-op.
 */
void overlay_stack_destroy(OverlayStack* stack);

/**
 * register an overlay entry in ascending priority order.
 *
 * ties preserve registration order so later entries sit on top. rejects null
 * stack, vtable, name, or is_active callback with STATUS_ERR_INVALID.
 *
 * @param stack non-null overlay stack handle.
 * @param entry overlay context, vtable, and priority descriptor.
 * @return success status STATUS_OK, or an invalid, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus overlay_stack_register(OverlayStack* stack, OverlayEntry entry);

/**
 * dispatch an input event across active overlays from highest to lowest priority.
 *
 * stops on the first error or when an overlay sets out_consumed to true.
 *
 * @param stack overlay stack handle, or null for a no-op.
 * @param event input event to route.
 * @param frame per-frame scratch arena passed to overlay handlers.
 * @param out_consumed non-null output set to true when an overlay consumed event.
 * @return success status STATUS_OK, or the first handler or invalid-input error.
 */
[[nodiscard]] ExecStatus overlay_stack_dispatch(
    OverlayStack* stack,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
);

/**
 * render active overlays into grid from lowest to highest priority so higher
 * priority overlays paint last on top.
 *
 * @param stack overlay stack handle, or null for a no-op.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena passed to overlay renderers.
 * @return success status STATUS_OK, or the first renderer or invalid-input error.
 */
[[nodiscard]] ExecStatus overlay_stack_render(OverlayStack* stack, CellGrid* grid, Arena* frame);

/**
 * dismiss the highest-priority active overlay that provides a dismiss callback.
 *
 * @param stack overlay stack handle, or null for a no-op.
 * @return true when an overlay was dismissed, false otherwise.
 */
bool overlay_stack_dismiss_top(OverlayStack* stack);

/**
 * return the number of overlay entries registered on the stack.
 *
 * @param stack overlay stack handle, or null.
 * @return registered overlay count, or zero when stack is null.
 */
[[nodiscard]] u32 overlay_stack_count(const OverlayStack* stack);

/**
 * return an introspection snapshot for the registered overlay at index in
 * ascending priority order.
 *
 * @param stack overlay stack handle, or null.
 * @param index zero-based index below overlay_stack_count(stack).
 * @return snapshot with null name when stack is null or index is out of range.
 */
[[nodiscard]] OverlayInfo overlay_stack_info_at(const OverlayStack* stack, u32 index);

/**
 * register all built-in editor overlays on workspace's overlay stack.
 *
 * @param workspace non-null workspace with initialized overlay stack.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus overlay_register_ws(Workspace* workspace);
