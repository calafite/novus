#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/width.h"

#include <stdint.h>

constexpr uint32_t VIEWER_MESSAGE_CAP = 160;

typedef struct {
    Buffer buf;
    LayoutCache cache;
    LayoutConfig cfg;
    ScrollAnchor anchor;
    HeapBuf undo_steps;
    uint64_t cursor;
    uint64_t want_col;
    uint16_t rows;
    uint16_t cols;
    uint16_t message_len;
    bool want_col_valid;
    bool quit_armed;
    bool save_armed;
    bool quit_requested;
    uint8_t message[VIEWER_MESSAGE_CAP];
} Viewer;

[[nodiscard]] ExecStatus viewer_open(
    Viewer* v,
    Arena* scratch,
    ByteSlice path,
    uint16_t rows,
    uint16_t cols
);
void viewer_destroy(Viewer* v);
void viewer_resize(Viewer* v, uint16_t rows, uint16_t cols);
void viewer_set_width_mode(Viewer* v, WidthMode mode);
void viewer_toggle_wrap(Viewer* v);
[[nodiscard]] ExecStatus viewer_handle_event(Viewer* v, const InputEvent* ev, Arena* frame);
[[nodiscard]] ExecStatus viewer_render(
    Viewer* v,
    CellGrid* grid,
    RenderCursor* out_cursor
);
