/*
 * author: Walter Linhares
 * created: 2026-10-16
 * modified: 2026-12-10
 */
#include "editor/theme.h"

#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"

#include <assert.h>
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

constexpr uint32_t THEME_WARM_BG = 0x1B1511;
constexpr uint32_t THEME_WARM_FG = 0xD6C7B0;

constexpr uint32_t THEME_PICKER_FG = 0xE4E4EF;
constexpr uint32_t THEME_PICKER_BG = 0x1C1C26;
constexpr uint32_t THEME_PICKER_BORDER_FG = 0x5A5A70;
constexpr uint32_t THEME_PICKER_SEL_FG = 0xFFFFFF;
constexpr uint32_t THEME_PICKER_SEL_BG = 0x2E3F66;
constexpr uint32_t THEME_PICKER_MATCH_FG = 0xE5C07B;

constexpr uint32_t THEME_SYN_KEYWORD = 0xC678DD;
constexpr uint32_t THEME_SYN_TYPE = 0xE5C07B;
constexpr uint32_t THEME_SYN_FUNCTION = 0x61AFEF;
constexpr uint32_t THEME_SYN_STRING = 0x98C379;
constexpr uint32_t THEME_SYN_NUMBER = 0xD19A66;
constexpr uint32_t THEME_SYN_COMMENT = 0x6C7380;
constexpr uint32_t THEME_SYN_OPERATOR = 0x56B6C2;
constexpr uint32_t THEME_SYN_CONSTANT = 0xE06C75;
constexpr uint32_t THEME_SYN_VARIABLE = 0xD7BA7D;
constexpr uint32_t THEME_SYN_PROPERTY = 0x7FB4E0;
constexpr uint32_t THEME_SYN_HEADING = 0xF0A860;
constexpr uint32_t THEME_SYN_EMPHASIS = 0xC8A2C8;
constexpr uint32_t THEME_SYN_STRONG = 0xE9967A;
constexpr uint32_t THEME_SYN_LINK = 0x4FA6ED;
constexpr uint32_t THEME_SYN_CODE = 0x8FBC8F;
constexpr uint32_t THEME_SYN_DIFF_ADD = 0x98C379;
constexpr uint32_t THEME_SYN_DIFF_DEL = 0xE06C75;
constexpr uint32_t THEME_SYN_DIFF_HUNK = 0x56B6C2;
constexpr uint32_t THEME_SYN_DIFF_HEADER = 0xC678DD;
constexpr uint32_t THEME_DIAG_ERROR = 0xF7768E;
constexpr uint32_t THEME_DIAG_WARNING = 0xE0AF68;
constexpr uint32_t THEME_DIAG_INFO = 0x7DCFFF;
constexpr uint32_t THEME_DIAG_HINT = 0x9ECE6A;

typedef enum : uint8_t {
    SLOT_BG = 0,
    SLOT_FG,
    SLOT_GUTTER_FG,
    SLOT_GUTTER_BG,
    SLOT_GUTTER_ACTIVE_FG,
    SLOT_SEL_PRIMARY,
    SLOT_SELECTION_BG,
    SLOT_SELECTION_FG,
    SLOT_SEL_SECONDARY,
    SLOT_SECONDARY_SELECTION_BG,
    SLOT_SECONDARY_SELECTION_FG,
    SLOT_CURSOR,
    SLOT_CURSOR_BG,
    SLOT_CURSOR_FG,
    SLOT_CURSOR_SECONDARY,
    SLOT_SECONDARY_CURSOR_BG,
    SLOT_SECONDARY_CURSOR_FG,
    SLOT_STATUS_FG,
    SLOT_STATUS_BG,
    SLOT_STATUS_FOCUSED_FG,
    SLOT_STATUS_FOCUSED_BG,
    SLOT_STATUS_UNFOCUSED_FG,
    SLOT_STATUS_UNFOCUSED_BG,
    SLOT_BORDER,
    SLOT_BORDER_FG,
    SLOT_BORDER_BG,
    SLOT_COMMAND_FG,
    SLOT_COMMAND_BG,
    SLOT_PICKER_FG,
    SLOT_PICKER_BG,
    SLOT_PICKER_BORDER_FG,
    SLOT_PICKER_SEL_FG,
    SLOT_PICKER_SEL_BG,
    SLOT_PICKER_MATCH_FG,
    SLOT_KEYWORD,
    SLOT_TYPE,
    SLOT_FUNCTION,
    SLOT_STRING,
    SLOT_NUMBER,
    SLOT_COMMENT,
    SLOT_OPERATOR,
    SLOT_CONSTANT,
    SLOT_VARIABLE,
    SLOT_PROPERTY,
    SLOT_HEADING,
    SLOT_EMPHASIS,
    SLOT_STRONG,
    SLOT_LINK,
    SLOT_CODE,
    SLOT_DIFF_ADD,
    SLOT_DIFF_DEL,
    SLOT_DIFF_HUNK,
    SLOT_DIFF_HEADER,
    SLOT_DIAG_ERROR,
    SLOT_DIAG_WARNING,
    SLOT_DIAG_INFO,
    SLOT_DIAG_HINT,
    SLOT_GIT_ADD,
    SLOT_GIT_CHANGE,
    SLOT_GIT_DELETE,
    SLOT_TABLINE_BG,
    SLOT_TABLINE_FG,
    SLOT_TAB_ACTIVE_FG,
    SLOT_TAB_ACTIVE_BG,
    SLOT_TAB_INACTIVE_FG,
    SLOT_TAB_INACTIVE_BG,
    SLOT_TAB_MODIFIED,
    SLOT_TAB_CLOSE,
    SLOT_CURSORLINE_BG,
    SLOT_INDENT_GUIDE,
    SLOT_INLAY_HINT_FG,
    SLOT_INLAY_HINT_BG,
    SLOT_MODE_NORMAL,
    SLOT_MODE_INSERT,
    SLOT_MODE_SELECT,
    SLOT_MODE_COMMAND,
    SLOT_MODE_FG,
    SLOT_STATUS_MID_BG,
    SLOT_STATUS_MID_FG,
    SLOT_STATUS_GIT,
    SLOT_STATUS_SYMBOL,
    SLOT_STATUS_CLOCK_FG,
    SLOT_STATUS_CLOCK_BG,
    SLOT_MESSAGE_ERROR,
    SLOT_TREE_BG,
    SLOT_TREE_FG,
    SLOT_TREE_DIR_FG,
    SLOT_TREE_FILE_FG,
    SLOT_TREE_SELECTED_BG,
    SLOT_TREE_SELECTED_FG,
    SLOT_TREE_OPEN_FG,
    SLOT_TREE_CURRENT_FG,
    SLOT_TREE_MODIFIED_FG,
    SLOT_TREE_ERROR_FG,
    SLOT_TREE_WARNING_FG,
    SLOT_TREE_GUIDE_FG,
} ThemeSlotId;

typedef struct {
    const char* name;
    ThemeSlotId id;
} ThemeSlotEntry;

static const ThemeSlotEntry SLOT_TABLE[] = {
    { "bg", SLOT_BG },
    { "border", SLOT_BORDER },
    { "border_bg", SLOT_BORDER_BG },
    { "border_fg", SLOT_BORDER_FG },
    { "code", SLOT_CODE },
    { "command_bg", SLOT_COMMAND_BG },
    { "command_fg", SLOT_COMMAND_FG },
    { "comment", SLOT_COMMENT },
    { "constant", SLOT_CONSTANT },
    { "cursor", SLOT_CURSOR },
    { "cursor_bg", SLOT_CURSOR_BG },
    { "cursor_fg", SLOT_CURSOR_FG },
    { "cursor_secondary", SLOT_CURSOR_SECONDARY },
    { "cursorline_bg", SLOT_CURSORLINE_BG },
    { "diag_error", SLOT_DIAG_ERROR },
    { "diag_hint", SLOT_DIAG_HINT },
    { "diag_info", SLOT_DIAG_INFO },
    { "diag_warning", SLOT_DIAG_WARNING },
    { "diff_add", SLOT_DIFF_ADD },
    { "diff_del", SLOT_DIFF_DEL },
    { "diff_header", SLOT_DIFF_HEADER },
    { "diff_hunk", SLOT_DIFF_HUNK },
    { "emphasis", SLOT_EMPHASIS },
    { "fg", SLOT_FG },
    { "function", SLOT_FUNCTION },
    { "git_add", SLOT_GIT_ADD },
    { "git_change", SLOT_GIT_CHANGE },
    { "git_delete", SLOT_GIT_DELETE },
    { "gutter_active_fg", SLOT_GUTTER_ACTIVE_FG },
    { "gutter_bg", SLOT_GUTTER_BG },
    { "gutter_fg", SLOT_GUTTER_FG },
    { "heading", SLOT_HEADING },
    { "indent_guide", SLOT_INDENT_GUIDE },
    { "inlay_hint_bg", SLOT_INLAY_HINT_BG },
    { "inlay_hint_fg", SLOT_INLAY_HINT_FG },
    { "keyword", SLOT_KEYWORD },
    { "link", SLOT_LINK },
    { "message_error", SLOT_MESSAGE_ERROR },
    { "mode_command", SLOT_MODE_COMMAND },
    { "mode_fg", SLOT_MODE_FG },
    { "mode_insert", SLOT_MODE_INSERT },
    { "mode_normal", SLOT_MODE_NORMAL },
    { "mode_select", SLOT_MODE_SELECT },
    { "number", SLOT_NUMBER },
    { "operator", SLOT_OPERATOR },
    { "picker_bg", SLOT_PICKER_BG },
    { "picker_border_fg", SLOT_PICKER_BORDER_FG },
    { "picker_fg", SLOT_PICKER_FG },
    { "picker_match_fg", SLOT_PICKER_MATCH_FG },
    { "picker_sel_bg", SLOT_PICKER_SEL_BG },
    { "picker_sel_fg", SLOT_PICKER_SEL_FG },
    { "property", SLOT_PROPERTY },
    { "secondary_cursor_bg", SLOT_SECONDARY_CURSOR_BG },
    { "secondary_cursor_fg", SLOT_SECONDARY_CURSOR_FG },
    { "secondary_selection_bg", SLOT_SECONDARY_SELECTION_BG },
    { "secondary_selection_fg", SLOT_SECONDARY_SELECTION_FG },
    { "sel_primary", SLOT_SEL_PRIMARY },
    { "sel_secondary", SLOT_SEL_SECONDARY },
    { "selection_bg", SLOT_SELECTION_BG },
    { "selection_fg", SLOT_SELECTION_FG },
    { "status_bg", SLOT_STATUS_BG },
    { "status_clock_bg", SLOT_STATUS_CLOCK_BG },
    { "status_clock_fg", SLOT_STATUS_CLOCK_FG },
    { "status_fg", SLOT_STATUS_FG },
    { "status_focused_bg", SLOT_STATUS_FOCUSED_BG },
    { "status_focused_fg", SLOT_STATUS_FOCUSED_FG },
    { "status_git", SLOT_STATUS_GIT },
    { "status_mid_bg", SLOT_STATUS_MID_BG },
    { "status_mid_fg", SLOT_STATUS_MID_FG },
    { "status_symbol", SLOT_STATUS_SYMBOL },
    { "status_unfocused_bg", SLOT_STATUS_UNFOCUSED_BG },
    { "status_unfocused_fg", SLOT_STATUS_UNFOCUSED_FG },
    { "string", SLOT_STRING },
    { "strong", SLOT_STRONG },
    { "tab_active_bg", SLOT_TAB_ACTIVE_BG },
    { "tab_active_fg", SLOT_TAB_ACTIVE_FG },
    { "tab_close", SLOT_TAB_CLOSE },
    { "tab_inactive_bg", SLOT_TAB_INACTIVE_BG },
    { "tab_inactive_fg", SLOT_TAB_INACTIVE_FG },
    { "tab_modified", SLOT_TAB_MODIFIED },
    { "tabline_bg", SLOT_TABLINE_BG },
    { "tabline_fg", SLOT_TABLINE_FG },
    { "tree_bg", SLOT_TREE_BG },
    { "tree_fg", SLOT_TREE_FG },
    { "tree_dir_fg", SLOT_TREE_DIR_FG },
    { "tree_file_fg", SLOT_TREE_FILE_FG },
    { "tree_selected_bg", SLOT_TREE_SELECTED_BG },
    { "tree_selected_fg", SLOT_TREE_SELECTED_FG },
    { "tree_open_fg", SLOT_TREE_OPEN_FG },
    { "tree_current_fg", SLOT_TREE_CURRENT_FG },
    { "tree_modified_fg", SLOT_TREE_MODIFIED_FG },
    { "tree_error_fg", SLOT_TREE_ERROR_FG },
    { "tree_warning_fg", SLOT_TREE_WARNING_FG },
    { "tree_guide_fg", SLOT_TREE_GUIDE_FG },
    { "type", SLOT_TYPE },
    { "variable", SLOT_VARIABLE },
};

constexpr uint32_t SLOT_COUNT = (uint32_t)(sizeof(SLOT_TABLE) / sizeof(SLOT_TABLE[0]));

typedef enum : uint8_t {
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

static const ThemePresetEntry PRESET_TABLE[] = {
    { "dark", PRESET_DARK },   { "default", PRESET_DEFAULT }, { "gruvbox", PRESET_GRUVBOX },
    { "light", PRESET_LIGHT }, { "nord", PRESET_NORD },       { "terminal", PRESET_TERMINAL },
};

constexpr uint32_t PRESET_COUNT = (uint32_t)(sizeof(PRESET_TABLE) / sizeof(PRESET_TABLE[0]));

static CellColor rgb_from_hex(uint32_t hex) {
    return color_rgb(
        u8_from_u32((hex >> 16) & 0xFFU), u8_from_u32((hex >> 8) & 0xFFU), u8_from_u32(hex & 0xFFU)
    );
}

static bool hex_nibble(uint8_t ch, uint8_t* out) {
    if (ch >= '0' && ch <= '9') {
        *out = u8_from_u32((uint32_t)(ch - '0'));
        return true;
    }
    if (ch >= 'a' && ch <= 'f') {
        *out = u8_from_u32((uint32_t)(ch - 'a' + 10));
        return true;
    }
    if (ch >= 'A' && ch <= 'F') {
        *out = u8_from_u32((uint32_t)(ch - 'A' + 10));
        return true;
    }
    return false;
}

static void update_status_focused_attrs(Theme* theme) {
    if (color_is_default(theme->status_focused_fg) && color_is_default(theme->status_focused_bg)) {
        theme->status_focused_attrs = CELL_ATTR_REVERSE;
    } else {
        theme->status_focused_attrs = 0;
    }
}

static Theme base_terminal(void) {
    return (Theme){
        .fg = color_default(),
        .bg = color_default(),
        .gutter_fg = color_default(),
        .gutter_bg = color_default(),
        .gutter_active_fg = color_default(),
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
        .command_fg = color_default(),
        .command_bg = color_default(),
        .picker_fg = rgb_from_hex(THEME_PICKER_FG),
        .picker_bg = rgb_from_hex(THEME_PICKER_BG),
        .picker_border_fg = rgb_from_hex(THEME_PICKER_BORDER_FG),
        .picker_sel_fg = rgb_from_hex(THEME_PICKER_SEL_FG),
        .picker_sel_bg = rgb_from_hex(THEME_PICKER_SEL_BG),
        .picker_match_fg = rgb_from_hex(THEME_PICKER_MATCH_FG),
        .syn_keyword = rgb_from_hex(THEME_SYN_KEYWORD),
        .syn_type = rgb_from_hex(THEME_SYN_TYPE),
        .syn_function = rgb_from_hex(THEME_SYN_FUNCTION),
        .syn_string = rgb_from_hex(THEME_SYN_STRING),
        .syn_number = rgb_from_hex(THEME_SYN_NUMBER),
        .syn_comment = rgb_from_hex(THEME_SYN_COMMENT),
        .syn_operator = rgb_from_hex(THEME_SYN_OPERATOR),
        .syn_constant = rgb_from_hex(THEME_SYN_CONSTANT),
        .syn_variable = rgb_from_hex(THEME_SYN_VARIABLE),
        .syn_property = rgb_from_hex(THEME_SYN_PROPERTY),
        .syn_heading = rgb_from_hex(THEME_SYN_HEADING),
        .syn_emphasis = rgb_from_hex(THEME_SYN_EMPHASIS),
        .syn_strong = rgb_from_hex(THEME_SYN_STRONG),
        .syn_link = rgb_from_hex(THEME_SYN_LINK),
        .syn_code = rgb_from_hex(THEME_SYN_CODE),
        .syn_diff_add = rgb_from_hex(THEME_SYN_DIFF_ADD),
        .syn_diff_del = rgb_from_hex(THEME_SYN_DIFF_DEL),
        .syn_diff_hunk = rgb_from_hex(THEME_SYN_DIFF_HUNK),
        .syn_diff_header = rgb_from_hex(THEME_SYN_DIFF_HEADER),
        .diag_error = rgb_from_hex(THEME_DIAG_ERROR),
        .diag_warning = rgb_from_hex(THEME_DIAG_WARNING),
        .diag_info = rgb_from_hex(THEME_DIAG_INFO),
        .diag_hint = rgb_from_hex(THEME_DIAG_HINT),
        .status_focused_attrs = CELL_ATTR_REVERSE,
        .status_unfocused_attrs = 0,
    };
}

CellColor theme_token_color(const Theme* theme, TokenKind kind) {
    assert(theme != nullptr);
    switch (kind) {
    case TOKEN_PLAIN:
        return color_default();
    case TOKEN_KEYWORD:
        return theme->syn_keyword;
    case TOKEN_TYPE:
        return theme->syn_type;
    case TOKEN_FUNCTION:
        return theme->syn_function;
    case TOKEN_STRING:
        return theme->syn_string;
    case TOKEN_NUMBER:
        return theme->syn_number;
    case TOKEN_COMMENT:
        return theme->syn_comment;
    case TOKEN_OPERATOR:
        return theme->syn_operator;
    case TOKEN_CONSTANT:
        return theme->syn_constant;
    case TOKEN_VARIABLE:
        return theme->syn_variable;
    case TOKEN_PROPERTY:
        return theme->syn_property;
    case TOKEN_HEADING:
        return theme->syn_heading;
    case TOKEN_EMPHASIS:
        return theme->syn_emphasis;
    case TOKEN_STRONG:
        return theme->syn_strong;
    case TOKEN_LINK:
        return theme->syn_link;
    case TOKEN_CODE:
        return theme->syn_code;
    case TOKEN_DIFF_ADD:
        return theme->syn_diff_add;
    case TOKEN_DIFF_DEL:
        return theme->syn_diff_del;
    case TOKEN_DIFF_HUNK:
        return theme->syn_diff_hunk;
    case TOKEN_DIFF_HEADER:
        return theme->syn_diff_header;
    }
    return color_default();
}

bool theme_parse_color(ByteSlice text, CellColor* out) {
    assert(out != nullptr);
    if (slice_eq(text, slice_from_cstr("default"))) {
        *out = color_default();
        return true;
    }
    if (text.len != 7U || text.ptr[0] != '#') {
        return false;
    }
    uint8_t d[6] = { 0 };
    for (uint32_t i = 0; i < 6U; i += 1U) {
        if (!hex_nibble(text.ptr[i + 1U], &d[i])) {
            return false;
        }
    }
    uint8_t r = u8_from_u32(((uint32_t)d[0] << 4) | d[1]);
    uint8_t g = u8_from_u32(((uint32_t)d[2] << 4) | d[3]);
    uint8_t b = u8_from_u32(((uint32_t)d[4] << 4) | d[5]);
    *out = color_rgb(r, g, b);
    return true;
}

bool theme_set_slot(Theme* theme, ByteSlice slot, CellColor color) {
    assert(theme != nullptr);
    for (uint32_t i = 0; i < SLOT_COUNT; i += 1U) {
        if (!slice_eq(slot, slice_from_cstr(SLOT_TABLE[i].name))) {
            continue;
        }
        switch (SLOT_TABLE[i].id) {
        case SLOT_BG:
            theme->bg = color;
            return true;
        case SLOT_FG:
            theme->fg = color;
            return true;
        case SLOT_GUTTER_FG:
            theme->gutter_fg = color;
            return true;
        case SLOT_GUTTER_BG:
            theme->gutter_bg = color;
            return true;
        case SLOT_GUTTER_ACTIVE_FG:
            theme->gutter_active_fg = color;
            return true;
        case SLOT_SEL_PRIMARY:
        case SLOT_SELECTION_BG:
            theme->selection_bg = color;
            return true;
        case SLOT_SELECTION_FG:
            theme->selection_fg = color;
            return true;
        case SLOT_SEL_SECONDARY:
        case SLOT_SECONDARY_SELECTION_BG:
            theme->secondary_selection_bg = color;
            return true;
        case SLOT_SECONDARY_SELECTION_FG:
            theme->secondary_selection_fg = color;
            return true;
        case SLOT_CURSOR:
        case SLOT_CURSOR_BG:
            theme->cursor_bg = color;
            return true;
        case SLOT_CURSOR_FG:
            theme->cursor_fg = color;
            return true;
        case SLOT_CURSOR_SECONDARY:
        case SLOT_SECONDARY_CURSOR_BG:
            theme->secondary_cursor_bg = color;
            return true;
        case SLOT_SECONDARY_CURSOR_FG:
            theme->secondary_cursor_fg = color;
            return true;
        case SLOT_STATUS_FG:
            theme->status_focused_fg = color;
            theme->status_unfocused_fg = color;
            update_status_focused_attrs(theme);
            return true;
        case SLOT_STATUS_BG:
            theme->status_focused_bg = color;
            theme->status_unfocused_bg = color;
            update_status_focused_attrs(theme);
            return true;
        case SLOT_STATUS_FOCUSED_FG:
            theme->status_focused_fg = color;
            update_status_focused_attrs(theme);
            return true;
        case SLOT_STATUS_FOCUSED_BG:
            theme->status_focused_bg = color;
            update_status_focused_attrs(theme);
            return true;
        case SLOT_STATUS_UNFOCUSED_FG:
            theme->status_unfocused_fg = color;
            return true;
        case SLOT_STATUS_UNFOCUSED_BG:
            theme->status_unfocused_bg = color;
            return true;
        case SLOT_BORDER:
        case SLOT_BORDER_FG:
            theme->border_fg = color;
            return true;
        case SLOT_BORDER_BG:
            theme->border_bg = color;
            return true;
        case SLOT_COMMAND_FG:
            theme->command_fg = color;
            return true;
        case SLOT_COMMAND_BG:
            theme->command_bg = color;
            return true;
        case SLOT_PICKER_FG:
            theme->picker_fg = color;
            return true;
        case SLOT_PICKER_BG:
            theme->picker_bg = color;
            return true;
        case SLOT_PICKER_BORDER_FG:
            theme->picker_border_fg = color;
            return true;
        case SLOT_PICKER_SEL_FG:
            theme->picker_sel_fg = color;
            return true;
        case SLOT_PICKER_SEL_BG:
            theme->picker_sel_bg = color;
            return true;
        case SLOT_PICKER_MATCH_FG:
            theme->picker_match_fg = color;
            return true;
        case SLOT_KEYWORD:
            theme->syn_keyword = color;
            return true;
        case SLOT_TYPE:
            theme->syn_type = color;
            return true;
        case SLOT_FUNCTION:
            theme->syn_function = color;
            return true;
        case SLOT_STRING:
            theme->syn_string = color;
            return true;
        case SLOT_NUMBER:
            theme->syn_number = color;
            return true;
        case SLOT_COMMENT:
            theme->syn_comment = color;
            return true;
        case SLOT_OPERATOR:
            theme->syn_operator = color;
            return true;
        case SLOT_CONSTANT:
            theme->syn_constant = color;
            return true;
        case SLOT_VARIABLE:
            theme->syn_variable = color;
            return true;
        case SLOT_PROPERTY:
            theme->syn_property = color;
            return true;
        case SLOT_HEADING:
            theme->syn_heading = color;
            return true;
        case SLOT_EMPHASIS:
            theme->syn_emphasis = color;
            return true;
        case SLOT_STRONG:
            theme->syn_strong = color;
            return true;
        case SLOT_LINK:
            theme->syn_link = color;
            return true;
        case SLOT_CODE:
            theme->syn_code = color;
            return true;
        case SLOT_DIFF_ADD:
            theme->syn_diff_add = color;
            return true;
        case SLOT_DIFF_DEL:
            theme->syn_diff_del = color;
            return true;
        case SLOT_DIFF_HUNK:
            theme->syn_diff_hunk = color;
            return true;
        case SLOT_DIFF_HEADER:
            theme->syn_diff_header = color;
            return true;
        case SLOT_DIAG_ERROR:
            theme->diag_error = color;
            return true;
        case SLOT_DIAG_WARNING:
            theme->diag_warning = color;
            return true;
        case SLOT_DIAG_INFO:
            theme->diag_info = color;
            return true;
        case SLOT_DIAG_HINT:
            theme->diag_hint = color;
            return true;
        case SLOT_GIT_ADD:
            theme->git_add = color;
            return true;
        case SLOT_GIT_CHANGE:
            theme->git_change = color;
            return true;
        case SLOT_GIT_DELETE:
            theme->git_delete = color;
            return true;
        case SLOT_TABLINE_BG:
            theme->tabline_bg = color;
            return true;
        case SLOT_TABLINE_FG:
            theme->tabline_fg = color;
            return true;
        case SLOT_TAB_ACTIVE_FG:
            theme->tab_active_fg = color;
            return true;
        case SLOT_TAB_ACTIVE_BG:
            theme->tab_active_bg = color;
            return true;
        case SLOT_TAB_INACTIVE_FG:
            theme->tab_inactive_fg = color;
            return true;
        case SLOT_TAB_INACTIVE_BG:
            theme->tab_inactive_bg = color;
            return true;
        case SLOT_TAB_MODIFIED:
            theme->tab_modified = color;
            return true;
        case SLOT_TAB_CLOSE:
            theme->tab_close = color;
            return true;
        case SLOT_CURSORLINE_BG:
            theme->cursorline_bg = color;
            return true;
        case SLOT_INDENT_GUIDE:
            theme->indent_guide_fg = color;
            return true;
        case SLOT_INLAY_HINT_FG:
            theme->inlay_hint_fg = color;
            return true;
        case SLOT_INLAY_HINT_BG:
            theme->inlay_hint_bg = color;
            return true;
        case SLOT_MODE_NORMAL:
            theme->mode_normal_bg = color;
            return true;
        case SLOT_MODE_INSERT:
            theme->mode_insert_bg = color;
            return true;
        case SLOT_MODE_SELECT:
            theme->mode_select_bg = color;
            return true;
        case SLOT_MODE_COMMAND:
            theme->mode_command_bg = color;
            return true;
        case SLOT_MODE_FG:
            theme->mode_fg = color;
            return true;
        case SLOT_STATUS_MID_BG:
            theme->status_mid_bg = color;
            return true;
        case SLOT_STATUS_MID_FG:
            theme->status_mid_fg = color;
            return true;
        case SLOT_STATUS_GIT:
            theme->status_git_fg = color;
            return true;
        case SLOT_STATUS_SYMBOL:
            theme->status_symbol_fg = color;
            return true;
        case SLOT_STATUS_CLOCK_FG:
            theme->status_clock_fg = color;
            return true;
        case SLOT_STATUS_CLOCK_BG:
            theme->status_clock_bg = color;
            return true;
        case SLOT_MESSAGE_ERROR:
            theme->message_error_fg = color;
            return true;
        case SLOT_TREE_BG:
            theme->tree_bg = color;
            return true;
        case SLOT_TREE_FG:
            theme->tree_fg = color;
            return true;
        case SLOT_TREE_DIR_FG:
            theme->tree_dir_fg = color;
            return true;
        case SLOT_TREE_FILE_FG:
            theme->tree_file_fg = color;
            return true;
        case SLOT_TREE_SELECTED_BG:
            theme->tree_selected_bg = color;
            return true;
        case SLOT_TREE_SELECTED_FG:
            theme->tree_selected_fg = color;
            return true;
        case SLOT_TREE_OPEN_FG:
            theme->tree_open_fg = color;
            return true;
        case SLOT_TREE_CURRENT_FG:
            theme->tree_current_fg = color;
            return true;
        case SLOT_TREE_MODIFIED_FG:
            theme->tree_modified_fg = color;
            return true;
        case SLOT_TREE_ERROR_FG:
            theme->tree_error_fg = color;
            return true;
        case SLOT_TREE_WARNING_FG:
            theme->tree_warning_fg = color;
            return true;
        case SLOT_TREE_GUIDE_FG:
            theme->tree_guide_fg = color;
            return true;
        }
    }
    return false;
}

static void derive_ui_slots(Theme* t) {
    t->tabline_bg = t->status_unfocused_bg;
    t->tabline_fg = t->status_unfocused_fg;
    t->tab_active_fg = t->fg;
    t->tab_active_bg = t->bg;
    t->tab_inactive_fg = t->status_unfocused_fg;
    t->tab_inactive_bg = t->status_unfocused_bg;
    t->tab_modified = t->diag_warning;
    t->tab_close = t->status_unfocused_fg;
    t->cursorline_bg = t->secondary_selection_bg;
    t->indent_guide_fg = t->border_fg;
    t->inlay_hint_fg = t->syn_comment;
    t->inlay_hint_bg = color_default();
    t->mode_normal_bg = t->syn_function;
    t->mode_insert_bg = t->syn_string;
    t->mode_select_bg = t->syn_keyword;
    t->mode_command_bg = t->syn_type;
    t->mode_fg = t->cursor_fg;
    t->status_mid_bg = t->status_unfocused_bg;
    t->status_mid_fg = t->status_unfocused_fg;
    t->status_git_fg = t->syn_keyword;
    t->status_symbol_fg = t->syn_function;
    t->status_clock_fg = t->cursor_fg;
    t->status_clock_bg = t->syn_function;
    t->message_error_fg = t->diag_error;
    t->git_add = t->syn_diff_add;
    t->git_change = t->syn_diff_hunk;
    t->git_delete = t->syn_diff_del;
    t->tree_bg = t->bg;
    t->tree_fg = t->fg;
    t->tree_dir_fg = t->syn_type;
    t->tree_file_fg = t->fg;
    t->tree_selected_bg = t->selection_bg;
    t->tree_selected_fg = t->fg;
    t->tree_open_fg = t->syn_string;
    t->tree_current_fg = t->syn_function;
    t->tree_modified_fg = t->diag_warning;
    t->tree_error_fg = t->diag_error;
    t->tree_warning_fg = t->diag_warning;
    t->tree_guide_fg = t->border_fg;
}

Theme theme_terminal(void) {
    Theme t = base_terminal();
    derive_ui_slots(&t);
    return t;
}

static Theme preset_dark(void) {
    Theme t = base_terminal();
    t.fg = rgb_from_hex(0xE4E4E7);
    t.bg = rgb_from_hex(0x18181B);
    t.gutter_fg = rgb_from_hex(0x71717A);
    t.gutter_bg = rgb_from_hex(0x18181B);
    t.gutter_active_fg = rgb_from_hex(0xE4E4E7);
    t.selection_bg = rgb_from_hex(0x3F3F46);
    t.secondary_selection_bg = rgb_from_hex(0x27272A);
    t.cursor_fg = rgb_from_hex(0x18181B);
    t.cursor_bg = rgb_from_hex(0xF4F4F5);
    t.secondary_cursor_fg = rgb_from_hex(0x18181B);
    t.secondary_cursor_bg = rgb_from_hex(0xF59E0B);
    t.status_focused_fg = rgb_from_hex(0xF4F4F5);
    t.status_focused_bg = rgb_from_hex(0x27272A);
    t.status_unfocused_fg = rgb_from_hex(0xA1A1AA);
    t.status_unfocused_bg = rgb_from_hex(0x1F1F23);
    t.status_focused_attrs = 0;
    t.border_fg = rgb_from_hex(0x3F3F46);
    t.border_bg = rgb_from_hex(0x18181B);
    t.command_fg = rgb_from_hex(0xF4F4F5);
    t.command_bg = rgb_from_hex(0x18181B);
    derive_ui_slots(&t);
    return t;
}

static Theme preset_gruvbox(void) {
    Theme t = base_terminal();
    t.fg = rgb_from_hex(0xEBDBB2);
    t.bg = rgb_from_hex(0x282828);
    t.gutter_fg = rgb_from_hex(0x7C6F64);
    t.gutter_bg = rgb_from_hex(0x282828);
    t.gutter_active_fg = rgb_from_hex(0xFABD2F);
    t.selection_bg = rgb_from_hex(0x504945);
    t.secondary_selection_bg = rgb_from_hex(0x3C3836);
    t.cursor_fg = rgb_from_hex(0x282828);
    t.cursor_bg = rgb_from_hex(0xEBDBB2);
    t.secondary_cursor_fg = rgb_from_hex(0x282828);
    t.secondary_cursor_bg = rgb_from_hex(0xFE8019);
    t.status_focused_fg = rgb_from_hex(0xEBDBB2);
    t.status_focused_bg = rgb_from_hex(0x3C3836);
    t.status_unfocused_fg = rgb_from_hex(0xA89984);
    t.status_unfocused_bg = rgb_from_hex(0x32302F);
    t.status_focused_attrs = 0;
    t.border_fg = rgb_from_hex(0x504945);
    t.border_bg = rgb_from_hex(0x282828);
    t.command_fg = rgb_from_hex(0xEBDBB2);
    t.command_bg = rgb_from_hex(0x282828);
    t.picker_fg = rgb_from_hex(0xEBDBB2);
    t.picker_bg = rgb_from_hex(0x32302F);
    t.picker_border_fg = rgb_from_hex(0x665C54);
    t.picker_sel_fg = rgb_from_hex(0xFBF1C7);
    t.picker_sel_bg = rgb_from_hex(0x504945);
    t.picker_match_fg = rgb_from_hex(0xFABD2F);
    t.syn_keyword = rgb_from_hex(0xFB4934);
    t.syn_type = rgb_from_hex(0xFABD2F);
    t.syn_function = rgb_from_hex(0xB8BB26);
    t.syn_string = rgb_from_hex(0xB8BB26);
    t.syn_number = rgb_from_hex(0xD3869B);
    t.syn_comment = rgb_from_hex(0x928374);
    t.syn_operator = rgb_from_hex(0x8EC07C);
    t.syn_constant = rgb_from_hex(0xD3869B);
    t.syn_variable = rgb_from_hex(0xFE8019);
    t.syn_property = rgb_from_hex(0x83A598);
    t.syn_heading = rgb_from_hex(0xFABD2F);
    t.syn_emphasis = rgb_from_hex(0xD3869B);
    t.syn_strong = rgb_from_hex(0xFE8019);
    t.syn_link = rgb_from_hex(0x83A598);
    t.syn_code = rgb_from_hex(0xB8BB26);
    t.syn_diff_add = rgb_from_hex(0xB8BB26);
    t.syn_diff_del = rgb_from_hex(0xFB4934);
    t.syn_diff_hunk = rgb_from_hex(0x8EC07C);
    t.syn_diff_header = rgb_from_hex(0xD3869B);
    derive_ui_slots(&t);
    return t;
}

static Theme preset_nord(void) {
    Theme t = base_terminal();
    t.fg = rgb_from_hex(0xECEFF4);
    t.bg = rgb_from_hex(0x2E3440);
    t.gutter_fg = rgb_from_hex(0x616E88);
    t.gutter_bg = rgb_from_hex(0x2E3440);
    t.gutter_active_fg = rgb_from_hex(0x88C0D0);
    t.selection_bg = rgb_from_hex(0x434C5E);
    t.secondary_selection_bg = rgb_from_hex(0x3B4252);
    t.cursor_fg = rgb_from_hex(0x2E3440);
    t.cursor_bg = rgb_from_hex(0xD8DEE9);
    t.secondary_cursor_fg = rgb_from_hex(0x2E3440);
    t.secondary_cursor_bg = rgb_from_hex(0xEBCB8B);
    t.status_focused_fg = rgb_from_hex(0xECEFF4);
    t.status_focused_bg = rgb_from_hex(0x3B4252);
    t.status_unfocused_fg = rgb_from_hex(0x9AA5BA);
    t.status_unfocused_bg = rgb_from_hex(0x343B49);
    t.status_focused_attrs = 0;
    t.border_fg = rgb_from_hex(0x4C566A);
    t.border_bg = rgb_from_hex(0x2E3440);
    t.command_fg = rgb_from_hex(0xECEFF4);
    t.command_bg = rgb_from_hex(0x2E3440);
    t.picker_fg = rgb_from_hex(0xECEFF4);
    t.picker_bg = rgb_from_hex(0x3B4252);
    t.picker_border_fg = rgb_from_hex(0x4C566A);
    t.picker_sel_fg = rgb_from_hex(0xECEFF4);
    t.picker_sel_bg = rgb_from_hex(0x4C566A);
    t.picker_match_fg = rgb_from_hex(0x88C0D0);
    t.syn_keyword = rgb_from_hex(0x81A1C1);
    t.syn_type = rgb_from_hex(0x8FBCBB);
    t.syn_function = rgb_from_hex(0x88C0D0);
    t.syn_string = rgb_from_hex(0xA3BE8C);
    t.syn_number = rgb_from_hex(0xB48EAD);
    t.syn_comment = rgb_from_hex(0x616E88);
    t.syn_operator = rgb_from_hex(0x81A1C1);
    t.syn_constant = rgb_from_hex(0xB48EAD);
    t.syn_variable = rgb_from_hex(0xD08770);
    t.syn_property = rgb_from_hex(0x88C0D0);
    t.syn_heading = rgb_from_hex(0xEBCB8B);
    t.syn_emphasis = rgb_from_hex(0xB48EAD);
    t.syn_strong = rgb_from_hex(0xD08770);
    t.syn_link = rgb_from_hex(0x81A1C1);
    t.syn_code = rgb_from_hex(0xA3BE8C);
    t.syn_diff_add = rgb_from_hex(0xA3BE8C);
    t.syn_diff_del = rgb_from_hex(0xBF616A);
    t.syn_diff_hunk = rgb_from_hex(0x88C0D0);
    t.syn_diff_header = rgb_from_hex(0xB48EAD);
    derive_ui_slots(&t);
    return t;
}

static Theme preset_light(void) {
    Theme t = base_terminal();
    t.fg = rgb_from_hex(0x1E293B);
    t.bg = rgb_from_hex(0xF8FAFC);
    t.gutter_fg = rgb_from_hex(0x94A3B8);
    t.gutter_bg = rgb_from_hex(0xF8FAFC);
    t.gutter_active_fg = rgb_from_hex(0x0F172A);
    t.selection_bg = rgb_from_hex(0xCBD5E1);
    t.secondary_selection_bg = rgb_from_hex(0xE2E8F0);
    t.cursor_fg = rgb_from_hex(0xF8FAFC);
    t.cursor_bg = rgb_from_hex(0x0F172A);
    t.secondary_cursor_fg = rgb_from_hex(0x0F172A);
    t.secondary_cursor_bg = rgb_from_hex(0xF59E0B);
    t.status_focused_fg = rgb_from_hex(0x0F172A);
    t.status_focused_bg = rgb_from_hex(0xE2E8F0);
    t.status_unfocused_fg = rgb_from_hex(0x64748B);
    t.status_unfocused_bg = rgb_from_hex(0xF1F5F9);
    t.status_focused_attrs = 0;
    t.border_fg = rgb_from_hex(0xCBD5E1);
    t.border_bg = rgb_from_hex(0xF8FAFC);
    t.command_fg = rgb_from_hex(0x0F172A);
    t.command_bg = rgb_from_hex(0xF8FAFC);
    t.picker_fg = rgb_from_hex(0x0F172A);
    t.picker_bg = rgb_from_hex(0xF1F5F9);
    t.picker_border_fg = rgb_from_hex(0x94A3B8);
    t.picker_sel_fg = rgb_from_hex(0x0F172A);
    t.picker_sel_bg = rgb_from_hex(0xCBD5E1);
    t.picker_match_fg = rgb_from_hex(0x2563EB);
    t.syn_keyword = rgb_from_hex(0x7C3AED);
    t.syn_type = rgb_from_hex(0xB45309);
    t.syn_function = rgb_from_hex(0x2563EB);
    t.syn_string = rgb_from_hex(0x15803D);
    t.syn_number = rgb_from_hex(0xC2410C);
    t.syn_comment = rgb_from_hex(0x64748B);
    t.syn_operator = rgb_from_hex(0x0891B2);
    t.syn_constant = rgb_from_hex(0xDC2626);
    t.syn_variable = rgb_from_hex(0xBE185D);
    t.syn_property = rgb_from_hex(0x1D4ED8);
    t.syn_heading = rgb_from_hex(0x9A3412);
    t.syn_emphasis = rgb_from_hex(0x6D28D9);
    t.syn_strong = rgb_from_hex(0xC2410C);
    t.syn_link = rgb_from_hex(0x2563EB);
    t.syn_code = rgb_from_hex(0x15803D);
    t.syn_diff_add = rgb_from_hex(0x15803D);
    t.syn_diff_del = rgb_from_hex(0xDC2626);
    t.syn_diff_hunk = rgb_from_hex(0x0891B2);
    t.syn_diff_header = rgb_from_hex(0x7C3AED);
    t.diag_error = rgb_from_hex(0xDC2626);
    t.diag_warning = rgb_from_hex(0xB45309);
    t.diag_info = rgb_from_hex(0x0369A1);
    t.diag_hint = rgb_from_hex(0x15803D);
    derive_ui_slots(&t);
    return t;
}

static Theme theme_warm(void) {
    Theme t = base_terminal();
    t.fg = rgb_from_hex(THEME_WARM_FG);
    t.bg = rgb_from_hex(THEME_WARM_BG);
    t.gutter_fg = rgb_from_hex(0x6B5B4D);
    t.gutter_bg = rgb_from_hex(THEME_WARM_BG);
    t.gutter_active_fg = rgb_from_hex(0xF0A050);
    t.selection_bg = rgb_from_hex(0x45352A);
    t.secondary_selection_bg = rgb_from_hex(0x33281F);
    t.cursor_fg = rgb_from_hex(THEME_WARM_BG);
    t.cursor_bg = rgb_from_hex(0xE8933F);
    t.secondary_cursor_fg = rgb_from_hex(THEME_WARM_BG);
    t.secondary_cursor_bg = rgb_from_hex(0xC9A66B);
    t.status_focused_fg = rgb_from_hex(THEME_WARM_FG);
    t.status_focused_bg = rgb_from_hex(0x1F1814);
    t.status_unfocused_fg = rgb_from_hex(0x7D6C5C);
    t.status_unfocused_bg = rgb_from_hex(0x181210);
    t.status_focused_attrs = 0;
    t.border_fg = rgb_from_hex(0x3A2E25);
    t.border_bg = rgb_from_hex(THEME_WARM_BG);
    t.command_fg = rgb_from_hex(THEME_WARM_FG);
    t.command_bg = rgb_from_hex(THEME_WARM_BG);
    t.picker_fg = rgb_from_hex(THEME_WARM_FG);
    t.picker_bg = rgb_from_hex(0x241C16);
    t.picker_border_fg = rgb_from_hex(0x5A4A3C);
    t.picker_sel_fg = rgb_from_hex(0xFFF1DC);
    t.picker_sel_bg = rgb_from_hex(0x45352A);
    t.picker_match_fg = rgb_from_hex(0xF0A050);
    t.syn_keyword = rgb_from_hex(0xE5833E);
    t.syn_type = rgb_from_hex(0x8CA9C4);
    t.syn_function = rgb_from_hex(0xE8D5B5);
    t.syn_string = rgb_from_hex(0xD9A66B);
    t.syn_number = rgb_from_hex(0xE58F4A);
    t.syn_comment = rgb_from_hex(0x7C6B5C);
    t.syn_operator = rgb_from_hex(0xC49A6C);
    t.syn_constant = rgb_from_hex(0xE5A15C);
    t.syn_variable = rgb_from_hex(THEME_WARM_FG);
    t.syn_property = rgb_from_hex(0xC8B28C);
    t.syn_heading = rgb_from_hex(0xF0A050);
    t.syn_emphasis = rgb_from_hex(0xD4A5A5);
    t.syn_strong = rgb_from_hex(0xE9967A);
    t.syn_link = rgb_from_hex(0x7AA2C8);
    t.syn_code = rgb_from_hex(0xA8B58A);
    t.syn_diff_add = rgb_from_hex(0x9CB36B);
    t.syn_diff_del = rgb_from_hex(0xD9654F);
    t.syn_diff_hunk = rgb_from_hex(0x7AA2C8);
    t.syn_diff_header = rgb_from_hex(0xE5833E);
    t.diag_error = rgb_from_hex(0xE06C5A);
    t.diag_warning = rgb_from_hex(0xE5A53E);
    t.diag_info = rgb_from_hex(0x7AA2C8);
    t.diag_hint = rgb_from_hex(0x9CB36B);
    t.tabline_bg = rgb_from_hex(0x15100D);
    t.tabline_fg = rgb_from_hex(0x7D6C5C);
    t.tab_active_fg = rgb_from_hex(0xF2B46E);
    t.tab_active_bg = rgb_from_hex(THEME_WARM_BG);
    t.tab_inactive_fg = rgb_from_hex(0x7D6C5C);
    t.tab_inactive_bg = rgb_from_hex(0x15100D);
    t.tab_modified = rgb_from_hex(0xE5A53E);
    t.tab_close = rgb_from_hex(0xE5833E);
    t.cursorline_bg = rgb_from_hex(0x261D17);
    t.indent_guide_fg = rgb_from_hex(0x3B2F25);
    t.inlay_hint_fg = rgb_from_hex(0x7A6A5B);
    t.inlay_hint_bg = color_default();
    t.mode_normal_bg = rgb_from_hex(0xE5833E);
    t.mode_insert_bg = rgb_from_hex(0x9CB36B);
    t.mode_select_bg = rgb_from_hex(0x8CA9C4);
    t.mode_command_bg = rgb_from_hex(0xD9A66B);
    t.mode_fg = rgb_from_hex(THEME_WARM_BG);
    t.status_mid_bg = rgb_from_hex(0x2C221B);
    t.status_mid_fg = rgb_from_hex(0xC9B79C);
    t.status_git_fg = rgb_from_hex(0xE5833E);
    t.status_symbol_fg = rgb_from_hex(0xE8D5B5);
    t.status_clock_fg = rgb_from_hex(THEME_WARM_BG);
    t.status_clock_bg = rgb_from_hex(0x8CA9C4);
    t.message_error_fg = rgb_from_hex(0xF07A66);
    t.tree_bg = rgb_from_hex(0x181210);
    t.tree_fg = rgb_from_hex(0xC9B79C);
    t.tree_dir_fg = rgb_from_hex(0x8CA9C4);
    t.tree_file_fg = rgb_from_hex(0xC9B79C);
    t.tree_selected_bg = rgb_from_hex(0x33281F);
    t.tree_selected_fg = rgb_from_hex(0xFFF1DC);
    t.tree_open_fg = rgb_from_hex(0xD9A66B);
    t.tree_current_fg = rgb_from_hex(0xF2B46E);
    t.tree_modified_fg = rgb_from_hex(0xE5A53E);
    t.tree_error_fg = rgb_from_hex(0xE06C5A);
    t.tree_warning_fg = rgb_from_hex(0xE5A53E);
    t.tree_guide_fg = rgb_from_hex(0x3B2F25);
    t.git_add = rgb_from_hex(0x9CB36B);
    t.git_change = rgb_from_hex(0x7AA2C8);
    t.git_delete = rgb_from_hex(0xD9654F);
    return t;
}

Theme theme_default(void) {
    return theme_warm();
}

bool theme_preset(ByteSlice name, Theme* out) {
    assert(out != nullptr);
    for (uint32_t i = 0; i < PRESET_COUNT; i += 1U) {
        if (!slice_eq(name, slice_from_cstr(PRESET_TABLE[i].name))) {
            continue;
        }
        switch (PRESET_TABLE[i].id) {
        case PRESET_DEFAULT:
            *out = theme_default();
            return true;
        case PRESET_TERMINAL:
            *out = theme_terminal();
            return true;
        case PRESET_DARK:
            *out = preset_dark();
            return true;
        case PRESET_GRUVBOX:
            *out = preset_gruvbox();
            return true;
        case PRESET_NORD:
            *out = preset_nord();
            return true;
        case PRESET_LIGHT:
            *out = preset_light();
            return true;
        }
    }
    return false;
}

uint32_t theme_slot_count(void) {
    return SLOT_COUNT;
}

ByteSlice theme_slot_name(uint32_t index) {
    assert(index < SLOT_COUNT);
    return slice_from_cstr(SLOT_TABLE[index].name);
}

uint32_t theme_preset_count(void) {
    return PRESET_COUNT;
}

ByteSlice theme_preset_name(uint32_t index) {
    assert(index < PRESET_COUNT);
    return slice_from_cstr(PRESET_TABLE[index].name);
}
