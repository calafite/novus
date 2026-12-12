/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-12
 */
#include "ui/ui_options.h"

#include "core/slice.h"

#include <assert.h>
#include <stdint.h>

/* returns the standard presentation settings. */
UiOptions ui_options_default(void) {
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
        .which_key = true,
        .git_signs = true,
        .git_sign_baseline = GIT_SIGN_BASELINE_INDEX,
    };
}

/* returns the classic presentation settings with git signs disabled. */
UiOptions ui_options_classic(void) {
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
        .which_key = false,
        .git_signs = false,
        .git_sign_baseline = GIT_SIGN_BASELINE_INDEX,
    };
}

static const char* const TABLINE_NAMES[] = { "always", "multiple", "never" };

/* returns the number of supported tabline settings. */
uint32_t tabline_mode_count(void) {
    return (uint32_t)(sizeof(TABLINE_NAMES) / sizeof(TABLINE_NAMES[0]));
}

/* converts a supported tabline name to its typed setting. */
bool tabline_mode_from_name(ByteSlice name, TablineMode* out) {
    assert(out != nullptr);
    for (uint32_t i = 0; i < tabline_mode_count(); i += 1U) {
        if (slice_eq(name, slice_from_cstr(TABLINE_NAMES[i]))) {
            *out = (TablineMode)i;
            return true;
        }
    }
    return false;
}

/* converts a typed tabline setting to its display name. */
ByteSlice tabline_mode_name(TablineMode mode) {
    switch (mode) {
    case TABLINE_MULTIPLE:
        return slice_from_cstr("multiple");
    case TABLINE_ALWAYS:
        return slice_from_cstr("always");
    case TABLINE_NEVER:
        return slice_from_cstr("never");
    }
    return slice_from_cstr("multiple");
}
