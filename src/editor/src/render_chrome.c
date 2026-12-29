/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "render.h"
#include "render_internal.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "picker.h"
#include "picker_preview.h"
#include "tree.h"
#include "term/grid.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "ui/icons.h"
#include "ui/paint.h"
#include "ui/tabline.h"
#include "ui/tree_view.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 MATCH_POS_CAP = 64U;

typedef struct {
    u16 row;
    u16 start_col;
    u16 avail;
    ByteSlice text;
    u64 cursor_bytes;
    WidthMode width_mode;
    CellStyle style;
} LineDrawSpec;

typedef struct {
    u16 row;
    u16 start_col;
    u16 width;
    ByteSlice label;
    ByteSlice query;
    bool selected;
    WidthMode width_mode;
    const Theme* theme;
} ItemRowSpec;

typedef struct {
    u16 row;
    u16 box_x;
    u16 box_w;
    const char* left_glyph;
    const char* right_glyph;
    CellColor foreground;
    CellColor background;
} HlineSpec;

static constexpr u16 PICKER_PREVIEW_MIN_W = 72U;

typedef struct {
    u16 box_x;
    u16 box_y;
    u16 box_w;
    u16 box_h;
    u16 inner_w;
    u16 list_w;
    u16 sep_x;
    u16 preview_x;
    u16 preview_w;
    bool split_preview;
    u32 match_count;
    u32 list_rows;
} PickerBox;

/**
 * draw vertical split separator columns between side-by-side workspace panes.
 *
 * @param workspace active workspace supplying split geometry and theme.
 * @param grid destination cell grid.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus render_borders(const Workspace* workspace, CellGrid* grid) {
    const Theme* theme = workspace->theme;
    CellColor border_bg = theme_role_color(theme, THEME_ROLE_BORDER_BG);
    if (color_is_default(border_bg)) {
        border_bg = theme_role_color(theme, THEME_ROLE_BG);
    }
    CellStyle style = {
        .foreground = theme_role_color(theme, THEME_ROLE_BORDER_FG),
        .background = border_bg,
        .attrs = 0U,
    };
    ByteSlice bar = slice_from_cstr("\xE2\x94\x82");
    for (u32 index = 1U; index < session_split_cap(workspace->session); index += 1U) {
        if (!session_split_live(workspace->session, index)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
        if (node->kind != SPLIT_VERTICAL || !node->has_border) {
            continue;
        }
        for (u32 row = 0U; row < node->rect.h; row += 1U) {
            CellPutSpec spec = {
                .row = narrow_u16(static_cast(u32, node->rect.y) + row),
                .column = node->border_x,
                .cluster = bar,
                .width = 1U,
                .style = style,
            };
            TRY(cell_grid_put(grid, spec));
        }
    }
    return STATUS_OK;
}

/**
 * measure the total terminal display width in columns for text.
 *
 * @param text UTF-8 byte slice to measure.
 * @param width_mode active terminal display width mode.
 * @return display column width.
 */
[[nodiscard]] static u64 prompt_visual_cols(ByteSlice text, WidthMode width_mode) {
    u64 column = 0U;
    u64 offset = 0U;
    while (offset < text.len) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = render_cluster_width(text, offset, width_mode, &next, &cluster);
        offset = next;
        column += width;
    }
    return column;
}

/**
 * return the leading prompt prefix text for a command or input prompt kind.
 *
 * @param workspace active workspace for tree deletion prompt text.
 * @param kind prompt kind being rendered.
 * @return prefix slice displayed before user input.
 */
[[nodiscard]] static ByteSlice prompt_label(const Workspace* workspace, PromptKind kind) {
    switch (kind) {
    case PROMPT_COMMAND:
        return slice_from_cstr(":");
    case PROMPT_SEARCH_FWD:
        return slice_from_cstr("/");
    case PROMPT_SEARCH_BWD:
        return slice_from_cstr("?");
    case PROMPT_SELECT:
        return slice_from_cstr("select:");
    case PROMPT_SPLIT:
        return slice_from_cstr("split:");
    case PROMPT_KEEP:
        return slice_from_cstr("keep:");
    case PROMPT_REMOVE:
        return slice_from_cstr("remove:");
    case PROMPT_PIPE:
        return slice_from_cstr("pipe:");
    case PROMPT_INSERT_OUTPUT:
        return slice_from_cstr("insert-output:");
    case PROMPT_APPEND_OUTPUT:
        return slice_from_cstr("append-output:");
    case PROMPT_RENAME:
        return slice_from_cstr("rename:");
    case PROMPT_TREE_ADD:
        return slice_from_cstr("add:");
    case PROMPT_TREE_RENAME:
        return slice_from_cstr("rename to:");
    case PROMPT_TREE_DELETE:
        return tree_prompt_label(workspace);
    }
    return slice_from_cstr(":");
}

typedef struct {
    u64 scroll_col;
    u64 vcol;
    ByteSlice cluster;
    u32 width;
} ScrollStep;

/**
 * write one visible grapheme cluster into a horizontally scrolled line slot.
 *
 * @param grid destination cell grid.
 * @param spec row geometry, text, and style parameters.
 * @param step scroll position, current visual column, cluster, and display width.
 * @param out_continue output set to false when the right viewport edge is reached.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus emit_scrolled_cluster(
    CellGrid* grid,
    const LineDrawSpec* spec,
    ScrollStep* step,
    bool* out_continue
) {
    ByteSlice space = slice_from_cstr(" ");
    *out_continue = true;
    if (step->vcol + step->width <= step->scroll_col) {
        step->vcol += step->width;
        return STATUS_OK;
    }
    if (step->vcol < step->scroll_col) {
        CellPutSpec put = {
            .row = spec->row,
            .column = spec->start_col,
            .cluster = space,
            .width = 1U,
            .style = spec->style,
        };
        step->vcol += step->width;
        return cell_grid_put(grid, put);
    }
    u64 relative = step->vcol - step->scroll_col;
    if (relative >= spec->avail) {
        *out_continue = false;
        return STATUS_OK;
    }
    u16 screen_col = narrow_u16(static_cast(u64, spec->start_col) + relative);
    if (relative + step->width > spec->avail) {
        CellPutSpec put = {
            .row = spec->row,
            .column = screen_col,
            .cluster = space,
            .width = 1U,
            .style = spec->style,
        };
        *out_continue = false;
        return cell_grid_put(grid, put);
    }
    CellPutSpec put = {
        .row = spec->row,
        .column = screen_col,
        .cluster = step->cluster,
        .width = narrow_u8(step->width),
        .style = spec->style,
    };
    step->vcol += step->width;
    return cell_grid_put(grid, put);
}

/**
 * render horizontally scrolled single-line editable text and compute its cursor.
 *
 * @param grid destination cell grid.
 * @param spec target row, span, text, cursor offset, width mode, and style.
 * @param out_cursor output receiving the rendered hardware cursor position.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_scrolled_line(
    CellGrid* grid,
    const LineDrawSpec* spec,
    RenderCursor* out_cursor
) {
    if (spec->avail == 0U) {
        u16 column = 0U;
        if (spec->start_col > 0U) {
            column = narrow_u16(static_cast(u32, spec->start_col) - 1U);
        }
        *out_cursor = (RenderCursor){ .row = spec->row, .col = column, .visible = true };
        return STATUS_OK;
    }
    u64 cursor_bytes = min_u64(spec->cursor_bytes, spec->text.len);
    u64 cursor_vis = prompt_visual_cols(slice_take(spec->text, cursor_bytes), spec->width_mode);
    u64 scroll_col = 0U;
    if (cursor_vis >= spec->avail) {
        scroll_col = cursor_vis + 1U - spec->avail;
    }
    ScrollStep step = { .scroll_col = scroll_col, .vcol = 0U };
    u64 offset = 0U;
    while (offset < spec->text.len) {
        u64 next = 0U;
        u32 width =
            render_cluster_width(spec->text, offset, spec->width_mode, &next, &step.cluster);
        offset = next;
        if (width == 0U) {
            continue;
        }
        step.width = width;
        bool keep_going = true;
        TRY(emit_scrolled_cluster(grid, spec, &step, &keep_going));
        if (!keep_going) {
            break;
        }
    }
    u64 cursor_rel = min_u64(cursor_vis - scroll_col, static_cast(u64, spec->avail) - 1U);
    *out_cursor = (RenderCursor){
        .row = spec->row,
        .col = narrow_u16(static_cast(u64, spec->start_col) + cursor_rel),
        .visible = true,
    };
    return STATUS_OK;
}

/**
 * render the bottom command or search prompt bar and place the hardware cursor.
 *
 * @param workspace active workspace supplying prompt text and theme.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the prompt cursor position.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus render_cmd_bar(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    u16 row = narrow_u16(static_cast(u32, workspace->view_dims.rows) - 1U);
    const Theme* theme = workspace->theme;
    CellColor foreground = theme_role_color(theme, THEME_ROLE_COMMAND_FG);
    if (color_is_default(foreground)) {
        foreground = theme_role_color(theme, THEME_ROLE_FG);
    }
    CellColor background = theme_role_color(theme, THEME_ROLE_COMMAND_BG);
    if (color_is_default(background)) {
        background = theme_role_color(theme, THEME_ROLE_BG);
    }
    CellStyle style = { .foreground = foreground, .background = background, .attrs = 0U };
    TRY(render_fill_spaces(grid, row, 0U, workspace->view_dims.cols, style));

    ByteSlice label = prompt_label(workspace, workspace->prompt.kind);
    u64 label_cols = min_u64(label.len, workspace->view_dims.cols);
    for (u64 index = 0U; index < label_cols; index += 1U) {
        CellPutSpec put = {
            .row = row,
            .column = narrow_u16(index),
            .cluster = slice_sub(label, index, index + 1U),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
    }
    if (workspace->view_dims.cols <= label.len) {
        *out_cursor = (RenderCursor){ .row = row, .col = 0U, .visible = true };
        return STATUS_OK;
    }
    LineDrawSpec spec = {
        .row = row,
        .start_col = narrow_u16(label.len),
        .avail = narrow_u16(static_cast(u64, workspace->view_dims.cols) - label.len),
        .text = byte_buffer_slice(workspace->prompt.text),
        .cursor_bytes = workspace->prompt.cursor,
        .width_mode = workspace->options.layout.width_mode,
        .style = style,
    };
    return draw_scrolled_line(grid, &spec, out_cursor);
}

/**
 * format an unsigned 32-bit decimal integer into out and return byte length.
 *
 * @param value unsigned value to format.
 * @param out caller buffer holding at least 16 bytes.
 * @return number of ASCII digit bytes written.
 */
[[nodiscard]] static u32 format_u32_str(u32 value, u8* out) {
    u8 reversed[16];
    u32 count = 0U;
    do {
        reversed[count] = narrow_u8('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    for (u32 index = 0U; index < count; index += 1U) {
        out[index] = reversed[count - 1U - index];
    }
    return count;
}

/**
 * draw the highlighted label text inside a picker row after the marker column.
 *
 * @param grid destination cell grid.
 * @param spec row bounds, label, query, width mode, and theme.
 * @param text_col starting column of label text.
 * @param text_width available columns for label text.
 * @param row_style default row style applied to unmatched characters.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_label(
    CellGrid* grid,
    const ItemRowSpec* spec,
    u16 text_col,
    u16 text_width,
    CellStyle row_style
) {
    u32 match_pos[MATCH_POS_CAP];
    u32 match_total = picker_match_positions(spec->label, spec->query, match_pos, MATCH_POS_CAP);
    u32 match_idx = 0U;
    u32 column = 0U;
    u64 offset = 0U;
    while (offset < spec->label.len) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = render_cluster_width(spec->label, offset, spec->width_mode, &next, &cluster);
        if (width == 0U) {
            offset = next;
            continue;
        }
        if (column + width > text_width) {
            break;
        }
        while (match_idx < match_total && match_pos[match_idx] < offset) {
            match_idx += 1U;
        }
        bool matched = false;
        if (match_idx < match_total && match_pos[match_idx] >= offset) {
            matched = match_pos[match_idx] < next;
        }
        CellStyle style = row_style;
        if (matched) {
            style.foreground = theme_role_color(spec->theme, THEME_ROLE_PICKER_MATCH_FG);
            style.attrs = CELL_ATTR_BOLD;
        }
        CellPutSpec put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, text_col) + column),
            .cluster = cluster,
            .width = narrow_u8(width),
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        column += width;
        offset = next;
    }
    return STATUS_OK;
}

/**
 * draw one picker result row with fuzzy-match highlighting.
 *
 * @param grid destination cell grid.
 * @param spec row bounds, label, query, selection state, width mode, and theme.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_item(CellGrid* grid, const ItemRowSpec* spec) {
    ThemeRole fg_role = THEME_ROLE_PICKER_FG;
    ThemeRole bg_role = THEME_ROLE_PICKER_BG;
    if (spec->selected) {
        fg_role = THEME_ROLE_PICKER_SEL_FG;
        bg_role = THEME_ROLE_PICKER_SEL_BG;
    }
    CellStyle row_style = {
        .foreground = theme_role_color(spec->theme, fg_role),
        .background = theme_role_color(spec->theme, bg_role),
        .attrs = 0U,
    };
    TRY(render_fill_spaces(grid, spec->row, spec->start_col, spec->width, row_style));

    u16 text_col = spec->start_col;
    u16 text_width = spec->width;
    if (spec->width >= 4U) {
        ByteSlice marker = slice_from_cstr(" ");
        if (spec->selected) {
            marker = slice_from_cstr(">");
        }
        CellPutSpec put = {
            .row = spec->row,
            .column = spec->start_col,
            .cluster = marker,
            .width = 1U,
            .style = row_style,
        };
        TRY(cell_grid_put(grid, put));
        text_col = narrow_u16(static_cast(u32, spec->start_col) + 2U);
        text_width = narrow_u16(static_cast(u32, spec->width) - 2U);
    }
    return draw_picker_label(grid, spec, text_col, text_width, row_style);
}

/**
 * draw a horizontal box-drawing border row with left and right corner glyphs.
 *
 * @param grid destination cell grid.
 * @param spec row coordinates, corner glyphs, and border colors.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_hline(CellGrid* grid, const HlineSpec* spec) {
    ByteSlice hbar = slice_from_cstr("\xE2\x94\x80");
    CellStyle style = { .foreground = spec->foreground,
                        .background = spec->background,
                        .attrs = 0U };
    CellPutSpec left = {
        .row = spec->row,
        .column = spec->box_x,
        .cluster = slice_from_cstr(spec->left_glyph),
        .width = 1U,
        .style = style,
    };
    TRY(cell_grid_put(grid, left));
    for (u16 offset = 1U; offset + 1U < spec->box_w; offset += 1U) {
        CellPutSpec mid = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->box_x) + offset),
            .cluster = hbar,
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, mid));
    }
    CellPutSpec right = {
        .row = spec->row,
        .column = narrow_u16(static_cast(u32, spec->box_x) + spec->box_w - 1U),
        .cluster = slice_from_cstr(spec->right_glyph),
        .width = 1U,
        .style = style,
    };
    return cell_grid_put(grid, right);
}

/**
 * return the title prefix label displayed on the picker border.
 *
 * @param kind active picker category.
 * @return title prefix slice.
 */
[[nodiscard]] static ByteSlice picker_title(PickerKind kind) {
    switch (kind) {
    case PICKER_FILES:
        return slice_from_cstr(" Files (");
    case PICKER_BUFFERS:
        return slice_from_cstr(" Buffers (");
    case PICKER_DIAGNOSTICS:
        return slice_from_cstr(" Diagnostics (");
    case PICKER_LOCATIONS:
        return slice_from_cstr(" Locations (");
    case PICKER_ACTIONS:
        return slice_from_cstr(" Code actions (");
    case PICKER_KEYHELP:
        return slice_from_cstr(" Keys (");
    case PICKER_GRAMMARS:
        return slice_from_cstr(" Grammars (");
    case PICKER_GREP:
        return slice_from_cstr(" Grep (");
    case PICKER_SCRIPT:
        return slice_from_cstr(" Picker (");
    }
    return slice_empty();
}

/**
 * draw the top border of the picker modal box including match/total counts.
 *
 * @param grid destination cell grid.
 * @param box picker geometry and match count.
 * @param picker active picker state.
 * @param theme active color theme.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_top(
    CellGrid* grid,
    const PickerBox* box,
    const PickerState* picker,
    const Theme* theme
) {
    CellColor foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG);
    CellColor background = theme_role_color(theme, THEME_ROLE_PICKER_BG);
    HlineSpec hline = {
        .row = box->box_y,
        .box_x = box->box_x,
        .box_w = box->box_w,
        .left_glyph = "\xE2\x94\x8C",
        .right_glyph = "\xE2\x94\x90",
        .foreground = foreground,
        .background = background,
    };
    TRY(draw_picker_hline(grid, &hline));

    u8 title[64];
    u32 title_len = 0U;
    ByteSlice kind_name = picker_title(picker->kind);
    core_memcpy(title + title_len, kind_name.ptr, kind_name.len);
    title_len += narrow_u32(kind_name.len);
    title_len += format_u32_str(box->match_count, title + title_len);
    title[title_len] = '/';
    title_len += 1U;
    title_len += format_u32_str(picker_item_count(picker), title + title_len);
    title[title_len] = ')';
    title_len += 1U;
    title[title_len] = ' ';
    title_len += 1U;

    CellStyle style = { .foreground = foreground, .background = background, .attrs = 0U };
    u16 column = narrow_u16(static_cast(u32, box->box_x) + 2U);
    u16 limit = narrow_u16(static_cast(u32, box->box_x) + box->box_w - 1U);
    for (u32 index = 0U; index < title_len; index += 1U) {
        if (column >= limit) {
            break;
        }
        CellPutSpec put = {
            .row = box->box_y,
            .column = column,
            .cluster = slice_from_parts(&title[index], 1U),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        column = narrow_u16(static_cast(u32, column) + 1U);
    }
    return STATUS_OK;
}

/**
 * render the compact full-screen picker used when the terminal is very small.
 *
 * @param workspace active workspace supplying picker state and theme.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the query cursor position.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus render_picker_compact(
    Workspace* workspace,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    const PickerState* picker = &workspace->picker;
    const Theme* theme = workspace->theme;
    WidthMode width_mode = workspace->options.layout.width_mode;
    ByteSlice query = byte_buffer_slice(picker->query);
    CellStyle style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    TRY(render_fill_spaces(grid, 0U, 0U, workspace->view_dims.cols, style));
    CellPutSpec prompt = {
        .row = 0U,
        .column = 0U,
        .cluster = slice_from_cstr(">"),
        .width = 1U,
        .style = style,
    };
    TRY(cell_grid_put(grid, prompt));
    if (workspace->view_dims.cols < 3U) {
        u16 column = narrow_u16(static_cast(u32, workspace->view_dims.cols) - 1U);
        *out_cursor = (RenderCursor){ .row = 0U, .col = column, .visible = true };
    } else {
        LineDrawSpec line = {
            .row = 0U,
            .start_col = 2U,
            .avail = narrow_u16(static_cast(u32, workspace->view_dims.cols) - 2U),
            .text = query,
            .cursor_bytes = picker->cursor,
            .width_mode = width_mode,
            .style = style,
        };
        TRY(draw_scrolled_line(grid, &line, out_cursor));
    }
    u32 match_count = picker_match_count(picker);
    for (u16 row = 1U; row < workspace->view_dims.rows; row += 1U) {
        u32 index = picker->scroll_top + static_cast(u32, row - 1U);
        if (index >= match_count) {
            TRY(render_fill_spaces(grid, row, 0U, workspace->view_dims.cols, style));
            continue;
        }
        const PickerMatch* match = picker_match_at(picker, index);
        ByteSlice label = picker_item_label(picker, picker_item_at(picker, match->item_idx));
        ItemRowSpec item = {
            .row = row,
            .start_col = 0U,
            .width = workspace->view_dims.cols,
            .label = label,
            .query = query,
            .selected = index == picker->selected,
            .width_mode = width_mode,
            .theme = theme,
        };
        TRY(draw_picker_item(grid, &item));
        ViewRect cells = { .x = 0U, .y = row, .w = workspace->view_dims.cols, .h = 1U };
        TRY(hit_map_push(workspace->mouse.hits, cells, HIT_PICKER_ITEM, index));
    }
    return STATUS_OK;
}

/**
 * clamp picker selection and scroll offset to match_count and visible rows.
 *
 * @param picker mutable picker state.
 * @param match_count current number of filtered matches.
 * @param list_rows visible list row capacity.
 */
static void clamp_picker_scroll(PickerState* picker, u32 match_count, u32 list_rows) {
    if (match_count == 0U) {
        picker->selected = 0U;
        picker->scroll_top = 0U;
        return;
    }
    if (picker->selected >= match_count) {
        picker->selected = match_count - 1U;
    }
    if (picker->selected < picker->scroll_top) {
        picker->scroll_top = picker->selected;
    } else if (list_rows > 0U && picker->selected >= picker->scroll_top + list_rows) {
        picker->scroll_top = picker->selected - list_rows + 1U;
    }
}

/**
 * render the query input row inside the framed modal picker overlay.
 *
 * @param workspace active workspace.
 * @param box framed picker geometry.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the query cursor position.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_query_row(
    const Workspace* workspace,
    const PickerBox* box,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    const PickerState* picker = &workspace->picker;
    const Theme* theme = workspace->theme;
    CellStyle border_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    CellStyle picker_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    ByteSlice vbar = slice_from_cstr("\xE2\x94\x82");
    u16 query_row = narrow_u16(static_cast(u32, box->box_y) + 1U);
    CellPutSpec left = {
        .row = query_row,
        .column = box->box_x,
        .cluster = vbar,
        .width = 1U,
        .style = border_style,
    };
    TRY(cell_grid_put(grid, left));
    TRY(render_fill_spaces(
        grid, query_row, narrow_u16(static_cast(u32, box->box_x) + 1U), box->inner_w, picker_style
    ));
    CellPutSpec prompt = {
        .row = query_row,
        .column = narrow_u16(static_cast(u32, box->box_x) + 1U),
        .cluster = slice_from_cstr(">"),
        .width = 1U,
        .style = picker_style,
    };
    TRY(cell_grid_put(grid, prompt));
    LineDrawSpec line = {
        .row = query_row,
        .start_col = narrow_u16(static_cast(u32, box->box_x) + 3U),
        .avail = narrow_u16(static_cast(u32, box->inner_w) - 2U),
        .text = byte_buffer_slice(picker->query),
        .cursor_bytes = picker->cursor,
        .width_mode = workspace->options.layout.width_mode,
        .style = picker_style,
    };
    TRY(draw_scrolled_line(grid, &line, out_cursor));
    CellPutSpec right = {
        .row = query_row,
        .column = narrow_u16(static_cast(u32, box->box_x) + box->box_w - 1U),
        .cluster = vbar,
        .width = 1U,
        .style = border_style,
    };
    return cell_grid_put(grid, right);
}

/**
 * render the visible match list rows inside the framed modal picker overlay.
 *
 * @param workspace active workspace.
 * @param box framed picker geometry.
 * @param grid destination cell grid.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus draw_picker_rows(
    Workspace* workspace,
    const PickerBox* box,
    CellGrid* grid
) {
    const PickerState* picker = &workspace->picker;
    const Theme* theme = workspace->theme;
    CellStyle border_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    CellStyle picker_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    ByteSlice vbar = slice_from_cstr("\xE2\x94\x82");
    ByteSlice query = byte_buffer_slice(picker->query);
    u16 inner_x = narrow_u16(static_cast(u32, box->box_x) + 1U);
    u16 right_x = narrow_u16(static_cast(u32, box->box_x) + box->box_w - 1U);
    u16 list_w = box->list_w;

    for (u32 offset = 0U; offset < box->list_rows; offset += 1U) {
        u16 row = narrow_u16(static_cast(u32, box->box_y) + 3U + offset);
        CellPutSpec left = {
            .row = row, .column = box->box_x, .cluster = vbar, .width = 1U, .style = border_style
        };
        TRY(cell_grid_put(grid, left));
        u32 index = picker->scroll_top + offset;
        if (index < box->match_count) {
            const PickerMatch* match = picker_match_at(picker, index);
            ByteSlice label = picker_item_label(picker, picker_item_at(picker, match->item_idx));
            ItemRowSpec item = {
                .row = row,
                .start_col = inner_x,
                .width = list_w,
                .label = label,
                .query = query,
                .selected = index == picker->selected,
                .width_mode = workspace->options.layout.width_mode,
                .theme = theme,
            };
            TRY(draw_picker_item(grid, &item));
            ViewRect cells = { .x = inner_x, .y = row, .w = list_w, .h = 1U };
            TRY(hit_map_push(workspace->mouse.hits, cells, HIT_PICKER_ITEM, index));
        } else {
            TRY(render_fill_spaces(grid, row, inner_x, list_w, picker_style));
        }
        if (box->split_preview) {
            CellPutSpec sep = {
                .row = row,
                .column = box->sep_x,
                .cluster = vbar,
                .width = 1U,
                .style = border_style,
            };
            TRY(cell_grid_put(grid, sep));
        }
        CellPutSpec right = {
            .row = row, .column = right_x, .cluster = vbar, .width = 1U, .style = border_style
        };
        TRY(cell_grid_put(grid, right));
    }
    return STATUS_OK;
}

/**
 * draw a tee junction glyph on a horizontal picker divider row.
 *
 * @param grid destination cell grid.
 * @param row row index of the horizontal border.
 * @param column column index of the split separator.
 * @param glyph UTF-8 box-drawing tee glyph.
 * @param theme active color theme.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_split_tee(
    CellGrid* grid,
    u16 row,
    u16 column,
    const char* glyph,
    const Theme* theme
) {
    CellStyle style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    CellPutSpec put = {
        .row = row,
        .column = column,
        .cluster = slice_from_cstr(glyph),
        .width = 1U,
        .style = style,
    };
    return cell_grid_put(grid, put);
}

/**
 * compute framed picker box dimensions and optional split preview geometry.
 *
 * @param workspace active workspace supplying viewport size and picker selection.
 * @param match_count current number of filtered matches.
 * @param list_rows number of visible candidate rows inside the box.
 * @return populated picker box geometry descriptor.
 */
[[nodiscard]] static PickerBox compute_picker_box(
    const Workspace* workspace,
    u32 match_count,
    u32 list_rows
) {
    u16 box_w = narrow_u16(max_u32(
        12U,
        min_u32(workspace->view_dims.cols, (static_cast(u32, workspace->view_dims.cols) * 4U) / 5U)
    ));
    u16 box_h = narrow_u16(max_u32(
        5U,
        min_u32(workspace->view_dims.rows, (static_cast(u32, workspace->view_dims.rows) * 4U) / 5U)
    ));
    u16 box_x = narrow_u16((static_cast(u32, workspace->view_dims.cols) - box_w) / 2U);
    u16 box_y = narrow_u16((static_cast(u32, workspace->view_dims.rows) - box_h) / 2U);
    u16 inner_w = narrow_u16(static_cast(u32, box_w) - 2U);
    bool split_preview = box_w >= PICKER_PREVIEW_MIN_W && picker_preview_has_target(workspace);
    u16 list_w = inner_w;
    u16 sep_x = 0U;
    u16 preview_x = 0U;
    u16 preview_w = 0U;
    if (split_preview) {
        list_w = narrow_u16(static_cast(u32, inner_w) / 2U);
        sep_x = narrow_u16(static_cast(u32, box_x) + 1U + list_w);
        preview_x = narrow_u16(static_cast(u32, sep_x) + 1U);
        preview_w = narrow_u16(static_cast(u32, inner_w) - list_w - 1U);
    }
    return (PickerBox){
        .box_x = box_x,
        .box_y = box_y,
        .box_w = box_w,
        .box_h = box_h,
        .inner_w = inner_w,
        .list_w = list_w,
        .sep_x = sep_x,
        .preview_x = preview_x,
        .preview_w = preview_w,
        .split_preview = split_preview,
        .match_count = match_count,
        .list_rows = list_rows,
    };
}

/**
 * render the fuzzy picker overlay centered over the workspace grid.
 *
 * @param workspace active workspace supplying picker state and theme.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena used for preview reads.
 * @param out_cursor output receiving the query cursor position.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] ExecStatus render_picker_box(
    Workspace* workspace,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    PickerState* picker = &workspace->picker;
    u32 match_count = picker_match_count(picker);
    u32 list_rows = picker_visible_rows(workspace->view_dims.rows, workspace->view_dims.cols);
    clamp_picker_scroll(picker, match_count, list_rows);
    if (workspace->view_dims.rows < 5U || workspace->view_dims.cols < 12U) {
        return render_picker_compact(workspace, grid, out_cursor);
    }
    PickerBox box = compute_picker_box(workspace, match_count, list_rows);
    const Theme* theme = workspace->theme;
    TRY(draw_picker_top(grid, &box, picker, theme));
    TRY(draw_picker_query_row(workspace, &box, grid, out_cursor));
    HlineSpec mid = {
        .row = narrow_u16(static_cast(u32, box.box_y) + 2U),
        .box_x = box.box_x,
        .box_w = box.box_w,
        .left_glyph = "\xE2\x94\x9C",
        .right_glyph = "\xE2\x94\xA4",
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
    };
    TRY(draw_picker_hline(grid, &mid));
    TRY(draw_picker_rows(workspace, &box, grid));
    if (box.split_preview) {
        PickerPreviewRect prect = {
            .x = box.preview_x,
            .y = narrow_u16(static_cast(u32, box.box_y) + 3U),
            .w = box.preview_w,
            .h = narrow_u16(box.list_rows),
        };
        TRY(picker_preview_draw(workspace, grid, frame, prect));
        TRY(draw_split_tee(grid, mid.row, box.sep_x, "\xE2\x94\xAC", theme));
    }
    HlineSpec bottom = {
        .row = narrow_u16(static_cast(u32, box.box_y) + box.box_h - 1U),
        .box_x = box.box_x,
        .box_w = box.box_w,
        .left_glyph = "\xE2\x94\x94",
        .right_glyph = "\xE2\x94\x98",
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
    };
    TRY(draw_picker_hline(grid, &bottom));
    if (box.split_preview) {
        return draw_split_tee(grid, bottom.row, box.sep_x, "\xE2\x94\xB4", theme);
    }
    return STATUS_OK;
}

/**
 * return the basename slice following the final slash in path.
 *
 * @param path input file path slice.
 * @return basename slice after the last slash.
 */
[[nodiscard]] static ByteSlice path_base_name(ByteSlice path) {
    u64 base = 0U;
    for (u64 index = 0U; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    return slice_drop(path, base);
}

/**
 * render the top buffer tabline when enabled and workspace columns are positive.
 *
 * @param workspace active workspace supplying open buffers and theme.
 * @param grid destination cell grid.
 * @param frame scratch arena backing the tab item view array.
 * @return success on completion, or an allocation or tabline error.
 */
[[nodiscard]] ExecStatus render_tabline_view(
    const Workspace* workspace,
    CellGrid* grid,
    Arena* frame
) {
    if (workspace->view_dims.top_rows == 0U || workspace->view_dims.cols == 0U) {
        return STATUS_OK;
    }
    u32 total = ws_buffer_count(workspace);
    if (total == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(
        frame, static_cast(u64, total) * static_cast(u64, sizeof(TabItemView)), 8U, &raw
    ));
    TabItemView* items = raw;
    BufferId focused = ws_focused_view_const(workspace)->buffer;
    u32 active_index = 0U;
    u32 count = 0U;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice path = buffer_file_path(slot->buf);
        IconId icon = ICON_FILE_GENERIC;
        ByteSlice name = slice_from_cstr("[No Name]");
        if (path.len > 0U) {
            icon = icon_for_path(path);
            name = path_base_name(path);
        }
        ByteSlice language = slice_empty();
        if (ws_buffer_language(workspace, slot, &language)) {
            IconId by_language = icon_for_language(language);
            if (by_language != ICON_FILE_GENERIC) {
                icon = by_language;
            }
        }
        bool active = buffer_id_eq(id, focused);
        items[count] = (TabItemView){
            .buffer_id = id.raw,
            .name = name,
            .icon = icon,
            .errors = lsp_diags_severity_count(lsp_doc_diags(slot->lsp), LSP_SEV_ERROR),
            .warnings = lsp_diags_severity_count(lsp_doc_diags(slot->lsp), LSP_SEV_WARNING),
            .dirty = ws_buffer_dirty(workspace, id),
            .active = active,
        };
        if (active) {
            active_index = count;
        }
        count += 1U;
    }
    TabListView view = {
        .items = items,
        .count = count,
        .active_index = active_index,
        .theme = workspace->theme,
        .nerd_icons = workspace->options.ui.icons,
        .width_mode = workspace->options.layout.width_mode,
    };
    return tabline_render(&view, grid, workspace->mouse.hits);
}

/**
 * test whether a file tree entry path matches or contains a buffer real path.
 *
 * @param entry_path filesystem path of the tree entry.
 * @param real resolved real path of an open buffer.
 * @param is_dir true when entry_path refers to a directory.
 * @return true when real equals entry_path or lies inside the directory.
 */
[[nodiscard]] static bool tree_path_covers(ByteSlice entry_path, ByteSlice real, bool is_dir) {
    if (!is_dir) {
        return slice_eq(entry_path, real);
    }
    if (real.len <= entry_path.len) {
        return false;
    }
    return slice_starts_with(real, entry_path) && real.ptr[entry_path.len] == '/';
}

/**
 * compute open, active, modified, and diagnostic overlays for one tree row.
 *
 * @param workspace active workspace to scan.
 * @param path filesystem path of the tree entry.
 * @param is_dir true when path refers to a directory.
 * @return aggregated status flags for the entry.
 */
[[nodiscard]] static TreeRowOverlay tree_row_overlay_for(
    const Workspace* workspace,
    ByteSlice path,
    bool is_dir
) {
    TreeRowOverlay overlay = { 0 };
    BufferId focused = ws_focused_view_const(workspace)->buffer;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice real = byte_buffer_slice(slot->real_path);
        if (real.len == 0U || !tree_path_covers(path, real, is_dir)) {
            continue;
        }
        overlay.open = true;
        overlay.current = overlay.current || buffer_id_eq(id, focused);
        overlay.modified = overlay.modified || ws_buffer_dirty(workspace, id);
        const LspDiagSet* diags = lsp_doc_diags(slot->lsp);
        overlay.error = overlay.error || lsp_diags_severity_count(diags, LSP_SEV_ERROR) > 0U;
        overlay.warning = overlay.warning || lsp_diags_severity_count(diags, LSP_SEV_WARNING) > 0U;
    }
    return overlay;
}

/**
 * render the left file tree sidebar when visible and backed by a root directory.
 *
 * @param workspace active workspace supplying tree state and theme.
 * @param grid destination cell grid.
 * @param frame scratch arena backing row overlays and temporary paths.
 * @return success on completion, or an allocation or tree render error.
 */
[[nodiscard]] ExecStatus render_tree_sidebar(Workspace* workspace, CellGrid* grid, Arena* frame) {
    if (workspace->view_dims.tree_cols == 0U || !ftree_has_root(workspace->tree.model)) {
        return STATUS_OK;
    }
    u32 taken =
        static_cast(u32, workspace->view_dims.reserved_rows) + workspace->view_dims.top_rows;
    if (workspace->view_dims.rows <= taken) {
        return STATUS_OK;
    }
    u16 height = narrow_u16(static_cast(u32, workspace->view_dims.rows) - taken);
    tree_reveal_selected(workspace);
    const FileTree* tree = workspace->tree.model;
    u32 list_rows = tree_list_rows(workspace);
    u32 count = ftree_count(tree);
    u32 scroll_top = ftree_scroll(tree);
    u32 overlay_count = 0U;
    TreeRowOverlay* overlays = nullptr;
    if (scroll_top < count && list_rows > 0U) {
        overlay_count = min_u32(list_rows, count - scroll_top);
        void* raw = nullptr;
        u64 bytes = static_cast(u64, overlay_count) * static_cast(u64, sizeof(TreeRowOverlay));
        TRY(arena_alloc(frame, bytes, 8U, &raw));
        overlays = raw;
        for (u32 index = 0U; index < overlay_count; index += 1U) {
            u32 entry_index = scroll_top + index;
            ArenaMark mark = arena_mark(frame);
            ByteSlice path = slice_empty();
            ExecStatus status = ftree_path(tree, entry_index, frame, &path);
            if (status != STATUS_OK) {
                arena_rewind(frame, mark);
                return status;
            }
            const TreeEntry* entry = ftree_entry(tree, entry_index);
            overlays[index] = tree_row_overlay_for(workspace, path, entry->is_dir);
            arena_rewind(frame, mark);
        }
    }
    TreeViewModel model = {
        .tree = tree,
        .overlays = overlays,
        .overlay_count = overlay_count,
        .list_rows = list_rows,
        .x = 0U,
        .y = workspace->view_dims.top_rows,
        .width = workspace->view_dims.tree_cols,
        .height = height,
        .theme = workspace->theme,
        .focused = workspace->tree.focused,
        .show_chrome = height >= TREE_MIN_ROWS,
        .nerd_icons = workspace->options.ui.icons,
        .width_mode = workspace->options.layout.width_mode,
    };
    return tree_view_render(&model, grid);
}
