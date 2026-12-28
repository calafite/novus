/*
 * author: Walter Linhares
 * created: 2026-10-16
 * modified: 2026-12-28
 */
#include "ui/theme.h"

#include <assert.h>
#include <string.h>

struct Theme {
    Allocator allocator;
    CellColor colors[THEME_ROLE_COUNT];
    u8 status_focused_attrs;
    u8 status_unfocused_attrs;
};

typedef enum : u8 {
    SLOT_KIND_ROLE = 0,
    SLOT_KIND_STATUS_FG,
    SLOT_KIND_STATUS_BG,
} SlotKind;

typedef struct {
    const char* name;
    ThemeRole role;
    SlotKind kind;
} ThemeSlotEntry;

typedef struct {
    ThemeRole role;
    u32 value;
} RoleHex;

typedef enum : u8 {
    PRESET_DARK = 0,
    PRESET_DEFAULT,
    PRESET_GRUVBOX,
    PRESET_LIGHT,
    PRESET_NORD,
    PRESET_TERMINAL,
} ThemePresetId;

typedef struct {
    const char* name;
    ThemePresetId id;
} ThemePresetEntry;

static const RoleHex BASE_TERMINAL_HEX[] = {
    { THEME_ROLE_SELECTION_BG, 0x2E3F66U },
    { THEME_ROLE_SECONDARY_SELECTION_BG, 0x3A3550U },
    { THEME_ROLE_CURSOR_FG, 0x14141CU },
    { THEME_ROLE_CURSOR_BG, 0xE6E6F0U },
    { THEME_ROLE_SECONDARY_CURSOR_FG, 0x14141CU },
    { THEME_ROLE_SECONDARY_CURSOR_BG, 0xD4A24CU },
    { THEME_ROLE_STATUS_UNFOCUSED_FG, 0x8A8AA0U },
    { THEME_ROLE_STATUS_UNFOCUSED_BG, 0x23232EU },
    { THEME_ROLE_BORDER_FG, 0x5A5A70U },
    { THEME_ROLE_PICKER_FG, 0xE4E4EFU },
    { THEME_ROLE_PICKER_BG, 0x1C1C26U },
    { THEME_ROLE_PICKER_BORDER_FG, 0x5A5A70U },
    { THEME_ROLE_PICKER_SEL_FG, 0xFFFFFFU },
    { THEME_ROLE_PICKER_SEL_BG, 0x2E3F66U },
    { THEME_ROLE_PICKER_MATCH_FG, 0xE5C07BU },
    { THEME_ROLE_SYN_KEYWORD, 0xC678DDU },
    { THEME_ROLE_SYN_TYPE, 0xE5C07BU },
    { THEME_ROLE_SYN_FUNCTION, 0x61AFEFU },
    { THEME_ROLE_SYN_STRING, 0x98C379U },
    { THEME_ROLE_SYN_NUMBER, 0xD19A66U },
    { THEME_ROLE_SYN_COMMENT, 0x6C7380U },
    { THEME_ROLE_SYN_OPERATOR, 0x56B6C2U },
    { THEME_ROLE_SYN_CONSTANT, 0xE06C75U },
    { THEME_ROLE_SYN_VARIABLE, 0xD7BA7DU },
    { THEME_ROLE_SYN_PROPERTY, 0x7FB4E0U },
    { THEME_ROLE_SYN_HEADING, 0xF0A860U },
    { THEME_ROLE_SYN_EMPHASIS, 0xC8A2C8U },
    { THEME_ROLE_SYN_STRONG, 0xE9967AU },
    { THEME_ROLE_SYN_LINK, 0x4FA6EDU },
    { THEME_ROLE_SYN_CODE, 0x8FBC8FU },
    { THEME_ROLE_SYN_DIFF_ADD, 0x98C379U },
    { THEME_ROLE_SYN_DIFF_DEL, 0xE06C75U },
    { THEME_ROLE_SYN_DIFF_HUNK, 0x56B6C2U },
    { THEME_ROLE_SYN_DIFF_HEADER, 0xC678DDU },
    { THEME_ROLE_DIAG_ERROR, 0xF7768EU },
    { THEME_ROLE_DIAG_WARNING, 0xE0AF68U },
    { THEME_ROLE_DIAG_INFO, 0x7DCFFFU },
    { THEME_ROLE_DIAG_HINT, 0x9ECE6AU },
};

static const RoleHex PRESET_DARK_HEX[] = {
    { THEME_ROLE_FG, 0xE4E4E7U },
    { THEME_ROLE_BG, 0x18181BU },
    { THEME_ROLE_GUTTER_FG, 0x71717AU },
    { THEME_ROLE_GUTTER_BG, 0x18181BU },
    { THEME_ROLE_GUTTER_ACTIVE_FG, 0xE4E4E7U },
    { THEME_ROLE_SELECTION_BG, 0x3F3F46U },
    { THEME_ROLE_SECONDARY_SELECTION_BG, 0x27272AU },
    { THEME_ROLE_CURSOR_FG, 0x18181BU },
    { THEME_ROLE_CURSOR_BG, 0xF4F4F5U },
    { THEME_ROLE_SECONDARY_CURSOR_FG, 0x18181BU },
    { THEME_ROLE_SECONDARY_CURSOR_BG, 0xF59E0BU },
    { THEME_ROLE_STATUS_FOCUSED_FG, 0xF4F4F5U },
    { THEME_ROLE_STATUS_FOCUSED_BG, 0x27272AU },
    { THEME_ROLE_STATUS_UNFOCUSED_FG, 0xA1A1AAU },
    { THEME_ROLE_STATUS_UNFOCUSED_BG, 0x1F1F23U },
    { THEME_ROLE_BORDER_FG, 0x3F3F46U },
    { THEME_ROLE_BORDER_BG, 0x18181BU },
    { THEME_ROLE_COMMAND_FG, 0xF4F4F5U },
    { THEME_ROLE_COMMAND_BG, 0x18181BU },
};

static const RoleHex PRESET_GRUVBOX_HEX[] = {
    { THEME_ROLE_FG, 0xEBDBB2U },
    { THEME_ROLE_BG, 0x282828U },
    { THEME_ROLE_GUTTER_FG, 0x7C6F64U },
    { THEME_ROLE_GUTTER_BG, 0x282828U },
    { THEME_ROLE_GUTTER_ACTIVE_FG, 0xFABD2FU },
    { THEME_ROLE_SELECTION_BG, 0x504945U },
    { THEME_ROLE_SECONDARY_SELECTION_BG, 0x3C3836U },
    { THEME_ROLE_CURSOR_FG, 0x282828U },
    { THEME_ROLE_CURSOR_BG, 0xEBDBB2U },
    { THEME_ROLE_SECONDARY_CURSOR_FG, 0x282828U },
    { THEME_ROLE_SECONDARY_CURSOR_BG, 0xFE8019U },
    { THEME_ROLE_STATUS_FOCUSED_FG, 0xEBDBB2U },
    { THEME_ROLE_STATUS_FOCUSED_BG, 0x3C3836U },
    { THEME_ROLE_STATUS_UNFOCUSED_FG, 0xA89984U },
    { THEME_ROLE_STATUS_UNFOCUSED_BG, 0x32302FU },
    { THEME_ROLE_BORDER_FG, 0x504945U },
    { THEME_ROLE_BORDER_BG, 0x282828U },
    { THEME_ROLE_COMMAND_FG, 0xEBDBB2U },
    { THEME_ROLE_COMMAND_BG, 0x282828U },
    { THEME_ROLE_PICKER_FG, 0xEBDBB2U },
    { THEME_ROLE_PICKER_BG, 0x32302FU },
    { THEME_ROLE_PICKER_BORDER_FG, 0x665C54U },
    { THEME_ROLE_PICKER_SEL_FG, 0xFBF1C7U },
    { THEME_ROLE_PICKER_SEL_BG, 0x504945U },
    { THEME_ROLE_PICKER_MATCH_FG, 0xFABD2FU },
    { THEME_ROLE_SYN_KEYWORD, 0xFB4934U },
    { THEME_ROLE_SYN_TYPE, 0xFABD2FU },
    { THEME_ROLE_SYN_FUNCTION, 0xB8BB26U },
    { THEME_ROLE_SYN_STRING, 0xB8BB26U },
    { THEME_ROLE_SYN_NUMBER, 0xD3869BU },
    { THEME_ROLE_SYN_COMMENT, 0x928374U },
    { THEME_ROLE_SYN_OPERATOR, 0x8EC07CU },
    { THEME_ROLE_SYN_CONSTANT, 0xD3869BU },
    { THEME_ROLE_SYN_VARIABLE, 0xFE8019U },
    { THEME_ROLE_SYN_PROPERTY, 0x83A598U },
    { THEME_ROLE_SYN_HEADING, 0xFABD2FU },
    { THEME_ROLE_SYN_EMPHASIS, 0xD3869BU },
    { THEME_ROLE_SYN_STRONG, 0xFE8019U },
    { THEME_ROLE_SYN_LINK, 0x83A598U },
    { THEME_ROLE_SYN_CODE, 0xB8BB26U },
    { THEME_ROLE_SYN_DIFF_ADD, 0xB8BB26U },
    { THEME_ROLE_SYN_DIFF_DEL, 0xFB4934U },
    { THEME_ROLE_SYN_DIFF_HUNK, 0x8EC07CU },
    { THEME_ROLE_SYN_DIFF_HEADER, 0xD3869BU },
};

static const RoleHex PRESET_NORD_HEX[] = {
    { THEME_ROLE_FG, 0xECEFF4U },
    { THEME_ROLE_BG, 0x2E3440U },
    { THEME_ROLE_GUTTER_FG, 0x616E88U },
    { THEME_ROLE_GUTTER_BG, 0x2E3440U },
    { THEME_ROLE_GUTTER_ACTIVE_FG, 0x88C0D0U },
    { THEME_ROLE_SELECTION_BG, 0x434C5EU },
    { THEME_ROLE_SECONDARY_SELECTION_BG, 0x3B4252U },
    { THEME_ROLE_CURSOR_FG, 0x2E3440U },
    { THEME_ROLE_CURSOR_BG, 0xD8DEE9U },
    { THEME_ROLE_SECONDARY_CURSOR_FG, 0x2E3440U },
    { THEME_ROLE_SECONDARY_CURSOR_BG, 0xEBCB8BU },
    { THEME_ROLE_STATUS_FOCUSED_FG, 0xECEFF4U },
    { THEME_ROLE_STATUS_FOCUSED_BG, 0x3B4252U },
    { THEME_ROLE_STATUS_UNFOCUSED_FG, 0x9AA5BAU },
    { THEME_ROLE_STATUS_UNFOCUSED_BG, 0x343B49U },
    { THEME_ROLE_BORDER_FG, 0x4C566AU },
    { THEME_ROLE_BORDER_BG, 0x2E3440U },
    { THEME_ROLE_COMMAND_FG, 0xECEFF4U },
    { THEME_ROLE_COMMAND_BG, 0x2E3440U },
    { THEME_ROLE_PICKER_FG, 0xECEFF4U },
    { THEME_ROLE_PICKER_BG, 0x3B4252U },
    { THEME_ROLE_PICKER_BORDER_FG, 0x4C566AU },
    { THEME_ROLE_PICKER_SEL_FG, 0xECEFF4U },
    { THEME_ROLE_PICKER_SEL_BG, 0x4C566AU },
    { THEME_ROLE_PICKER_MATCH_FG, 0x88C0D0U },
    { THEME_ROLE_SYN_KEYWORD, 0x81A1C1U },
    { THEME_ROLE_SYN_TYPE, 0x8FBCBBU },
    { THEME_ROLE_SYN_FUNCTION, 0x88C0D0U },
    { THEME_ROLE_SYN_STRING, 0xA3BE8CU },
    { THEME_ROLE_SYN_NUMBER, 0xB48EADU },
    { THEME_ROLE_SYN_COMMENT, 0x616E88U },
    { THEME_ROLE_SYN_OPERATOR, 0x81A1C1U },
    { THEME_ROLE_SYN_CONSTANT, 0xB48EADU },
    { THEME_ROLE_SYN_VARIABLE, 0xD08770U },
    { THEME_ROLE_SYN_PROPERTY, 0x88C0D0U },
    { THEME_ROLE_SYN_HEADING, 0xEBCB8BU },
    { THEME_ROLE_SYN_EMPHASIS, 0xB48EADU },
    { THEME_ROLE_SYN_STRONG, 0xD08770U },
    { THEME_ROLE_SYN_LINK, 0x81A1C1U },
    { THEME_ROLE_SYN_CODE, 0xA3BE8CU },
    { THEME_ROLE_SYN_DIFF_ADD, 0xA3BE8CU },
    { THEME_ROLE_SYN_DIFF_DEL, 0xBF616AU },
    { THEME_ROLE_SYN_DIFF_HUNK, 0x88C0D0U },
    { THEME_ROLE_SYN_DIFF_HEADER, 0xB48EADU },
};

static const RoleHex PRESET_LIGHT_HEX[] = {
    { THEME_ROLE_FG, 0x1E293BU },
    { THEME_ROLE_BG, 0xF8FAFCU },
    { THEME_ROLE_GUTTER_FG, 0x94A3B8U },
    { THEME_ROLE_GUTTER_BG, 0xF8FAFCU },
    { THEME_ROLE_GUTTER_ACTIVE_FG, 0x0F172AU },
    { THEME_ROLE_SELECTION_BG, 0xCBD5E1U },
    { THEME_ROLE_SECONDARY_SELECTION_BG, 0xE2E8F0U },
    { THEME_ROLE_CURSOR_FG, 0xF8FAFCU },
    { THEME_ROLE_CURSOR_BG, 0x0F172AU },
    { THEME_ROLE_SECONDARY_CURSOR_FG, 0x0F172AU },
    { THEME_ROLE_SECONDARY_CURSOR_BG, 0xF59E0BU },
    { THEME_ROLE_STATUS_FOCUSED_FG, 0x0F172AU },
    { THEME_ROLE_STATUS_FOCUSED_BG, 0xE2E8F0U },
    { THEME_ROLE_STATUS_UNFOCUSED_FG, 0x64748BU },
    { THEME_ROLE_STATUS_UNFOCUSED_BG, 0xF1F5F9U },
    { THEME_ROLE_BORDER_FG, 0xCBD5E1U },
    { THEME_ROLE_BORDER_BG, 0xF8FAFCU },
    { THEME_ROLE_COMMAND_FG, 0x0F172AU },
    { THEME_ROLE_COMMAND_BG, 0xF8FAFCU },
    { THEME_ROLE_PICKER_FG, 0x0F172AU },
    { THEME_ROLE_PICKER_BG, 0xF1F5F9U },
    { THEME_ROLE_PICKER_BORDER_FG, 0x94A3B8U },
    { THEME_ROLE_PICKER_SEL_FG, 0x0F172AU },
    { THEME_ROLE_PICKER_SEL_BG, 0xCBD5E1U },
    { THEME_ROLE_PICKER_MATCH_FG, 0x2563EBU },
    { THEME_ROLE_SYN_KEYWORD, 0x7C3AEDU },
    { THEME_ROLE_SYN_TYPE, 0xB45309U },
    { THEME_ROLE_SYN_FUNCTION, 0x2563EBU },
    { THEME_ROLE_SYN_STRING, 0x15803DU },
    { THEME_ROLE_SYN_NUMBER, 0xC2410CU },
    { THEME_ROLE_SYN_COMMENT, 0x64748BU },
    { THEME_ROLE_SYN_OPERATOR, 0x0891B2U },
    { THEME_ROLE_SYN_CONSTANT, 0xDC2626U },
    { THEME_ROLE_SYN_VARIABLE, 0xBE185DU },
    { THEME_ROLE_SYN_PROPERTY, 0x1D4ED8U },
    { THEME_ROLE_SYN_HEADING, 0x9A3412U },
    { THEME_ROLE_SYN_EMPHASIS, 0x6D28D9U },
    { THEME_ROLE_SYN_STRONG, 0xC2410CU },
    { THEME_ROLE_SYN_LINK, 0x2563EBU },
    { THEME_ROLE_SYN_CODE, 0x15803DU },
    { THEME_ROLE_SYN_DIFF_ADD, 0x15803DU },
    { THEME_ROLE_SYN_DIFF_DEL, 0xDC2626U },
    { THEME_ROLE_SYN_DIFF_HUNK, 0x0891B2U },
    { THEME_ROLE_SYN_DIFF_HEADER, 0x7C3AEDU },
    { THEME_ROLE_DIAG_ERROR, 0xDC2626U },
    { THEME_ROLE_DIAG_WARNING, 0xB45309U },
    { THEME_ROLE_DIAG_INFO, 0x0369A1U },
    { THEME_ROLE_DIAG_HINT, 0x15803DU },
};

static const RoleHex PRESET_WARM_HEX[] = {
    { THEME_ROLE_FG, 0xD6C7B0U },
    { THEME_ROLE_BG, 0x1B1511U },
    { THEME_ROLE_GUTTER_FG, 0x6B5B4DU },
    { THEME_ROLE_GUTTER_BG, 0x1B1511U },
    { THEME_ROLE_GUTTER_ACTIVE_FG, 0xF0A050U },
    { THEME_ROLE_SELECTION_BG, 0x45352AU },
    { THEME_ROLE_SECONDARY_SELECTION_BG, 0x33281FU },
    { THEME_ROLE_CURSOR_FG, 0x1B1511U },
    { THEME_ROLE_CURSOR_BG, 0xE8933FU },
    { THEME_ROLE_SECONDARY_CURSOR_FG, 0x1B1511U },
    { THEME_ROLE_SECONDARY_CURSOR_BG, 0xC9A66BU },
    { THEME_ROLE_STATUS_FOCUSED_FG, 0xD6C7B0U },
    { THEME_ROLE_STATUS_FOCUSED_BG, 0x1F1814U },
    { THEME_ROLE_STATUS_UNFOCUSED_FG, 0x7D6C5CU },
    { THEME_ROLE_STATUS_UNFOCUSED_BG, 0x181210U },
    { THEME_ROLE_BORDER_FG, 0x3A2E25U },
    { THEME_ROLE_BORDER_BG, 0x1B1511U },
    { THEME_ROLE_COMMAND_FG, 0xD6C7B0U },
    { THEME_ROLE_COMMAND_BG, 0x1B1511U },
    { THEME_ROLE_PICKER_FG, 0xD6C7B0U },
    { THEME_ROLE_PICKER_BG, 0x241C16U },
    { THEME_ROLE_PICKER_BORDER_FG, 0x5A4A3CU },
    { THEME_ROLE_PICKER_SEL_FG, 0xFFF1DCU },
    { THEME_ROLE_PICKER_SEL_BG, 0x45352AU },
    { THEME_ROLE_PICKER_MATCH_FG, 0xF0A050U },
    { THEME_ROLE_SYN_KEYWORD, 0xE5833EU },
    { THEME_ROLE_SYN_TYPE, 0x8CA9C4U },
    { THEME_ROLE_SYN_FUNCTION, 0xE8D5B5U },
    { THEME_ROLE_SYN_STRING, 0xD9A66BU },
    { THEME_ROLE_SYN_NUMBER, 0xE58F4AU },
    { THEME_ROLE_SYN_COMMENT, 0x7C6B5CU },
    { THEME_ROLE_SYN_OPERATOR, 0xC49A6CU },
    { THEME_ROLE_SYN_CONSTANT, 0xE5A15CU },
    { THEME_ROLE_SYN_VARIABLE, 0xD6C7B0U },
    { THEME_ROLE_SYN_PROPERTY, 0xC8B28CU },
    { THEME_ROLE_SYN_HEADING, 0xF0A050U },
    { THEME_ROLE_SYN_EMPHASIS, 0xD4A5A5U },
    { THEME_ROLE_SYN_STRONG, 0xE9967AU },
    { THEME_ROLE_SYN_LINK, 0x7AA2C8U },
    { THEME_ROLE_SYN_CODE, 0xA8B58AU },
    { THEME_ROLE_SYN_DIFF_ADD, 0x9CB36BU },
    { THEME_ROLE_SYN_DIFF_DEL, 0xD9654FU },
    { THEME_ROLE_SYN_DIFF_HUNK, 0x7AA2C8U },
    { THEME_ROLE_SYN_DIFF_HEADER, 0xE5833EU },
    { THEME_ROLE_DIAG_ERROR, 0xE06C5AU },
    { THEME_ROLE_DIAG_WARNING, 0xE5A53EU },
    { THEME_ROLE_DIAG_INFO, 0x7AA2C8U },
    { THEME_ROLE_DIAG_HINT, 0x9CB36BU },
    { THEME_ROLE_TABLINE_BG, 0x15100DU },
    { THEME_ROLE_TABLINE_FG, 0x7D6C5CU },
    { THEME_ROLE_TAB_ACTIVE_FG, 0xF2B46EU },
    { THEME_ROLE_TAB_ACTIVE_BG, 0x1B1511U },
    { THEME_ROLE_TAB_INACTIVE_FG, 0x7D6C5CU },
    { THEME_ROLE_TAB_INACTIVE_BG, 0x15100DU },
    { THEME_ROLE_TAB_MODIFIED, 0xE5A53EU },
    { THEME_ROLE_TAB_CLOSE, 0xE5833EU },
    { THEME_ROLE_CURSORLINE_BG, 0x261D17U },
    { THEME_ROLE_INDENT_GUIDE_FG, 0x3B2F25U },
    { THEME_ROLE_INLAY_HINT_FG, 0x7A6A5BU },
    { THEME_ROLE_MODE_NORMAL_BG, 0xE5833EU },
    { THEME_ROLE_MODE_INSERT_BG, 0x9CB36BU },
    { THEME_ROLE_MODE_SELECT_BG, 0x8CA9C4U },
    { THEME_ROLE_MODE_COMMAND_BG, 0xD9A66BU },
    { THEME_ROLE_MODE_FG, 0x1B1511U },
    { THEME_ROLE_STATUS_MID_BG, 0x2C221BU },
    { THEME_ROLE_STATUS_MID_FG, 0xC9B79CU },
    { THEME_ROLE_STATUS_GIT_FG, 0xE5833EU },
    { THEME_ROLE_STATUS_SYMBOL_FG, 0xE8D5B5U },
    { THEME_ROLE_STATUS_CLOCK_FG, 0x1B1511U },
    { THEME_ROLE_STATUS_CLOCK_BG, 0x8CA9C4U },
    { THEME_ROLE_MESSAGE_ERROR_FG, 0xF07A66U },
    { THEME_ROLE_TREE_BG, 0x181210U },
    { THEME_ROLE_TREE_FG, 0xC9B79CU },
    { THEME_ROLE_TREE_DIR_FG, 0x8CA9C4U },
    { THEME_ROLE_TREE_FILE_FG, 0xC9B79CU },
    { THEME_ROLE_TREE_SELECTED_BG, 0x33281FU },
    { THEME_ROLE_TREE_SELECTED_FG, 0xFFF1DCU },
    { THEME_ROLE_TREE_OPEN_FG, 0xD9A66BU },
    { THEME_ROLE_TREE_CURRENT_FG, 0xF2B46EU },
    { THEME_ROLE_TREE_MODIFIED_FG, 0xE5A53EU },
    { THEME_ROLE_TREE_ERROR_FG, 0xE06C5AU },
    { THEME_ROLE_TREE_WARNING_FG, 0xE5A53EU },
    { THEME_ROLE_TREE_GUIDE_FG, 0x3B2F25U },
    { THEME_ROLE_GIT_ADD, 0x9CB36BU },
    { THEME_ROLE_GIT_CHANGE, 0x7AA2C8U },
    { THEME_ROLE_GIT_DELETE, 0xD9654FU },
};

static const ThemeSlotEntry SLOT_TABLE[] = {
    { "bg", THEME_ROLE_BG, SLOT_KIND_ROLE },
    { "border", THEME_ROLE_BORDER_FG, SLOT_KIND_ROLE },
    { "border_bg", THEME_ROLE_BORDER_BG, SLOT_KIND_ROLE },
    { "border_fg", THEME_ROLE_BORDER_FG, SLOT_KIND_ROLE },
    { "code", THEME_ROLE_SYN_CODE, SLOT_KIND_ROLE },
    { "command_bg", THEME_ROLE_COMMAND_BG, SLOT_KIND_ROLE },
    { "command_fg", THEME_ROLE_COMMAND_FG, SLOT_KIND_ROLE },
    { "comment", THEME_ROLE_SYN_COMMENT, SLOT_KIND_ROLE },
    { "constant", THEME_ROLE_SYN_CONSTANT, SLOT_KIND_ROLE },
    { "cursor", THEME_ROLE_CURSOR_BG, SLOT_KIND_ROLE },
    { "cursor_bg", THEME_ROLE_CURSOR_BG, SLOT_KIND_ROLE },
    { "cursor_fg", THEME_ROLE_CURSOR_FG, SLOT_KIND_ROLE },
    { "cursor_secondary", THEME_ROLE_SECONDARY_CURSOR_BG, SLOT_KIND_ROLE },
    { "cursorline_bg", THEME_ROLE_CURSORLINE_BG, SLOT_KIND_ROLE },
    { "diag_error", THEME_ROLE_DIAG_ERROR, SLOT_KIND_ROLE },
    { "diag_hint", THEME_ROLE_DIAG_HINT, SLOT_KIND_ROLE },
    { "diag_info", THEME_ROLE_DIAG_INFO, SLOT_KIND_ROLE },
    { "diag_warning", THEME_ROLE_DIAG_WARNING, SLOT_KIND_ROLE },
    { "diff_add", THEME_ROLE_SYN_DIFF_ADD, SLOT_KIND_ROLE },
    { "diff_del", THEME_ROLE_SYN_DIFF_DEL, SLOT_KIND_ROLE },
    { "diff_header", THEME_ROLE_SYN_DIFF_HEADER, SLOT_KIND_ROLE },
    { "diff_hunk", THEME_ROLE_SYN_DIFF_HUNK, SLOT_KIND_ROLE },
    { "emphasis", THEME_ROLE_SYN_EMPHASIS, SLOT_KIND_ROLE },
    { "fg", THEME_ROLE_FG, SLOT_KIND_ROLE },
    { "function", THEME_ROLE_SYN_FUNCTION, SLOT_KIND_ROLE },
    { "git_add", THEME_ROLE_GIT_ADD, SLOT_KIND_ROLE },
    { "git_change", THEME_ROLE_GIT_CHANGE, SLOT_KIND_ROLE },
    { "git_delete", THEME_ROLE_GIT_DELETE, SLOT_KIND_ROLE },
    { "gutter_active_fg", THEME_ROLE_GUTTER_ACTIVE_FG, SLOT_KIND_ROLE },
    { "gutter_bg", THEME_ROLE_GUTTER_BG, SLOT_KIND_ROLE },
    { "gutter_fg", THEME_ROLE_GUTTER_FG, SLOT_KIND_ROLE },
    { "heading", THEME_ROLE_SYN_HEADING, SLOT_KIND_ROLE },
    { "indent_guide", THEME_ROLE_INDENT_GUIDE_FG, SLOT_KIND_ROLE },
    { "inlay_hint_bg", THEME_ROLE_INLAY_HINT_BG, SLOT_KIND_ROLE },
    { "inlay_hint_fg", THEME_ROLE_INLAY_HINT_FG, SLOT_KIND_ROLE },
    { "keyword", THEME_ROLE_SYN_KEYWORD, SLOT_KIND_ROLE },
    { "link", THEME_ROLE_SYN_LINK, SLOT_KIND_ROLE },
    { "message_error", THEME_ROLE_MESSAGE_ERROR_FG, SLOT_KIND_ROLE },
    { "mode_command", THEME_ROLE_MODE_COMMAND_BG, SLOT_KIND_ROLE },
    { "mode_fg", THEME_ROLE_MODE_FG, SLOT_KIND_ROLE },
    { "mode_insert", THEME_ROLE_MODE_INSERT_BG, SLOT_KIND_ROLE },
    { "mode_normal", THEME_ROLE_MODE_NORMAL_BG, SLOT_KIND_ROLE },
    { "mode_select", THEME_ROLE_MODE_SELECT_BG, SLOT_KIND_ROLE },
    { "number", THEME_ROLE_SYN_NUMBER, SLOT_KIND_ROLE },
    { "operator", THEME_ROLE_SYN_OPERATOR, SLOT_KIND_ROLE },
    { "picker_bg", THEME_ROLE_PICKER_BG, SLOT_KIND_ROLE },
    { "picker_border_fg", THEME_ROLE_PICKER_BORDER_FG, SLOT_KIND_ROLE },
    { "picker_fg", THEME_ROLE_PICKER_FG, SLOT_KIND_ROLE },
    { "picker_match_fg", THEME_ROLE_PICKER_MATCH_FG, SLOT_KIND_ROLE },
    { "picker_sel_bg", THEME_ROLE_PICKER_SEL_BG, SLOT_KIND_ROLE },
    { "picker_sel_fg", THEME_ROLE_PICKER_SEL_FG, SLOT_KIND_ROLE },
    { "property", THEME_ROLE_SYN_PROPERTY, SLOT_KIND_ROLE },
    { "secondary_cursor_bg", THEME_ROLE_SECONDARY_CURSOR_BG, SLOT_KIND_ROLE },
    { "secondary_cursor_fg", THEME_ROLE_SECONDARY_CURSOR_FG, SLOT_KIND_ROLE },
    { "secondary_selection_bg", THEME_ROLE_SECONDARY_SELECTION_BG, SLOT_KIND_ROLE },
    { "secondary_selection_fg", THEME_ROLE_SECONDARY_SELECTION_FG, SLOT_KIND_ROLE },
    { "sel_primary", THEME_ROLE_SELECTION_BG, SLOT_KIND_ROLE },
    { "sel_secondary", THEME_ROLE_SECONDARY_SELECTION_BG, SLOT_KIND_ROLE },
    { "selection_bg", THEME_ROLE_SELECTION_BG, SLOT_KIND_ROLE },
    { "selection_fg", THEME_ROLE_SELECTION_FG, SLOT_KIND_ROLE },
    { "status_bg", THEME_ROLE_STATUS_FOCUSED_BG, SLOT_KIND_STATUS_BG },
    { "status_clock_bg", THEME_ROLE_STATUS_CLOCK_BG, SLOT_KIND_ROLE },
    { "status_clock_fg", THEME_ROLE_STATUS_CLOCK_FG, SLOT_KIND_ROLE },
    { "status_fg", THEME_ROLE_STATUS_FOCUSED_FG, SLOT_KIND_STATUS_FG },
    { "status_focused_bg", THEME_ROLE_STATUS_FOCUSED_BG, SLOT_KIND_ROLE },
    { "status_focused_fg", THEME_ROLE_STATUS_FOCUSED_FG, SLOT_KIND_ROLE },
    { "status_git", THEME_ROLE_STATUS_GIT_FG, SLOT_KIND_ROLE },
    { "status_mid_bg", THEME_ROLE_STATUS_MID_BG, SLOT_KIND_ROLE },
    { "status_mid_fg", THEME_ROLE_STATUS_MID_FG, SLOT_KIND_ROLE },
    { "status_symbol", THEME_ROLE_STATUS_SYMBOL_FG, SLOT_KIND_ROLE },
    { "status_unfocused_bg", THEME_ROLE_STATUS_UNFOCUSED_BG, SLOT_KIND_ROLE },
    { "status_unfocused_fg", THEME_ROLE_STATUS_UNFOCUSED_FG, SLOT_KIND_ROLE },
    { "string", THEME_ROLE_SYN_STRING, SLOT_KIND_ROLE },
    { "strong", THEME_ROLE_SYN_STRONG, SLOT_KIND_ROLE },
    { "tab_active_bg", THEME_ROLE_TAB_ACTIVE_BG, SLOT_KIND_ROLE },
    { "tab_active_fg", THEME_ROLE_TAB_ACTIVE_FG, SLOT_KIND_ROLE },
    { "tab_close", THEME_ROLE_TAB_CLOSE, SLOT_KIND_ROLE },
    { "tab_inactive_bg", THEME_ROLE_TAB_INACTIVE_BG, SLOT_KIND_ROLE },
    { "tab_inactive_fg", THEME_ROLE_TAB_INACTIVE_FG, SLOT_KIND_ROLE },
    { "tab_modified", THEME_ROLE_TAB_MODIFIED, SLOT_KIND_ROLE },
    { "tabline_bg", THEME_ROLE_TABLINE_BG, SLOT_KIND_ROLE },
    { "tabline_fg", THEME_ROLE_TABLINE_FG, SLOT_KIND_ROLE },
    { "tree_bg", THEME_ROLE_TREE_BG, SLOT_KIND_ROLE },
    { "tree_fg", THEME_ROLE_TREE_FG, SLOT_KIND_ROLE },
    { "tree_dir_fg", THEME_ROLE_TREE_DIR_FG, SLOT_KIND_ROLE },
    { "tree_file_fg", THEME_ROLE_TREE_FILE_FG, SLOT_KIND_ROLE },
    { "tree_selected_bg", THEME_ROLE_TREE_SELECTED_BG, SLOT_KIND_ROLE },
    { "tree_selected_fg", THEME_ROLE_TREE_SELECTED_FG, SLOT_KIND_ROLE },
    { "tree_open_fg", THEME_ROLE_TREE_OPEN_FG, SLOT_KIND_ROLE },
    { "tree_current_fg", THEME_ROLE_TREE_CURRENT_FG, SLOT_KIND_ROLE },
    { "tree_modified_fg", THEME_ROLE_TREE_MODIFIED_FG, SLOT_KIND_ROLE },
    { "tree_error_fg", THEME_ROLE_TREE_ERROR_FG, SLOT_KIND_ROLE },
    { "tree_warning_fg", THEME_ROLE_TREE_WARNING_FG, SLOT_KIND_ROLE },
    { "tree_guide_fg", THEME_ROLE_TREE_GUIDE_FG, SLOT_KIND_ROLE },
    { "type", THEME_ROLE_SYN_TYPE, SLOT_KIND_ROLE },
    { "variable", THEME_ROLE_SYN_VARIABLE, SLOT_KIND_ROLE },
};

static constexpr u32 SLOT_COUNT = static_cast(u32, sizeof(SLOT_TABLE) / sizeof(SLOT_TABLE[0]));

static const ThemePresetEntry PRESET_TABLE[] = {
    { "dark", PRESET_DARK },   { "default", PRESET_DEFAULT }, { "gruvbox", PRESET_GRUVBOX },
    { "light", PRESET_LIGHT }, { "nord", PRESET_NORD },       { "terminal", PRESET_TERMINAL },
};

static constexpr u32 PRESET_COUNT =
    static_cast(u32, sizeof(PRESET_TABLE) / sizeof(PRESET_TABLE[0]));

/**
 * converts a packed 24-bit RGB integer into a cell color.
 *
 * @param value packed RGB value with red in bits 16..23.
 * @return equivalent RGB cell color.
 */
[[nodiscard]] static CellColor rgb_from_hex(u32 value) {
    u8 red = narrow_u8((value >> 16) & 0xFFU);
    u8 green = narrow_u8((value >> 8) & 0xFFU);
    u8 blue = narrow_u8(value & 0xFFU);
    return color_rgb(red, green, blue);
}

/**
 * parses one ASCII hexadecimal digit into its numeric nibble value.
 *
 * @param digit ASCII byte to decode.
 * @param out_nibble non-null output receiving a value in 0..15.
 * @return true when digit is a valid hexadecimal character.
 */
[[nodiscard]] static bool hex_nibble(u8 digit, u8* out_nibble) {
    if (digit >= '0' && digit <= '9') {
        *out_nibble = narrow_u8(static_cast(u32, digit - '0'));
        return true;
    }
    if (digit >= 'a' && digit <= 'f') {
        *out_nibble = narrow_u8(static_cast(u32, digit - 'a' + 10));
        return true;
    }
    if (digit >= 'A' && digit <= 'F') {
        *out_nibble = narrow_u8(static_cast(u32, digit - 'A' + 10));
        return true;
    }
    return false;
}

/**
 * updates the focused status bar reverse attribute based on explicit color overrides.
 *
 * @param theme non-null theme handle to refresh.
 */
static void update_focused_attrs(Theme* theme) {
    const bool default_fg = color_is_default(theme->colors[THEME_ROLE_STATUS_FOCUSED_FG]);
    const bool default_bg = color_is_default(theme->colors[THEME_ROLE_STATUS_FOCUSED_BG]);
    if (default_fg && default_bg) {
        theme->status_focused_attrs = CELL_ATTR_REVERSE;
    } else {
        theme->status_focused_attrs = 0U;
    }
}

/**
 * applies a table of role-to-hex overrides onto a theme handle.
 *
 * @param theme non-null theme handle to update.
 * @param entries array of role color entries.
 * @param count number of entries in the array.
 */
static void apply_table(Theme* theme, const RoleHex* entries, u32 count) {
    for (u32 index = 0U; index < count; index += 1U) {
        theme->colors[entries[index].role] = rgb_from_hex(entries[index].value);
    }
}

/**
 * derives secondary UI and tree colors from core palette roles.
 *
 * @param theme non-null theme handle whose derived slots are populated.
 */
static void derive_ui_slots(Theme* theme) {
    CellColor* colors = theme->colors;
    colors[THEME_ROLE_TABLINE_BG] = colors[THEME_ROLE_STATUS_UNFOCUSED_BG];
    colors[THEME_ROLE_TABLINE_FG] = colors[THEME_ROLE_STATUS_UNFOCUSED_FG];
    colors[THEME_ROLE_TAB_ACTIVE_FG] = colors[THEME_ROLE_FG];
    colors[THEME_ROLE_TAB_ACTIVE_BG] = colors[THEME_ROLE_BG];
    colors[THEME_ROLE_TAB_INACTIVE_FG] = colors[THEME_ROLE_STATUS_UNFOCUSED_FG];
    colors[THEME_ROLE_TAB_INACTIVE_BG] = colors[THEME_ROLE_STATUS_UNFOCUSED_BG];
    colors[THEME_ROLE_TAB_MODIFIED] = colors[THEME_ROLE_DIAG_WARNING];
    colors[THEME_ROLE_TAB_CLOSE] = colors[THEME_ROLE_STATUS_UNFOCUSED_FG];
    colors[THEME_ROLE_CURSORLINE_BG] = colors[THEME_ROLE_SECONDARY_SELECTION_BG];
    colors[THEME_ROLE_INDENT_GUIDE_FG] = colors[THEME_ROLE_BORDER_FG];
    colors[THEME_ROLE_INLAY_HINT_FG] = colors[THEME_ROLE_SYN_COMMENT];
    colors[THEME_ROLE_INLAY_HINT_BG] = color_default();
    colors[THEME_ROLE_MODE_NORMAL_BG] = colors[THEME_ROLE_SYN_FUNCTION];
    colors[THEME_ROLE_MODE_INSERT_BG] = colors[THEME_ROLE_SYN_STRING];
    colors[THEME_ROLE_MODE_SELECT_BG] = colors[THEME_ROLE_SYN_KEYWORD];
    colors[THEME_ROLE_MODE_COMMAND_BG] = colors[THEME_ROLE_SYN_TYPE];
    colors[THEME_ROLE_MODE_FG] = colors[THEME_ROLE_CURSOR_FG];
    colors[THEME_ROLE_STATUS_MID_BG] = colors[THEME_ROLE_STATUS_UNFOCUSED_BG];
    colors[THEME_ROLE_STATUS_MID_FG] = colors[THEME_ROLE_STATUS_UNFOCUSED_FG];
    colors[THEME_ROLE_STATUS_GIT_FG] = colors[THEME_ROLE_SYN_KEYWORD];
    colors[THEME_ROLE_STATUS_SYMBOL_FG] = colors[THEME_ROLE_SYN_FUNCTION];
    colors[THEME_ROLE_STATUS_CLOCK_FG] = colors[THEME_ROLE_CURSOR_FG];
    colors[THEME_ROLE_STATUS_CLOCK_BG] = colors[THEME_ROLE_SYN_FUNCTION];
    colors[THEME_ROLE_MESSAGE_ERROR_FG] = colors[THEME_ROLE_DIAG_ERROR];
    colors[THEME_ROLE_GIT_ADD] = colors[THEME_ROLE_SYN_DIFF_ADD];
    colors[THEME_ROLE_GIT_CHANGE] = colors[THEME_ROLE_SYN_DIFF_HUNK];
    colors[THEME_ROLE_GIT_DELETE] = colors[THEME_ROLE_SYN_DIFF_DEL];
    colors[THEME_ROLE_TREE_BG] = colors[THEME_ROLE_BG];
    colors[THEME_ROLE_TREE_FG] = colors[THEME_ROLE_FG];
    colors[THEME_ROLE_TREE_DIR_FG] = colors[THEME_ROLE_SYN_TYPE];
    colors[THEME_ROLE_TREE_FILE_FG] = colors[THEME_ROLE_FG];
    colors[THEME_ROLE_TREE_SELECTED_BG] = colors[THEME_ROLE_SELECTION_BG];
    colors[THEME_ROLE_TREE_SELECTED_FG] = colors[THEME_ROLE_FG];
    colors[THEME_ROLE_TREE_OPEN_FG] = colors[THEME_ROLE_SYN_STRING];
    colors[THEME_ROLE_TREE_CURRENT_FG] = colors[THEME_ROLE_SYN_FUNCTION];
    colors[THEME_ROLE_TREE_MODIFIED_FG] = colors[THEME_ROLE_DIAG_WARNING];
    colors[THEME_ROLE_TREE_ERROR_FG] = colors[THEME_ROLE_DIAG_ERROR];
    colors[THEME_ROLE_TREE_WARNING_FG] = colors[THEME_ROLE_DIAG_WARNING];
    colors[THEME_ROLE_TREE_GUIDE_FG] = colors[THEME_ROLE_BORDER_FG];
}

/**
 * resets a theme to the base terminal palette before preset overrides.
 *
 * @param theme non-null theme handle to initialize.
 */
static void apply_base(Theme* theme) {
    memset(theme->colors, 0, sizeof(theme->colors));
    u32 count = static_cast(u32, sizeof(BASE_TERMINAL_HEX) / sizeof(BASE_TERMINAL_HEX[0]));
    apply_table(theme, BASE_TERMINAL_HEX, count);
    theme->status_focused_attrs = CELL_ATTR_REVERSE;
    theme->status_unfocused_attrs = 0U;
}

/**
 * loads a named override table on top of the base terminal palette and derives UI roles.
 *
 * @param theme non-null theme handle to update.
 * @param entries array of override role entries.
 * @param count number of entries in the array.
 */
static void apply_preset_table(Theme* theme, const RoleHex* entries, u32 count) {
    apply_base(theme);
    apply_table(theme, entries, count);
    derive_ui_slots(theme);
    update_focused_attrs(theme);
}

/**
 * allocates a theme initialized to the default warm palette.
 *
 * @param allocator valid allocator owning the theme handle.
 * @param out_theme non-null output receiving the created theme handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus theme_create(Allocator allocator, Theme** out_theme) {
    if (out_theme == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_theme = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    Theme* theme = nullptr;
    TRY(allocator_new(allocator, Theme, &theme));
    theme->allocator = allocator;
    theme_reset_default(theme);
    *out_theme = theme;
    return STATUS_OK;
}

/**
 * releases a theme handle back to its owning allocator.
 *
 * @param theme theme handle to destroy, or null for a no-op.
 */
void theme_destroy(Theme* theme) {
    if (theme == nullptr) {
        return;
    }
    Allocator allocator = theme->allocator;
    allocator_delete(allocator, Theme, theme);
}

/**
 * resets a theme to the default warm palette.
 *
 * @param theme non-null theme handle to update.
 */
void theme_reset_default(Theme* theme) {
    assert(theme != nullptr);
    apply_base(theme);
    u32 count = static_cast(u32, sizeof(PRESET_WARM_HEX) / sizeof(PRESET_WARM_HEX[0]));
    apply_table(theme, PRESET_WARM_HEX, count);
    theme->colors[THEME_ROLE_INLAY_HINT_BG] = color_default();
    theme->status_focused_attrs = 0U;
}

/**
 * resets a theme to the terminal-default palette with accent colors on top.
 *
 * @param theme non-null theme handle to update.
 */
void theme_reset_terminal(Theme* theme) {
    assert(theme != nullptr);
    apply_base(theme);
    derive_ui_slots(theme);
}

/**
 * returns the color assigned to a presentation role.
 *
 * @param theme theme handle to query, or null.
 * @param role presentation role identifier.
 * @return assigned cell color.
 */
[[nodiscard]] CellColor theme_role_color(const Theme* theme, ThemeRole role) {
    if (theme == nullptr || role >= THEME_ROLE_COUNT) {
        return color_default();
    }
    return theme->colors[role];
}

/**
 * assigns a color to a presentation role and refreshes derived status attributes.
 *
 * @param theme theme handle to update.
 * @param role presentation role identifier.
 * @param color new color value to store.
 */
void theme_set_role(Theme* theme, ThemeRole role, CellColor color) {
    if (theme == nullptr || role >= THEME_ROLE_COUNT) {
        return;
    }
    theme->colors[role] = color;
    if (role == THEME_ROLE_STATUS_FOCUSED_FG || role == THEME_ROLE_STATUS_FOCUSED_BG) {
        update_focused_attrs(theme);
    }
}

/**
 * returns cell attributes for the focused or unfocused status bar.
 *
 * @param theme theme handle to query, or null.
 * @param focused true for the focused window status bar.
 * @return bitmask of CELL_ATTR_* flags.
 */
[[nodiscard]] u8 theme_status_attrs(const Theme* theme, bool focused) {
    if (theme == nullptr) {
        return 0U;
    }
    if (focused) {
        return theme->status_focused_attrs;
    }
    return theme->status_unfocused_attrs;
}

/**
 * returns the foreground color for a syntax token kind.
 *
 * @param theme theme handle to query, or null.
 * @param kind syntax token category.
 * @return foreground cell color for the token.
 */
[[nodiscard]] CellColor theme_token_color(const Theme* theme, TokenKind kind) {
    if (theme == nullptr) {
        return color_default();
    }
    switch (kind) {
    case TOKEN_PLAIN:
        return color_default();
    case TOKEN_KEYWORD:
        return theme->colors[THEME_ROLE_SYN_KEYWORD];
    case TOKEN_TYPE:
        return theme->colors[THEME_ROLE_SYN_TYPE];
    case TOKEN_FUNCTION:
        return theme->colors[THEME_ROLE_SYN_FUNCTION];
    case TOKEN_STRING:
        return theme->colors[THEME_ROLE_SYN_STRING];
    case TOKEN_NUMBER:
        return theme->colors[THEME_ROLE_SYN_NUMBER];
    case TOKEN_COMMENT:
        return theme->colors[THEME_ROLE_SYN_COMMENT];
    case TOKEN_OPERATOR:
        return theme->colors[THEME_ROLE_SYN_OPERATOR];
    case TOKEN_CONSTANT:
        return theme->colors[THEME_ROLE_SYN_CONSTANT];
    case TOKEN_VARIABLE:
        return theme->colors[THEME_ROLE_SYN_VARIABLE];
    case TOKEN_PROPERTY:
        return theme->colors[THEME_ROLE_SYN_PROPERTY];
    case TOKEN_HEADING:
        return theme->colors[THEME_ROLE_SYN_HEADING];
    case TOKEN_EMPHASIS:
        return theme->colors[THEME_ROLE_SYN_EMPHASIS];
    case TOKEN_STRONG:
        return theme->colors[THEME_ROLE_SYN_STRONG];
    case TOKEN_LINK:
        return theme->colors[THEME_ROLE_SYN_LINK];
    case TOKEN_CODE:
        return theme->colors[THEME_ROLE_SYN_CODE];
    case TOKEN_DIFF_ADD:
        return theme->colors[THEME_ROLE_SYN_DIFF_ADD];
    case TOKEN_DIFF_DEL:
        return theme->colors[THEME_ROLE_SYN_DIFF_DEL];
    case TOKEN_DIFF_HUNK:
        return theme->colors[THEME_ROLE_SYN_DIFF_HUNK];
    case TOKEN_DIFF_HEADER:
        return theme->colors[THEME_ROLE_SYN_DIFF_HEADER];
    }
    return color_default();
}

/**
 * parses a color specification ("default" or "#RRGGBB") into a cell color.
 *
 * @param text slice containing the color specification.
 * @param out_color non-null output receiving the parsed color.
 * @return true when text is valid and parsed, false otherwise.
 */
[[nodiscard]] bool theme_parse_color(ByteSlice text, CellColor* out_color) {
    assert(out_color != nullptr);
    if (slice_eq(text, SLICE_LIT("default"))) {
        *out_color = color_default();
        return true;
    }
    if (text.len != 7U || text.ptr[0] != '#') {
        return false;
    }
    u8 digits[6] = { 0 };
    for (u32 index = 0U; index < 6U; index += 1U) {
        if (!hex_nibble(text.ptr[index + 1U], &digits[index])) {
            return false;
        }
    }
    u8 red = narrow_u8((static_cast(u32, digits[0]) << 4) | digits[1]);
    u8 green = narrow_u8((static_cast(u32, digits[2]) << 4) | digits[3]);
    u8 blue = narrow_u8((static_cast(u32, digits[4]) << 4) | digits[5]);
    *out_color = color_rgb(red, green, blue);
    return true;
}

/**
 * assigns a color by named slot or alias and updates derived status attributes.
 *
 * @param theme theme handle to update.
 * @param slot slot name or alias slice.
 * @param color new color value to assign.
 * @return true when the slot exists and is updated, false otherwise.
 */
[[nodiscard]] bool theme_set_slot(Theme* theme, ByteSlice slot, CellColor color) {
    assert(theme != nullptr);
    for (u32 index = 0U; index < SLOT_COUNT; index += 1U) {
        const ThemeSlotEntry* entry = &SLOT_TABLE[index];
        if (!slice_eq(slot, slice_from_cstr(entry->name))) {
            continue;
        }
        switch (entry->kind) {
        case SLOT_KIND_ROLE:
            theme_set_role(theme, entry->role, color);
            return true;
        case SLOT_KIND_STATUS_FG:
            theme_set_role(theme, THEME_ROLE_STATUS_FOCUSED_FG, color);
            theme_set_role(theme, THEME_ROLE_STATUS_UNFOCUSED_FG, color);
            return true;
        case SLOT_KIND_STATUS_BG:
            theme_set_role(theme, THEME_ROLE_STATUS_FOCUSED_BG, color);
            theme_set_role(theme, THEME_ROLE_STATUS_UNFOCUSED_BG, color);
            return true;
        }
    }
    return false;
}

/**
 * loads a named preset palette into an existing theme handle.
 *
 * @param theme theme handle to overwrite.
 * @param name preset name slice.
 * @return true when the preset exists and is loaded, false otherwise.
 */
[[nodiscard]] bool theme_load_preset(Theme* theme, ByteSlice name) {
    assert(theme != nullptr);
    for (u32 index = 0U; index < PRESET_COUNT; index += 1U) {
        if (!slice_eq(name, slice_from_cstr(PRESET_TABLE[index].name))) {
            continue;
        }
        switch (PRESET_TABLE[index].id) {
        case PRESET_DEFAULT:
            theme_reset_default(theme);
            return true;
        case PRESET_TERMINAL:
            theme_reset_terminal(theme);
            return true;
        case PRESET_DARK:
            apply_preset_table(
                theme, PRESET_DARK_HEX,
                static_cast(u32, sizeof(PRESET_DARK_HEX) / sizeof(PRESET_DARK_HEX[0]))
            );
            return true;
        case PRESET_GRUVBOX:
            apply_preset_table(
                theme, PRESET_GRUVBOX_HEX,
                static_cast(u32, sizeof(PRESET_GRUVBOX_HEX) / sizeof(PRESET_GRUVBOX_HEX[0]))
            );
            return true;
        case PRESET_NORD:
            apply_preset_table(
                theme, PRESET_NORD_HEX,
                static_cast(u32, sizeof(PRESET_NORD_HEX) / sizeof(PRESET_NORD_HEX[0]))
            );
            return true;
        case PRESET_LIGHT:
            apply_preset_table(
                theme, PRESET_LIGHT_HEX,
                static_cast(u32, sizeof(PRESET_LIGHT_HEX) / sizeof(PRESET_LIGHT_HEX[0]))
            );
            return true;
        }
    }
    return false;
}

/**
 * copies all colors and derived attributes from source into target.
 *
 * @param target non-null destination theme handle.
 * @param source non-null source theme handle.
 */
void theme_copy(Theme* target, const Theme* source) {
    assert(target != nullptr);
    assert(source != nullptr);
    memcpy(target->colors, source->colors, sizeof(target->colors));
    target->status_focused_attrs = source->status_focused_attrs;
    target->status_unfocused_attrs = source->status_unfocused_attrs;
}

/**
 * returns the total number of settable palette slot names and aliases.
 *
 * @return slot table entry count.
 */
[[nodiscard]] u32 theme_slot_count(void) {
    return SLOT_COUNT;
}

/**
 * returns the name of the palette slot at index.
 *
 * @param index zero-based index strictly less than theme_slot_count().
 * @return byte slice viewing the slot name.
 */
[[nodiscard]] ByteSlice theme_slot_name(u32 index) {
    assert(index < SLOT_COUNT);
    return slice_from_cstr(SLOT_TABLE[index].name);
}

/**
 * returns the total number of built-in theme presets.
 *
 * @return preset table entry count.
 */
[[nodiscard]] u32 theme_preset_count(void) {
    return PRESET_COUNT;
}

/**
 * returns the name of the built-in theme preset at index.
 *
 * @param index zero-based index strictly less than theme_preset_count().
 * @return byte slice viewing the preset name.
 */
[[nodiscard]] ByteSlice theme_preset_name(u32 index) {
    assert(index < PRESET_COUNT);
    return slice_from_cstr(PRESET_TABLE[index].name);
}
