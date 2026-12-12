/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-12
 */
#pragma once

#include "core/slice.h"

#include <stdint.h>

constexpr uint16_t UI_TREE_WIDTH_DEFAULT = 30;

typedef enum : uint8_t {
    TABLINE_ALWAYS = 0,
    TABLINE_MULTIPLE,
    TABLINE_NEVER,
} TablineMode;

typedef enum : uint8_t {
    GIT_SIGN_BASELINE_INDEX = 0,
    GIT_SIGN_BASELINE_HEAD,
} GitSignBaseline;

/*
 * the presentation switches of the workspace. the default is the modern look; ui_options_classic
 * is the plain look the editor had before the tabline, powerline statusline and virtual text
 * existed, which the rendering tests pin so they keep checking exactly what they always did.
 * icons selects Nerd Font glyphs over ASCII fallbacks. clock shows the time in the statusline.
 * tree_width is the width asked for the file tree sidebar, tree_hidden lists dotfiles and files
 * the .gitignore files exclude, and tree_follow makes the tree reveal the focused buffer. mouse
 * turns terminal mouse reporting on and which_key shows pending prefix and register popups; the
 * classic look leaves both off. the git sign switch draws the added, modified and removed marks of
 * the git diff in the gutter; the classic look leaves it off.
 */
typedef struct {
    TablineMode tabline;
    uint16_t tree_width;
    bool tree_hidden;
    bool tree_follow;
    bool cursorline;
    bool indent_guides;
    bool inlay_hints;
    bool semantic_tokens;
    bool icons;
    bool clock;
    bool powerline;
    bool mouse;
    bool which_key;
    bool git_signs;
    GitSignBaseline git_sign_baseline;
} UiOptions;

UiOptions ui_options_default(void);
UiOptions ui_options_classic(void);

bool tabline_mode_from_name(ByteSlice name, TablineMode* out);
ByteSlice tabline_mode_name(TablineMode mode);
uint32_t tabline_mode_count(void);
