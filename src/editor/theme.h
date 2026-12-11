/*
 * author: Walter Linhares
 * created: 2026-10-16
 * modified: 2026-12-10
 */
#pragma once

#include "core/slice.h"
#include "syntax/lex.h"
#include "term/grid.h"

#include <stdint.h>

typedef struct {
    CellColor fg;
    CellColor bg;
    CellColor gutter_fg;
    CellColor gutter_bg;
    CellColor gutter_active_fg;
    CellColor selection_fg;
    CellColor selection_bg;
    CellColor secondary_selection_fg;
    CellColor secondary_selection_bg;
    CellColor cursor_fg;
    CellColor cursor_bg;
    CellColor secondary_cursor_fg;
    CellColor secondary_cursor_bg;
    CellColor status_focused_fg;
    CellColor status_focused_bg;
    CellColor status_unfocused_fg;
    CellColor status_unfocused_bg;
    CellColor border_fg;
    CellColor border_bg;
    CellColor command_fg;
    CellColor command_bg;
    CellColor picker_fg;
    CellColor picker_bg;
    CellColor picker_border_fg;
    CellColor picker_sel_fg;
    CellColor picker_sel_bg;
    CellColor picker_match_fg;
    CellColor syn_keyword;
    CellColor syn_type;
    CellColor syn_function;
    CellColor syn_string;
    CellColor syn_number;
    CellColor syn_comment;
    CellColor syn_operator;
    CellColor syn_constant;
    CellColor syn_variable;
    CellColor syn_property;
    CellColor syn_heading;
    CellColor syn_emphasis;
    CellColor syn_strong;
    CellColor syn_link;
    CellColor syn_code;
    CellColor syn_diff_add;
    CellColor syn_diff_del;
    CellColor syn_diff_hunk;
    CellColor syn_diff_header;
    CellColor diag_error;
    CellColor diag_warning;
    CellColor diag_info;
    CellColor diag_hint;
    CellColor git_add;
    CellColor git_change;
    CellColor git_delete;
    CellColor tabline_bg;
    CellColor tabline_fg;
    CellColor tab_active_fg;
    CellColor tab_active_bg;
    CellColor tab_inactive_fg;
    CellColor tab_inactive_bg;
    CellColor tab_modified;
    CellColor tab_close;
    CellColor cursorline_bg;
    CellColor indent_guide_fg;
    CellColor inlay_hint_fg;
    CellColor inlay_hint_bg;
    CellColor mode_normal_bg;
    CellColor mode_insert_bg;
    CellColor mode_select_bg;
    CellColor mode_command_bg;
    CellColor mode_fg;
    CellColor status_mid_bg;
    CellColor status_mid_fg;
    CellColor status_git_fg;
    CellColor status_symbol_fg;
    CellColor status_clock_fg;
    CellColor status_clock_bg;
    CellColor message_error_fg;
    CellColor tree_bg;
    CellColor tree_fg;
    CellColor tree_dir_fg;
    CellColor tree_file_fg;
    CellColor tree_selected_bg;
    CellColor tree_selected_fg;
    CellColor tree_open_fg;
    CellColor tree_current_fg;
    CellColor tree_modified_fg;
    CellColor tree_error_fg;
    CellColor tree_warning_fg;
    CellColor tree_guide_fg;
    uint8_t status_focused_attrs;
    uint8_t status_unfocused_attrs;
} Theme;

/* the warm dark theme Novus starts with; every presentation element has a slot in it. */
Theme theme_default(void);

/* draws everything in the terminal's own foreground and background, with accents on top. */
Theme theme_terminal(void);

/* the foreground a token kind is drawn in; TOKEN_PLAIN yields the default color (no override). */
CellColor theme_token_color(const Theme* theme, TokenKind kind);
bool theme_parse_color(ByteSlice text, CellColor* out);
bool theme_set_slot(Theme* theme, ByteSlice slot, CellColor color);
bool theme_preset(ByteSlice name, Theme* out);
uint32_t theme_slot_count(void);
ByteSlice theme_slot_name(uint32_t index);
uint32_t theme_preset_count(void);
ByteSlice theme_preset_name(uint32_t index);
