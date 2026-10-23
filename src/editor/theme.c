#include "editor/theme.h"

#include "core/types.h"
#include "term/grid.h"

#include <stdint.h>

constexpr uint32_t THEME_SELECTION_BG = 0x2E3F66;
constexpr uint32_t THEME_SECONDARY_SELECTION_BG = 0x3A3550;
constexpr uint32_t THEME_CURSOR_FG = 0x14141C;
constexpr uint32_t THEME_CURSOR_BG = 0xE6E6F0;
constexpr uint32_t THEME_SECONDARY_CURSOR_FG = 0x14141C;
constexpr uint32_t THEME_SECONDARY_CURSOR_BG = 0xD4A24C;
constexpr uint32_t THEME_STATUS_UNFOCUSED_FG = 0x8A8AA0;
constexpr uint32_t THEME_STATUS_UNFOCUSED_BG = 0x23232E;
constexpr uint32_t THEME_BORDER_FG = 0x5A5A70;

static CellColor rgb_from_hex(uint32_t hex) {
    return color_rgb(
        u8_from_u32((hex >> 16) & 0xFFU),
        u8_from_u32((hex >> 8) & 0xFFU),
        u8_from_u32(hex & 0xFFU)
    );
}

Theme theme_default(void) {
    return (Theme){
        .selection_fg = color_default(),
        .selection_bg = rgb_from_hex(THEME_SELECTION_BG),
        .secondary_selection_fg = color_default(),
        .secondary_selection_bg = rgb_from_hex(THEME_SECONDARY_SELECTION_BG),
        .cursor_fg = rgb_from_hex(THEME_CURSOR_FG),
        .cursor_bg = rgb_from_hex(THEME_CURSOR_BG),
        .secondary_cursor_fg = rgb_from_hex(THEME_SECONDARY_CURSOR_FG),
        .secondary_cursor_bg = rgb_from_hex(THEME_SECONDARY_CURSOR_BG),
        .status_focused_fg = color_default(),
        .status_focused_bg = color_default(),
        .status_unfocused_fg = rgb_from_hex(THEME_STATUS_UNFOCUSED_FG),
        .status_unfocused_bg = rgb_from_hex(THEME_STATUS_UNFOCUSED_BG),
        .border_fg = rgb_from_hex(THEME_BORDER_FG),
        .border_bg = color_default(),
        .status_focused_attrs = CELL_ATTR_REVERSE,
        .status_unfocused_attrs = 0,
    };
}
