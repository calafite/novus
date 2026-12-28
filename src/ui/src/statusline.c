/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "ui/statusline.h"

#include "ui/paint.h"

#include <assert.h>

static constexpr u32 CLOCK_TEXT_CELLS = 6U;
static constexpr u32 MODE_PAD_CELLS = 2U;

typedef struct {
    const StatusInfo* info;
    const Theme* theme;
    u32 shown;
    CellColor mode_bg;
    CellColor mid_fg;
    CellColor mid_bg;
    CellColor mode_fg;
    StatusSpans* spans;
} StatusDrawContext;

/**
 * returns the uppercase display label for mode.
 *
 * @param mode active editor mode.
 * @return mode label slice.
 */
static ByteSlice mode_name(StatusMode mode) {
    switch (mode) {
    case STATUS_MODE_NORMAL:
        return SLICE_LIT("NORMAL");
    case STATUS_MODE_INSERT:
        return SLICE_LIT("INSERT");
    case STATUS_MODE_SELECT:
        return SLICE_LIT("SELECT");
    case STATUS_MODE_COMMAND:
        return SLICE_LIT("COMMAND");
    }
    return SLICE_LIT("?");
}

/**
 * resolves the theme background color for the mode badge.
 *
 * @param theme non-null active theme.
 * @param mode active editor mode.
 * @return badge background color.
 */
static CellColor mode_color(const Theme* theme, StatusMode mode) {
    switch (mode) {
    case STATUS_MODE_NORMAL:
        return theme_role_color(theme, THEME_ROLE_MODE_NORMAL_BG);
    case STATUS_MODE_INSERT:
        return theme_role_color(theme, THEME_ROLE_MODE_INSERT_BG);
    case STATUS_MODE_SELECT:
        return theme_role_color(theme, THEME_ROLE_MODE_SELECT_BG);
    case STATUS_MODE_COMMAND:
        return theme_role_color(theme, THEME_ROLE_MODE_COMMAND_BG);
    }
    return theme_role_color(theme, THEME_ROLE_MODE_NORMAL_BG);
}

/**
 * counts the base-10 digit width of value.
 *
 * @param value unsigned integer to measure.
 * @return number of ASCII decimal digits.
 */
static u32 digits_of(u64 value) {
    u8 digits[UI_U64_DIGITS_MAX];
    return ui_u64_text(digits, value);
}

/**
 * computes the cell width of the line:column block including padding.
 *
 * @param info non-null status metadata.
 * @return width in cells.
 */
static u32 pos_cells(const StatusInfo* info) {
    return 2U + digits_of(info->cursor.line) + 1U + digits_of(info->cursor.column);
}

/**
 * computes the cell width of the diagnostics segment when nonzero.
 *
 * @param info non-null status metadata.
 * @param nerd true when Nerd Font glyphs are enabled.
 * @return width in cells, or zero when there are no diagnostics.
 */
static u32 diag_cells(const StatusInfo* info, bool nerd) {
    u32 cells = 0U;
    if (info->diag.errors > 0U) {
        cells += icon_slot_cells(ICON_ERROR, nerd) + digits_of(info->diag.errors) + 1U;
    }
    if (info->diag.warnings > 0U) {
        cells += icon_slot_cells(ICON_WARNING, nerd) + digits_of(info->diag.warnings) + 1U;
    }
    if (cells > 0U) {
        return cells + 1U;
    }
    return 0U;
}

/**
 * computes the cell width of one optional status segment.
 *
 * @param segment optional segment identifier.
 * @param info non-null status metadata.
 * @param nerd true when Nerd Font glyphs are enabled.
 * @param width_mode terminal grapheme width policy.
 * @return segment width in cells, or zero when empty.
 */
static u32 seg_cells(StatusSeg segment, const StatusInfo* info, bool nerd, WidthMode width_mode) {
    switch (segment) {
    case STATUS_SEG_SYMBOL:
        if (info->doc.symbol.len == 0U) {
            return 0U;
        }
        return 1U + icon_cells(ICON_SEP_THIN_RIGHT, nerd) + 1U
               + ui_text_cols(info->doc.symbol, width_mode);
    case STATUS_SEG_PATH: {
        u32 dirty_cells = 0U;
        if (info->doc.dirty) {
            dirty_cells = 4U;
        }
        return 1U + icon_slot_cells(info->doc.file_icon, nerd)
               + ui_text_cols(info->doc.path, width_mode) + dirty_cells;
    }
    case STATUS_SEG_GIT:
        if (info->meta.git.kind == GIT_HEAD_NONE) {
            return 0U;
        }
        return 1U + icon_slot_cells(ICON_BRANCH, nerd) + info->meta.git.name_len + 1U;
    case STATUS_SEG_LANG:
        if (info->doc.language.len == 0U) {
            return 0U;
        }
        return icon_slot_cells(info->doc.language_icon, nerd)
               + ui_text_cols(info->doc.language, width_mode) + 1U;
    case STATUS_SEG_ENCODING:
        if (info->doc.encoding.len == 0U) {
            return 0U;
        }
        return ui_text_cols(info->doc.encoding, width_mode) + 1U;
    case STATUS_SEG_DIAG:
        return diag_cells(info, nerd);
    case STATUS_SEG_SEL:
        return icon_slot_cells(ICON_SELECTION, nerd) + digits_of(info->cursor.selections) + 1U;
    case STATUS_SEG_PERCENT:
        return digits_of(info->cursor.percent) + 2U;
    case STATUS_SEG_CLOCK:
        if (info->meta.clock_minute < 0) {
            return 0U;
        }
        return icon_cells(ICON_SEP_LEFT, nerd) + CLOCK_TEXT_CELLS
               + icon_slot_cells(ICON_CLOCK, nerd);
    }
    return 0U;
}

/**
 * sums the required cells for mandatory blocks and all segments enabled in shown.
 *
 * @param info non-null status metadata.
 * @param shown bitmask of enabled optional segments.
 * @param nerd true when Nerd Font glyphs are enabled.
 * @param width_mode terminal grapheme width policy.
 * @return total cell width excluding the extra message area.
 */
static u32 fixed_cells(const StatusInfo* info, u32 shown, bool nerd, WidthMode width_mode) {
    u32 cells = MODE_PAD_CELLS + ui_text_cols(mode_name(info->meta.mode), width_mode)
                + icon_cells(ICON_SEP_RIGHT, nerd) + icon_cells(ICON_SEP_LEFT, nerd)
                + pos_cells(info);
    for (u32 step = 0U; step < STATUS_SEG_COUNT; step += 1U) {
        if ((shown & (1U << step)) != 0U) {
            cells += seg_cells(static_cast(StatusSeg, 1U << step), info, nerd, width_mode);
        }
    }
    return cells;
}

/**
 * computes the bitmask of optional StatusSeg segments fitting within cols cells.
 *
 * @param info non-null resolved status metadata.
 * @param cols available row width in terminal cells.
 * @param nerd true when Nerd Font glyphs are enabled.
 * @param width_mode terminal grapheme width policy.
 * @return bitmask of StatusSeg values to draw.
 */
[[nodiscard]] u32 statusline_plan(
    const StatusInfo* info,
    u32 cols,
    bool nerd,
    WidthMode width_mode
) {
    assert(info != nullptr);
    u32 shown = 0U;
    for (u32 step = 0U; step < STATUS_SEG_COUNT; step += 1U) {
        StatusSeg segment = static_cast(StatusSeg, 1U << step);
        if (seg_cells(segment, info, nerd, width_mode) > 0U || segment == STATUS_SEG_PATH) {
            shown |= static_cast(u32, segment);
        }
    }
    u32 extra_cells = 0U;
    if (info->meta.extra.len > 0U) {
        extra_cells = min_u32(ui_text_cols(info->meta.extra, width_mode) + 2U, cols / 2U);
    }
    for (u32 step = 0U; step < STATUS_SEG_COUNT; step += 1U) {
        if (fixed_cells(info, shown, nerd, width_mode) + extra_cells <= cols) {
            break;
        }
        shown &= ~(1U << step);
    }
    return shown;
}

/**
 * writes an unsigned integer formatted as decimal digits into row.
 *
 * @param row non-null target row writer.
 * @param value integer value to draw.
 * @param foreground text foreground color.
 * @param background text background color.
 * @param attrs bitmask of CELL_ATTR_* flags.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_digits(
    UiRow* row,
    u64 value,
    CellColor foreground,
    CellColor background,
    u8 attrs
) {
    u8 digits[UI_U64_DIGITS_MAX];
    u32 length = ui_u64_text(digits, value);
    return ui_row_text(row, slice_from_parts(digits, length), foreground, background, attrs);
}

/**
 * draws the left-side mode badge and powerline separator.
 *
 * @param row non-null target row writer.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_mode_badge(UiRow* row, const StatusDrawContext* context) {
    TRY(ui_row_spaces(row, 1U, context->mode_fg, context->mode_bg, 0U));
    TRY(ui_row_text(
        row, mode_name(context->info->meta.mode), context->mode_fg, context->mode_bg, CELL_ATTR_BOLD
    ));
    TRY(ui_row_spaces(row, 1U, context->mode_fg, context->mode_bg, 0U));
    return ui_row_glyph(row, ICON_SEP_RIGHT, context->mode_bg, context->mid_bg, 0U);
}

/**
 * draws the git branch segment when enabled in context->shown.
 *
 * @param row non-null target row writer.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_git_segment(UiRow* row, const StatusDrawContext* context) {
    if ((context->shown & STATUS_SEG_GIT) == 0U) {
        return STATUS_OK;
    }
    CellColor git_fg = theme_role_color(context->theme, THEME_ROLE_STATUS_GIT_FG);
    ByteSlice branch =
        slice_from_parts(context->info->meta.git.name, context->info->meta.git.name_len);
    TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
    TRY(ui_row_icon(row, ICON_BRANCH, git_fg, context->mid_bg, 0U));
    TRY(ui_row_text(row, branch, git_fg, context->mid_bg, 0U));
    return ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U);
}

/**
 * draws one diagnostic counter icon, value, and trailing space.
 *
 * @param row non-null target row writer.
 * @param icon diagnostic icon identifier.
 * @param count nonzero diagnostic count.
 * @param color icon and count foreground color.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_diag_pair(
    UiRow* row,
    IconId icon,
    u64 count,
    CellColor color,
    const StatusDrawContext* context
) {
    TRY(ui_row_icon(row, icon, color, context->mid_bg, 0U));
    TRY(draw_digits(row, count, color, context->mid_bg, 0U));
    return ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U);
}

/**
 * draws the error and warning counts and records their clickable span.
 *
 * @param row non-null target row writer.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_diag_segment(UiRow* row, const StatusDrawContext* context) {
    if ((context->shown & STATUS_SEG_DIAG) == 0U) {
        return STATUS_OK;
    }
    if (diag_cells(context->info, row->nerd) == 0U) {
        return STATUS_OK;
    }
    u32 start = static_cast(u32, row->used);
    TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
    if (context->info->diag.errors > 0U) {
        CellColor err_fg = theme_role_color(context->theme, THEME_ROLE_DIAG_ERROR);
        TRY(draw_diag_pair(row, ICON_ERROR, context->info->diag.errors, err_fg, context));
    }
    if (context->info->diag.warnings > 0U) {
        CellColor warn_fg = theme_role_color(context->theme, THEME_ROLE_DIAG_WARNING);
        TRY(draw_diag_pair(row, ICON_WARNING, context->info->diag.warnings, warn_fg, context));
    }
    context->spans->diag_x = narrow_u16(start);
    context->spans->diag_w = narrow_u16(static_cast(u32, row->used) - start);
    return STATUS_OK;
}

/**
 * draws the file path, dirty indicator, and breadcrumb symbol segments.
 *
 * @param row non-null target row writer.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_path_and_symbol(UiRow* row, const StatusDrawContext* context) {
    if ((context->shown & STATUS_SEG_PATH) != 0U) {
        TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_icon(row, context->info->doc.file_icon, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_text(row, context->info->doc.path, context->mid_fg, context->mid_bg, 0U));
        if (context->info->doc.dirty) {
            CellColor dirty_fg = theme_role_color(context->theme, THEME_ROLE_TAB_MODIFIED);
            TRY(ui_row_text(row, SLICE_LIT(" [+]"), dirty_fg, context->mid_bg, 0U));
        }
    }
    if ((context->shown & STATUS_SEG_SYMBOL) != 0U) {
        CellColor sep_fg = theme_role_color(context->theme, THEME_ROLE_SYN_COMMENT);
        CellColor sym_fg = theme_role_color(context->theme, THEME_ROLE_STATUS_SYMBOL_FG);
        TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_glyph(row, ICON_SEP_THIN_RIGHT, sep_fg, context->mid_bg, 0U));
        TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_text(row, context->info->doc.symbol, sym_fg, context->mid_bg, 0U));
    }
    return STATUS_OK;
}

/**
 * draws the right-side metadata segments preceding the position block.
 *
 * @param row non-null target row writer.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_right_meta(UiRow* row, const StatusDrawContext* context) {
    const StatusInfo* info = context->info;
    if ((context->shown & STATUS_SEG_ENCODING) != 0U) {
        TRY(ui_row_text(row, info->doc.encoding, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
    }
    if ((context->shown & STATUS_SEG_LANG) != 0U) {
        TRY(ui_row_icon(row, info->doc.language_icon, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_text(row, info->doc.language, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
    }
    if ((context->shown & STATUS_SEG_SEL) != 0U) {
        TRY(ui_row_icon(row, ICON_SELECTION, context->mid_fg, context->mid_bg, 0U));
        TRY(draw_digits(row, info->cursor.selections, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_spaces(row, 1U, context->mid_fg, context->mid_bg, 0U));
    }
    if ((context->shown & STATUS_SEG_PERCENT) != 0U) {
        TRY(draw_digits(row, info->cursor.percent, context->mid_fg, context->mid_bg, 0U));
        TRY(ui_row_text(row, SLICE_LIT("% "), context->mid_fg, context->mid_bg, 0U));
    }
    return STATUS_OK;
}

/**
 * draws the right-side line:column block and optional wall-clock segment.
 *
 * @param row non-null target row writer.
 * @param context non-null draw context.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_position_and_clock(UiRow* row, const StatusDrawContext* context) {
    const StatusInfo* info = context->info;
    TRY(ui_row_glyph(row, ICON_SEP_LEFT, context->mode_bg, context->mid_bg, 0U));
    TRY(ui_row_spaces(row, 1U, context->mode_fg, context->mode_bg, 0U));
    TRY(draw_digits(row, info->cursor.line, context->mode_fg, context->mode_bg, CELL_ATTR_BOLD));
    TRY(ui_row_text(row, SLICE_LIT(":"), context->mode_fg, context->mode_bg, 0U));
    TRY(draw_digits(row, info->cursor.column, context->mode_fg, context->mode_bg, 0U));
    TRY(ui_row_spaces(row, 1U, context->mode_fg, context->mode_bg, 0U));
    if ((context->shown & STATUS_SEG_CLOCK) == 0U) {
        return STATUS_OK;
    }
    CellColor clock_fg = theme_role_color(context->theme, THEME_ROLE_STATUS_CLOCK_FG);
    CellColor clock_bg = theme_role_color(context->theme, THEME_ROLE_STATUS_CLOCK_BG);
    TRY(ui_row_glyph(row, ICON_SEP_LEFT, clock_bg, context->mode_bg, 0U));
    TRY(ui_row_icon(row, ICON_CLOCK, clock_fg, clock_bg, 0U));
    u32 minutes = static_cast(u32, info->meta.clock_minute);
    u8 text[5] = {
        narrow_u8(minutes / 60U / 10U + '0'), narrow_u8(minutes / 60U % 10U + '0'), ':',
        narrow_u8(minutes % 60U / 10U + '0'), narrow_u8(minutes % 60U % 10U + '0'),
    };
    TRY(ui_row_text(row, slice_from_parts(text, 5U), clock_fg, clock_bg, 0U));
    return ui_row_spaces(row, 1U, clock_fg, clock_bg, 0U);
}

/**
 * reports whether segment belongs to the right-aligned section of the status row.
 *
 * @param segment optional segment identifier.
 * @return true for encoding, language, selection, percent, or clock segments.
 */
static bool is_right_segment(StatusSeg segment) {
    switch (segment) {
    case STATUS_SEG_ENCODING:
    case STATUS_SEG_LANG:
    case STATUS_SEG_SEL:
    case STATUS_SEG_PERCENT:
    case STATUS_SEG_CLOCK:
        return true;
    case STATUS_SEG_SYMBOL:
    case STATUS_SEG_PATH:
    case STATUS_SEG_GIT:
    case STATUS_SEG_DIAG:
        return false;
    }
    return false;
}

/**
 * computes the cell width occupied by enabled right-side segments and position block.
 *
 * @param request drawing request holding info, width mode, and icon policy.
 * @param shown bitmask of enabled optional segments.
 * @return right section width in cells.
 */
static u32 right_section_cells(StatusDrawRequest request, u32 shown) {
    u32 cells = icon_cells(ICON_SEP_LEFT, request.nerd) + pos_cells(request.info);
    for (u32 step = 0U; step < STATUS_SEG_COUNT; step += 1U) {
        StatusSeg segment = static_cast(StatusSeg, 1U << step);
        if (is_right_segment(segment) && (shown & static_cast(u32, segment)) != 0U) {
            cells += seg_cells(segment, request.info, request.nerd, request.width_mode);
        }
    }
    return cells;
}

/**
 * draws one powerline status row into grid and reports clickable spans.
 *
 * @param grid non-null target cell grid.
 * @param request row position, width, data, theme, and display options.
 * @param out_spans non-null output receiving clickable segment spans.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus statusline_draw(
    CellGrid* grid,
    StatusDrawRequest request,
    StatusSpans* out_spans
) {
    assert(grid != nullptr);
    assert(request.info != nullptr);
    assert(out_spans != nullptr);
    *out_spans = (StatusSpans){ 0 };
    CellColor mode_bg = mode_color(request.theme, request.info->meta.mode);
    if (!request.info->meta.focused) {
        mode_bg = theme_role_color(request.theme, THEME_ROLE_STATUS_UNFOCUSED_BG);
    }
    StatusDrawContext context = {
        .info = request.info,
        .theme = request.theme,
        .shown = statusline_plan(request.info, request.cols, request.nerd, request.width_mode),
        .mode_bg = mode_bg,
        .mid_fg = theme_role_color(request.theme, THEME_ROLE_STATUS_MID_FG),
        .mid_bg = theme_role_color(request.theme, THEME_ROLE_STATUS_MID_BG),
        .mode_fg = theme_role_color(request.theme, THEME_ROLE_MODE_FG),
        .spans = out_spans,
    };
    UiRow row = ui_row_make((UiRowSpec){
        .grid = grid,
        .row = request.row,
        .x = request.column,
        .width = request.cols,
        .width_mode = request.width_mode,
        .nerd = request.nerd,
    });
    TRY(ui_row_fill(&row, context.mid_fg, context.mid_bg, 0U));
    TRY(draw_mode_badge(&row, &context));
    TRY(draw_git_segment(&row, &context));
    TRY(draw_diag_segment(&row, &context));
    TRY(draw_path_and_symbol(&row, &context));
    u32 left_used = static_cast(u32, row.used);
    u32 right_cells = min_u32(
        right_section_cells(request, context.shown), static_cast(u32, request.cols) - left_used
    );
    u32 mid_cells = static_cast(u32, request.cols) - left_used - right_cells;
    if (request.info->meta.extra.len > 0U && mid_cells > 2U) {
        CellColor extra_fg = context.mid_fg;
        u8 extra_attrs = 0U;
        if (request.info->meta.extra_error) {
            extra_fg = theme_role_color(request.theme, THEME_ROLE_MESSAGE_ERROR_FG);
            extra_attrs = CELL_ATTR_BOLD;
        }
        TRY(ui_row_spaces(&row, 1U, extra_fg, context.mid_bg, 0U));
        ByteSlice fit = ui_text_fit(request.info->meta.extra, mid_cells - 2U, request.width_mode);
        TRY(ui_row_text(&row, fit, extra_fg, context.mid_bg, extra_attrs));
    }
    UiRow right_row = ui_row_make((UiRowSpec){
        .grid = grid,
        .row = request.row,
        .x = narrow_u16(static_cast(u32, request.column) + request.cols - right_cells),
        .width = narrow_u16(right_cells),
        .width_mode = request.width_mode,
        .nerd = request.nerd,
    });
    TRY(draw_right_meta(&right_row, &context));
    return draw_position_and_clock(&right_row, &context);
}
