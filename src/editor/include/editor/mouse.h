/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "term/input.h"
#include "ui/hit_map.h"

#include <stdint.h>

typedef struct Workspace Workspace;

/**
 * tracks which drag interaction is currently active across mouse move events.
 */
typedef enum : uint8_t {
    DRAG_NONE = 0,
    DRAG_TEXT,
    DRAG_BORDER,
} DragKind;

constexpr uint64_t MOUSE_DOUBLE_CLICK_NS = 400000000ULL;
constexpr uint32_t MOUSE_WHEEL_ROWS = 3;

/**
 * tracks per-frame hit regions, active drag state, double-click timing, and
 * dirty-tab close confirmation across mouse events.
 */
typedef struct {
    HitMap* hits;
    DragKind drag;
    uint32_t drag_view;
    uint32_t drag_split;
    uint64_t anchor;
    uint64_t last_press_ns;
    uint16_t last_col;
    uint16_t last_row;
    uint8_t clicks;
    uint32_t armed_close;
    bool border_vertical;
} MouseState;

/**
 * initializes mouse interaction state and its underlying hit map.
 *
 * @param mouse mouse state to initialize, must not be null.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus mouse_state_init(MouseState* mouse);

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
    uint64_t now_ns,
    Arena* frame
);
