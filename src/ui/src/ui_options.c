/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-30
 */
#include "ui/ui_options.h"

#include <assert.h>

static const char* const TABLINE_NAMES[] = { "always", "multiple", "never" };

/**
 * returns the standard modern presentation settings.
 *
 * @return populated default UiOptions value.
 */
[[nodiscard]] UiOptions ui_options_default(void) {
    return (UiOptions){
        .tabline = TABLINE_MULTIPLE,
        .tree_width = UI_TREE_WIDTH_DEFAULT,
        .tree_hidden = false,
        .tree_follow = true,
        .cursorline = true,
        .indent_guides = true,
        .inlay_hints = true,
        .semantic_tokens = true,
        .icons = true,
        .clock = true,
        .powerline = true,
        .mouse = true,
        .clipboard = false,
        .which_key = true,
        .git_signs = true,
        .first_run_hint = true,
        .git_sign_baseline = GIT_SIGN_BASELINE_INDEX,
    };
}

/**
 * returns the classic presentation settings with modern chrome disabled.
 *
 * @return populated classic UiOptions value.
 */
[[nodiscard]] UiOptions ui_options_classic(void) {
    return (UiOptions){
        .tabline = TABLINE_NEVER,
        .tree_width = UI_TREE_WIDTH_DEFAULT,
        .tree_hidden = false,
        .tree_follow = true,
        .cursorline = false,
        .indent_guides = false,
        .inlay_hints = false,
        .semantic_tokens = false,
        .icons = false,
        .clock = false,
        .powerline = false,
        .mouse = false,
        .clipboard = false,
        .which_key = false,
        .git_signs = false,
        .git_sign_baseline = GIT_SIGN_BASELINE_INDEX,
    };
}

/**
 * returns the number of supported tabline mode names.
 *
 * @return tabline mode count.
 */
[[nodiscard]] u32 tabline_mode_count(void) {
    return static_cast(u32, sizeof(TABLINE_NAMES) / sizeof(TABLINE_NAMES[0]));
}

/**
 * converts a supported tabline mode name into its typed enum value.
 *
 * @param name tabline mode name slice.
 * @param out_mode non-null output receiving the parsed mode.
 * @return true when name matches a supported mode.
 */
[[nodiscard]] bool tabline_mode_from_name(ByteSlice name, TablineMode* out_mode) {
    assert(out_mode != nullptr);
    u32 count = tabline_mode_count();
    for (u32 index = 0U; index < count; index += 1U) {
        if (slice_eq(name, slice_from_cstr(TABLINE_NAMES[index]))) {
            *out_mode = static_cast(TablineMode, index);
            return true;
        }
    }
    return false;
}

/**
 * converts a typed tabline mode enum value to its display name.
 *
 * @param mode tabline mode identifier.
 * @return byte slice viewing the mode name literal.
 */
[[nodiscard]] ByteSlice tabline_mode_name(TablineMode mode) {
    switch (mode) {
    case TABLINE_MULTIPLE:
        return SLICE_LIT("multiple");
    case TABLINE_ALWAYS:
        return SLICE_LIT("always");
    case TABLINE_NEVER:
        return SLICE_LIT("never");
    }
    return SLICE_LIT("multiple");
}
