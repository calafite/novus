#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/types.h"
#include "term/input.h"
#include "term/layout.h"

#include <stdint.h>

typedef struct Workspace Workspace;

typedef enum : uint8_t {
    HIT_TAB = 0,
    HIT_TAB_CLOSE,
    HIT_STATUS_DIAG,
    HIT_PICKER_ITEM,
    HIT_POPUP_ITEM,
    HIT_PROMPT_ITEM,
} HitKind;

/*
 * A clickable area the last frame drew. The renderer records the rectangle of every interactive
 * element while it draws it, so the mouse resolves a click against the cells that were shown
 * rather than against a second layout computation. index is the buffer id of a tab, the view id
 * of a status row, or the position of a list item among all matches (not among the visible
 * ones). Regions pushed later were drawn later, so they lie on top.
 */
typedef struct {
    ViewRect rect;
    HitKind kind;
    uint32_t index;
} HitRegion;

typedef struct {
    HeapBuf regions;
} HitMap;

void hit_map_init(HitMap* map);
void hit_map_destroy(HitMap* map);
void hit_map_clear(HitMap* map);
[[nodiscard]] ExecStatus hit_map_push(HitMap* map, ViewRect rect, HitKind kind, uint32_t index);

/* The topmost region containing the cell, or nullptr. */
const HitRegion* hit_map_find(const HitMap* map, uint16_t col, uint16_t row);

typedef enum : uint8_t {
    DRAG_NONE = 0,
    DRAG_TEXT,
    DRAG_BORDER,
} DragKind;

constexpr uint64_t MOUSE_DOUBLE_CLICK_NS = 400000000ULL;
constexpr uint32_t MOUSE_WHEEL_ROWS = 3;

/*
 * drag_view and drag_split are ids (zero when unset). anchor is the byte the drag began on;
 * border_vertical says which way a border drag resizes. The last press is remembered with its
 * cell and time so a second press on the same cell within MOUSE_DOUBLE_CLICK_NS counts as a
 * double click. armed_close is the buffer whose dirty tab the last click on its close mark
 * refused to close; clicking that close mark again discards the changes.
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

void mouse_state_init(MouseState* mouse);
void mouse_state_destroy(MouseState* mouse);

/*
 * Applies a mouse event to the workspace. Ignored while `set mouse` is off. A press acts on
 * whatever the last rendered frame drew under the pointer: the picker, a completion popup, the
 * tabline, the file tree, a status row, a split border or the text of a view. Coordinates come
 * from the terminal and are range-checked against the grid here.
 */
[[nodiscard]] ExecStatus mouse_handle(
    Workspace* ws,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame
);
