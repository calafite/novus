/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-10
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/types.h"
#include "term/input.h"
#include "term/layout.h"

#include <stdint.h>

typedef struct Workspace Workspace;

/**
 * identifies the interactive UI element represented by a recorded hit region.
 */
typedef enum : uint8_t {
    HIT_TAB = 0,
    HIT_TAB_CLOSE,
    HIT_STATUS_DIAG,
    HIT_PICKER_ITEM,
    HIT_POPUP_ITEM,
    HIT_PROMPT_ITEM,
} HitKind;

/**
 * describes a clickable rectangle recorded during the last rendered frame.
 * the index holds a buffer identifier for tab items, a view identifier for
 * status diagnostics, or a match index for list overlays. regions appended later
 * sit on top in paint order.
 */
typedef struct {
    ViewRect rect;
    HitKind kind;
    uint32_t index;
} HitRegion;

/**
 * stores the ordered list of clickable regions drawn in the most recent frame.
 */
typedef struct {
    HeapBuf regions;
} HitMap;

/**
 * initializes an empty hit map.
 *
 * @param map hit map to initialize, must not be null.
 */
void hit_map_init(HitMap* map);

/**
 * releases heap storage owned by a hit map.
 *
 * @param map hit map to destroy, must not be null.
 */
void hit_map_destroy(HitMap* map);

/**
 * clears all recorded hit regions without releasing underlying capacity.
 *
 * @param map hit map to reset, must not be null.
 */
void hit_map_clear(HitMap* map);

/**
 * appends a clickable region to the hit map in paint order.
 *
 * @param map hit map to update, must not be null.
 * @param rect screen-space cell rectangle of the interactive element.
 * @param kind interactive element category.
 * @param index element-specific target identifier or list index.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus hit_map_push(HitMap* map, ViewRect rect, HitKind kind, uint32_t index);

/**
 * finds the topmost recorded hit region containing a terminal cell.
 *
 * @param map hit map to query, must not be null.
 * @param col zero-based terminal column.
 * @param row zero-based terminal row.
 * @return topmost matching hit region, or null when no region contains the cell.
 */
[[nodiscard]] const HitRegion* hit_map_find(const HitMap* map, uint16_t col, uint16_t row);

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
    HitMap hits;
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
 */
void mouse_state_init(MouseState* mouse);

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
