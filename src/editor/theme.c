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
    { "gutter_active_fg", SLOT_GUTTER_ACTIVE_FG },
    { "gutter_bg", SLOT_GUTTER_BG },
    { "gutter_fg", SLOT_GUTTER_FG },
    { "heading", SLOT_HEADING },
    { "keyword", SLOT_KEYWORD },
    { "link", SLOT_LINK },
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
    { "status_fg", SLOT_STATUS_FG },
    { "status_focused_bg", SLOT_STATUS_FOCUSED_BG },
    { "status_focused_fg", SLOT_STATUS_FOCUSED_FG },
    { "status_unfocused_bg", SLOT_STATUS_UNFOCUSED_BG },
    { "status_unfocused_fg", SLOT_STATUS_UNFOCUSED_FG },
    { "string", SLOT_STRING },
    { "strong", SLOT_STRONG },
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
} ThemePresetId;

typedef struct {
    const char* name;
    ThemePresetId id;
} ThemePresetEntry;

static const ThemePresetEntry PRESET_TABLE[] = {
    { "dark", PRESET_DARK },
    { "default", PRESET_DEFAULT },
    { "gruvbox", PRESET_GRUVBOX },
    { "light", PRESET_LIGHT },
    { "nord", PRESET_NORD },
};

constexpr uint32_t PRESET_COUNT = (uint32_t)(sizeof(PRESET_TABLE) / sizeof(PRESET_TABLE[0]));

static CellColor rgb_from_hex(uint32_t hex) {
    return color_rgb(
        u8_from_u32((hex >> 16) & 0xFFU),
        u8_from_u32((hex >> 8) & 0xFFU),
        u8_from_u32(hex & 0xFFU)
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
    if (color_is_default(theme->status_focused_fg)
        && color_is_default(theme->status_focused_bg)) {
        theme->status_focused_attrs = CELL_ATTR_REVERSE;
    } else {
        theme->status_focused_attrs = 0;
    }
}

Theme theme_default(void) {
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
        }
    }
    return false;
}

static Theme preset_dark(void) {
    Theme t = theme_default();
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
    return t;
}

static Theme preset_gruvbox(void) {
    Theme t = theme_default();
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
    return t;
}

static Theme preset_nord(void) {
    Theme t = theme_default();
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
    return t;
}

static Theme preset_light(void) {
    Theme t = theme_default();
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
    return t;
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
