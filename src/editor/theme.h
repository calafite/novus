#pragma once

#include "term/grid.h"

#include <stdint.h>

typedef struct {
    CellColor selection_fg;
    CellColor selection_bg;
    CellColor secondary_selection_fg;
    CellColor secondary_selection_bg;
    CellColor cursor_fg;
    CellColor cursor_bg;
    CellColor secondary_cursor_fg;
    CellColor secondary_cursor_bg;
    CellColor status_focused_fg;
    CellColor status_focused_bg;
    CellColor status_unfocused_fg;
    CellColor status_unfocused_bg;
    CellColor border_fg;
    CellColor border_bg;
    uint8_t status_focused_attrs;
    uint8_t status_unfocused_attrs;
} Theme;

Theme theme_default(void);
