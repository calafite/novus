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
} Theme;

Theme theme_default(void);
