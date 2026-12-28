/*
 * author: Walter Linhares
 * created: 2026-10-16
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "term/grid.h"

/**
 * identifies every presentation color slot managed by a theme.
 */
typedef enum : u8 {
    THEME_ROLE_FG = 0,
    THEME_ROLE_BG,
    THEME_ROLE_GUTTER_FG,
    THEME_ROLE_GUTTER_BG,
    THEME_ROLE_GUTTER_ACTIVE_FG,
    THEME_ROLE_SELECTION_FG,
    THEME_ROLE_SELECTION_BG,
    THEME_ROLE_SECONDARY_SELECTION_FG,
    THEME_ROLE_SECONDARY_SELECTION_BG,
    THEME_ROLE_CURSOR_FG,
    THEME_ROLE_CURSOR_BG,
    THEME_ROLE_SECONDARY_CURSOR_FG,
    THEME_ROLE_SECONDARY_CURSOR_BG,
    THEME_ROLE_STATUS_FOCUSED_FG,
    THEME_ROLE_STATUS_FOCUSED_BG,
    THEME_ROLE_STATUS_UNFOCUSED_FG,
    THEME_ROLE_STATUS_UNFOCUSED_BG,
    THEME_ROLE_BORDER_FG,
    THEME_ROLE_BORDER_BG,
    THEME_ROLE_COMMAND_FG,
    THEME_ROLE_COMMAND_BG,
    THEME_ROLE_PICKER_FG,
    THEME_ROLE_PICKER_BG,
    THEME_ROLE_PICKER_BORDER_FG,
    THEME_ROLE_PICKER_SEL_FG,
    THEME_ROLE_PICKER_SEL_BG,
    THEME_ROLE_PICKER_MATCH_FG,
    THEME_ROLE_SYN_KEYWORD,
    THEME_ROLE_SYN_TYPE,
    THEME_ROLE_SYN_FUNCTION,
    THEME_ROLE_SYN_STRING,
    THEME_ROLE_SYN_NUMBER,
    THEME_ROLE_SYN_COMMENT,
    THEME_ROLE_SYN_OPERATOR,
    THEME_ROLE_SYN_CONSTANT,
    THEME_ROLE_SYN_VARIABLE,
    THEME_ROLE_SYN_PROPERTY,
    THEME_ROLE_SYN_HEADING,
    THEME_ROLE_SYN_EMPHASIS,
    THEME_ROLE_SYN_STRONG,
    THEME_ROLE_SYN_LINK,
    THEME_ROLE_SYN_CODE,
    THEME_ROLE_SYN_DIFF_ADD,
    THEME_ROLE_SYN_DIFF_DEL,
    THEME_ROLE_SYN_DIFF_HUNK,
    THEME_ROLE_SYN_DIFF_HEADER,
    THEME_ROLE_DIAG_ERROR,
    THEME_ROLE_DIAG_WARNING,
    THEME_ROLE_DIAG_INFO,
    THEME_ROLE_DIAG_HINT,
    THEME_ROLE_GIT_ADD,
    THEME_ROLE_GIT_CHANGE,
    THEME_ROLE_GIT_DELETE,
    THEME_ROLE_TABLINE_BG,
    THEME_ROLE_TABLINE_FG,
    THEME_ROLE_TAB_ACTIVE_FG,
    THEME_ROLE_TAB_ACTIVE_BG,
    THEME_ROLE_TAB_INACTIVE_FG,
    THEME_ROLE_TAB_INACTIVE_BG,
    THEME_ROLE_TAB_MODIFIED,
    THEME_ROLE_TAB_CLOSE,
    THEME_ROLE_CURSORLINE_BG,
    THEME_ROLE_INDENT_GUIDE_FG,
    THEME_ROLE_INLAY_HINT_FG,
    THEME_ROLE_INLAY_HINT_BG,
    THEME_ROLE_MODE_NORMAL_BG,
    THEME_ROLE_MODE_INSERT_BG,
    THEME_ROLE_MODE_SELECT_BG,
    THEME_ROLE_MODE_COMMAND_BG,
    THEME_ROLE_MODE_FG,
    THEME_ROLE_STATUS_MID_BG,
    THEME_ROLE_STATUS_MID_FG,
    THEME_ROLE_STATUS_GIT_FG,
    THEME_ROLE_STATUS_SYMBOL_FG,
    THEME_ROLE_STATUS_CLOCK_FG,
    THEME_ROLE_STATUS_CLOCK_BG,
    THEME_ROLE_MESSAGE_ERROR_FG,
    THEME_ROLE_TREE_BG,
    THEME_ROLE_TREE_FG,
    THEME_ROLE_TREE_DIR_FG,
    THEME_ROLE_TREE_FILE_FG,
    THEME_ROLE_TREE_SELECTED_BG,
    THEME_ROLE_TREE_SELECTED_FG,
    THEME_ROLE_TREE_OPEN_FG,
    THEME_ROLE_TREE_CURRENT_FG,
    THEME_ROLE_TREE_MODIFIED_FG,
    THEME_ROLE_TREE_ERROR_FG,
    THEME_ROLE_TREE_WARNING_FG,
    THEME_ROLE_TREE_GUIDE_FG,
    THEME_ROLE_COUNT,
} ThemeRole;

typedef struct Theme Theme;

/**
 * allocates a theme initialized to the default warm palette.
 *
 * leaves out_theme set to null on error.
 *
 * @param allocator valid allocator owning the theme handle.
 * @param out_theme non-null output receiving the created theme handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus theme_create(Allocator allocator, Theme** out_theme);

/**
 * releases a theme handle back to its owning allocator.
 *
 * safely ignores a null theme pointer.
 *
 * @param theme theme handle to destroy, or null for a no-op.
 */
void theme_destroy(Theme* theme);

/**
 * resets a theme to the default warm palette.
 *
 * @param theme non-null theme handle to update.
 */
void theme_reset_default(Theme* theme);

/**
 * resets a theme to the terminal-default palette with accent colors on top.
 *
 * @param theme non-null theme handle to update.
 */
void theme_reset_terminal(Theme* theme);

/**
 * returns the color assigned to a presentation role.
 *
 * returns the terminal default color when theme is null or role is out of range.
 *
 * @param theme theme handle to query, or null.
 * @param role presentation role identifier.
 * @return assigned cell color.
 */
[[nodiscard]] CellColor theme_role_color(const Theme* theme, ThemeRole role);

/**
 * assigns a color to a presentation role and refreshes derived status attributes.
 *
 * safely ignores a null theme or out-of-range role.
 *
 * @param theme theme handle to update.
 * @param role presentation role identifier.
 * @param color new color value to store.
 */
void theme_set_role(Theme* theme, ThemeRole role, CellColor color);

/**
 * returns cell attributes for the focused or unfocused status bar.
 *
 * @param theme theme handle to query, or null.
 * @param focused true for the focused window status bar.
 * @return bitmask of CELL_ATTR_* flags.
 */
[[nodiscard]] u8 theme_status_attrs(const Theme* theme, bool focused);

/**
 * returns the foreground color for a syntax token kind.
 *
 * plain tokens yield the terminal default color with no override.
 *
 * @param theme theme handle to query, or null.
 * @param kind syntax token category.
 * @return foreground cell color for the token.
 */
[[nodiscard]] CellColor theme_token_color(const Theme* theme, TokenKind kind);

/**
 * parses a color specification ("default" or "#RRGGBB") into a cell color.
 *
 * @param text slice containing the color specification.
 * @param out_color non-null output receiving the parsed color.
 * @return true when text is valid and parsed, false otherwise.
 */
[[nodiscard]] bool theme_parse_color(ByteSlice text, CellColor* out_color);

/**
 * assigns a color by named slot or alias and updates derived status attributes.
 *
 * @param theme theme handle to update.
 * @param slot slot name or alias slice.
 * @param color new color value to assign.
 * @return true when the slot exists and is updated, false otherwise.
 */
[[nodiscard]] bool theme_set_slot(Theme* theme, ByteSlice slot, CellColor color);

/**
 * loads a named preset palette into an existing theme handle.
 *
 * leaves theme unchanged when name does not match a known preset.
 *
 * @param theme theme handle to overwrite.
 * @param name preset name slice.
 * @return true when the preset exists and is loaded, false otherwise.
 */
[[nodiscard]] bool theme_load_preset(Theme* theme, ByteSlice name);

/**
 * copies all colors and derived attributes from source into target.
 *
 * @param target non-null destination theme handle.
 * @param source non-null source theme handle.
 */
void theme_copy(Theme* target, const Theme* source);

/**
 * returns the total number of settable palette slot names and aliases.
 *
 * @return slot table entry count.
 */
[[nodiscard]] u32 theme_slot_count(void);

/**
 * returns the name of the palette slot at index.
 *
 * @param index zero-based index strictly less than theme_slot_count().
 * @return byte slice viewing the slot name.
 */
[[nodiscard]] ByteSlice theme_slot_name(u32 index);

/**
 * returns the total number of built-in theme presets.
 *
 * @return preset table entry count.
 */
[[nodiscard]] u32 theme_preset_count(void);

/**
 * returns the name of the built-in theme preset at index.
 *
 * @param index zero-based index strictly less than theme_preset_count().
 * @return byte slice viewing the preset name.
 */
[[nodiscard]] ByteSlice theme_preset_name(u32 index);
