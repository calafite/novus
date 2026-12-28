/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/types.h"
#include "term/input.h"
#include "ui/hit_map.h"

typedef struct Workspace Workspace;

/**
 * tracks which drag interaction is currently active across mouse move events.
 */
typedef enum : u8 {
    DRAG_NONE = 0,
    DRAG_TEXT,
    DRAG_BORDER,
} DragKind;

constexpr u64 MOUSE_DOUBLE_CLICK_NS = 400000000ULL;
constexpr u32 MOUSE_WHEEL_ROWS = 3;

/**
 * tracks per-frame hit regions, active drag state, double-click timing, and
 * dirty-tab close confirmation across mouse events.
 */
typedef struct {
    HitMap* hits;
    DragKind drag;
    u32 drag_view;
    u32 drag_split;
    u64 anchor;
    u64 last_press_ns;
    u16 last_col;
    u16 last_row;
    u8 clicks;
    u32 armed_close;
    bool border_vertical;
} MouseState;

/**
 * initializes mouse interaction state and its underlying hit map.
 *
 * @param mouse mouse state to initialize, must not be null.
 * @param allocator allocator used for the hit map.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus mouse_state_init(MouseState* mouse, Allocator allocator);

/**
 * releases resources owned by mouse interaction state.
 *
 * @param mouse mouse state to destroy, must not be null.
 */
void mouse_state_destroy(MouseState* mouse);

/**
 * applies a decoded terminal mouse event to the workspace when mouse support is
 * enabled and the coordinates lie within the terminal grid.
 *
 * @param workspace active workspace, must not be null.
 * @param event mouse input event to process, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds for double-click detection.
 * @param frame per-frame scratch arena for cursor cell calculations, must not be null.
 * @return success when ignored or handled, or an editor state update error.
 */
[[nodiscard]] ExecStatus mouse_handle(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
);
