/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-30
 */
#pragma once

#include "core/slice.h"

constexpr u16 UI_TREE_WIDTH_DEFAULT = 30U;

typedef enum : u8 {
    TABLINE_ALWAYS = 0,
    TABLINE_MULTIPLE,
    TABLINE_NEVER,
} TablineMode;

typedef enum : u8 {
    GIT_SIGN_BASELINE_INDEX = 0,
    GIT_SIGN_BASELINE_HEAD,
} GitSignBaseline;

/**
 * holds presentation switches for the workspace. default enables modern chrome
 * while classic retains the plain baseline appearance used by legacy render tests.
 */
typedef struct {
    TablineMode tabline;
    u16 tree_width;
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
    bool clipboard;
    bool which_key;
    bool git_signs;
    bool first_run_hint;
    GitSignBaseline git_sign_baseline;
} UiOptions;

/**
 * returns the standard modern presentation settings.
 *
 * @return populated default UiOptions value.
 */
[[nodiscard]] UiOptions ui_options_default(void);

/**
 * returns the classic presentation settings with modern chrome disabled.
 *
 * @return populated classic UiOptions value.
 */
[[nodiscard]] UiOptions ui_options_classic(void);

/**
 * converts a supported tabline mode name into its typed enum value.
 *
 * @param name tabline mode name slice.
 * @param out_mode non-null output receiving the parsed mode.
 * @return true when name matches a supported mode.
 */
[[nodiscard]] bool tabline_mode_from_name(ByteSlice name, TablineMode* out_mode);

/**
 * converts a typed tabline mode enum value to its display name.
 *
 * @param mode tabline mode identifier.
 * @return byte slice viewing the mode name literal.
 */
[[nodiscard]] ByteSlice tabline_mode_name(TablineMode mode);

/**
 * returns the number of supported tabline mode names.
 *
 * @return tabline mode count.
 */
[[nodiscard]] u32 tabline_mode_count(void);
