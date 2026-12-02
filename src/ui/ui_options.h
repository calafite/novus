#pragma once

#include "core/slice.h"

#include <stdint.h>

typedef enum : uint8_t {
    TABLINE_ALWAYS = 0,
    TABLINE_MULTIPLE,
    TABLINE_NEVER,
} TablineMode;

/*
 * The presentation switches of the workspace. The default is the modern look; ui_options_classic
 * is the plain look the editor had before the tabline, powerline statusline and virtual text
 * existed, which the rendering tests pin so they keep checking exactly what they always did.
 * icons selects Nerd Font glyphs over ASCII fallbacks. clock shows the time in the statusline.
 */
typedef struct {
    TablineMode tabline;
    bool cursorline;
    bool indent_guides;
    bool inlay_hints;
    bool icons;
    bool clock;
    bool powerline;
} UiOptions;

UiOptions ui_options_default(void);
UiOptions ui_options_classic(void);

bool tabline_mode_from_name(ByteSlice name, TablineMode* out);
ByteSlice tabline_mode_name(TablineMode mode);
uint32_t tabline_mode_count(void);
