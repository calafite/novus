#include "ui/statusline.h"

#include "core/slice.h"
#include "core/types.h"
#include "editor/theme.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/githead.h"
#include "ui/icons.h"
#include "ui/paint.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t CLOCK_TEXT_CELLS = 6;
constexpr uint32_t MODE_PAD_CELLS = 2;

static ByteSlice mode_name(StatusMode mode) {
    switch (mode) {
    case STATUS_MODE_NORMAL:
        return slice_from_cstr("NORMAL");
    case STATUS_MODE_INSERT:
        return slice_from_cstr("INSERT");
    case STATUS_MODE_SELECT:
        return slice_from_cstr("SELECT");
    case STATUS_MODE_COMMAND:
        return slice_from_cstr("COMMAND");
    }
    return slice_from_cstr("?");
}

static CellColor mode_color(const Theme* theme, StatusMode mode) {
    switch (mode) {
    case STATUS_MODE_NORMAL:
        return theme->mode_normal_bg;
    case STATUS_MODE_INSERT:
        return theme->mode_insert_bg;
    case STATUS_MODE_SELECT:
        return theme->mode_select_bg;
    case STATUS_MODE_COMMAND:
        return theme->mode_command_bg;
    }
    return theme->mode_normal_bg;
}

static uint32_t digits_of(uint64_t value) {
    uint8_t buf[UI_U64_DIGITS_MAX];
    return ui_u64_text(buf, value);
}

static uint32_t pos_cells(const StatusInfo* info) {
    return 2U + digits_of(info->line) + 1U + digits_of(info->col);
}

static uint32_t diag_cells(const StatusInfo* info, bool nerd) {
    uint32_t cells = 0;
    if (info->errors > 0) {
        cells += icon_slot_cells(ICON_ERROR, nerd) + digits_of(info->errors) + 1U;
    }
    if (info->warnings > 0) {
        cells += icon_slot_cells(ICON_WARNING, nerd) + digits_of(info->warnings) + 1U;
    }
    return cells + (cells > 0 ? 1U : 0U);
}

static uint32_t seg_cells(
    StatusSeg seg,
    const StatusInfo* info,
    bool nerd,
    WidthMode wm
) {
    switch (seg) {
    case STATUS_SEG_SYMBOL:
        return info->symbol.len == 0
            ? 0U
            : 1U + icon_cells(ICON_SEP_THIN_RIGHT, nerd) + 1U + ui_text_cols(info->symbol, wm);
    case STATUS_SEG_PATH:
        return 1U + icon_slot_cells(info->file_icon, nerd) + ui_text_cols(info->path, wm)
            + (info->dirty ? 4U : 0U);
    case STATUS_SEG_GIT:
        return info->git.kind == GIT_HEAD_NONE
            ? 0U
            : 1U + icon_slot_cells(ICON_BRANCH, nerd) + info->git.name_len + 1U;
    case STATUS_SEG_LANG:
        return info->language.len == 0
            ? 0U
            : icon_slot_cells(info->language_icon, nerd) + ui_text_cols(info->language, wm) + 1U;
    case STATUS_SEG_ENCODING:
        return info->encoding.len == 0 ? 0U : ui_text_cols(info->encoding, wm) + 1U;
    case STATUS_SEG_DIAG:
        return diag_cells(info, nerd);
    case STATUS_SEG_SEL:
        return icon_slot_cells(ICON_SELECTION, nerd) + digits_of(info->selections) + 1U;
    case STATUS_SEG_PERCENT:
        return digits_of(info->percent) + 2U;
    case STATUS_SEG_CLOCK:
        return info->clock_minute < 0
            ? 0U
            : icon_cells(ICON_SEP_LEFT, nerd) + CLOCK_TEXT_CELLS
                + icon_slot_cells(ICON_CLOCK, nerd);
    }
    return 0;
}

static uint32_t fixed_cells(const StatusInfo* info, uint32_t shown, bool nerd, WidthMode wm) {
    uint32_t cells = MODE_PAD_CELLS + ui_text_cols(mode_name(info->mode), wm)
        + icon_cells(ICON_SEP_RIGHT, nerd) + icon_cells(ICON_SEP_LEFT, nerd) + pos_cells(info);
    for (uint32_t i = 0; i < STATUS_SEG_COUNT; i += 1U) {
        if ((shown & (1U << i)) != 0) {
            cells += seg_cells((StatusSeg)(1U << i), info, nerd, wm);
        }
    }
    return cells;
}

uint32_t statusline_plan(const StatusInfo* info, uint32_t cols, bool nerd, WidthMode wm) {
    assert(info != nullptr);
    uint32_t shown = 0;
    for (uint32_t i = 0; i < STATUS_SEG_COUNT; i += 1U) {
        StatusSeg seg = (StatusSeg)(1U << i);
        if (seg_cells(seg, info, nerd, wm) > 0 || seg == STATUS_SEG_PATH) {
            shown |= (uint32_t)seg;
        }
    }
    uint32_t extra_cells = min_u32(ui_text_cols(info->extra, wm) + 2U, cols / 2U);
    if (info->extra.len == 0) {
        extra_cells = 0;
    }
    for (uint32_t i = 0; i < STATUS_SEG_COUNT; i += 1U) {
        if (fixed_cells(info, shown, nerd, wm) + extra_cells <= cols) {
            break;
        }
        shown &= ~(1U << i);
    }
    return shown;
}

static ExecStatus put_sep(UiRow* row, IconId id, CellColor fg, CellColor bg) {
    return ui_row_glyph(row, id, fg, bg, 0);
}

static ExecStatus draw_digits(UiRow* row, uint64_t value, CellColor fg, CellColor bg, uint8_t at) {
    uint8_t buf[UI_U64_DIGITS_MAX];
    uint32_t len = ui_u64_text(buf, value);
    return ui_row_text(row, slice_from_parts(buf, len), fg, bg, at);
}

static ExecStatus draw_left(
    UiRow* row,
    const StatusInfo* info,
    const Theme* theme,
    uint32_t shown,
    CellColor mode_bg,
    StatusSpans* spans
) {
    CellColor bg = theme->status_mid_bg;
    CellColor fg = theme->status_mid_fg;
    ExecStatus st = ui_row_spaces(row, 1, theme->mode_fg, mode_bg, 0);
    if (st == STATUS_OK) {
        st = ui_row_text(row, mode_name(info->mode), theme->mode_fg, mode_bg, CELL_ATTR_BOLD);
    }
    if (st == STATUS_OK) {
        st = ui_row_spaces(row, 1, theme->mode_fg, mode_bg, 0);
    }
    if (st == STATUS_OK) {
        st = put_sep(row, ICON_SEP_RIGHT, mode_bg, bg);
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_GIT) != 0) {
        st = ui_row_spaces(row, 1, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_icon(row, ICON_BRANCH, theme->status_git_fg, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_text(
                row, slice_from_parts(info->git.name, info->git.name_len), theme->status_git_fg,
                bg, 0
            );
        }
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, fg, bg, 0);
        }
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_DIAG) != 0 && diag_cells(info, row->nerd) > 0) {
        uint32_t diag_start = (uint32_t)row->used;
        st = ui_row_spaces(row, 1, fg, bg, 0);
        if (st == STATUS_OK && info->errors > 0) {
            st = ui_row_icon(row, ICON_ERROR, theme->diag_error, bg, 0);
            if (st == STATUS_OK) {
                st = draw_digits(row, info->errors, theme->diag_error, bg, 0);
            }
            if (st == STATUS_OK) {
                st = ui_row_spaces(row, 1, fg, bg, 0);
            }
        }
        if (st == STATUS_OK && info->warnings > 0) {
            st = ui_row_icon(row, ICON_WARNING, theme->diag_warning, bg, 0);
            if (st == STATUS_OK) {
                st = draw_digits(row, info->warnings, theme->diag_warning, bg, 0);
            }
            if (st == STATUS_OK) {
                st = ui_row_spaces(row, 1, fg, bg, 0);
            }
        }
        spans->diag_x = u16_from_u32(diag_start);
        spans->diag_w = u16_from_u32((uint32_t)row->used - diag_start);
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_PATH) != 0) {
        st = ui_row_spaces(row, 1, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_icon(row, info->file_icon, fg, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_text(row, info->path, fg, bg, 0);
        }
        if (st == STATUS_OK && info->dirty) {
            st = ui_row_text(row, slice_from_cstr(" [+]"), theme->tab_modified, bg, 0);
        }
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_SYMBOL) != 0) {
        st = ui_row_spaces(row, 1, fg, bg, 0);
        if (st == STATUS_OK) {
            st = put_sep(row, ICON_SEP_THIN_RIGHT, theme->syn_comment, bg);
        }
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, fg, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_text(row, info->symbol, theme->status_symbol_fg, bg, 0);
        }
    }
    return st;
}

static ExecStatus draw_right(
    UiRow* row,
    const StatusInfo* info,
    const Theme* theme,
    uint32_t shown,
    CellColor mode_bg
) {
    CellColor bg = theme->status_mid_bg;
    CellColor fg = theme->status_mid_fg;
    ExecStatus st = STATUS_OK;
    if ((shown & STATUS_SEG_ENCODING) != 0) {
        st = ui_row_text(row, info->encoding, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, fg, bg, 0);
        }
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_LANG) != 0) {
        st = ui_row_icon(row, info->language_icon, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_text(row, info->language, fg, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, fg, bg, 0);
        }
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_SEL) != 0) {
        st = ui_row_icon(row, ICON_SELECTION, fg, bg, 0);
        if (st == STATUS_OK) {
            st = draw_digits(row, info->selections, fg, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, fg, bg, 0);
        }
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_PERCENT) != 0) {
        st = draw_digits(row, info->percent, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_text(row, slice_from_cstr("% "), fg, bg, 0);
        }
    }
    if (st == STATUS_OK) {
        st = put_sep(row, ICON_SEP_LEFT, mode_bg, bg);
    }
    if (st == STATUS_OK) {
        st = ui_row_spaces(row, 1, theme->mode_fg, mode_bg, 0);
    }
    if (st == STATUS_OK) {
        st = draw_digits(row, info->line, theme->mode_fg, mode_bg, CELL_ATTR_BOLD);
    }
    if (st == STATUS_OK) {
        st = ui_row_text(row, slice_from_cstr(":"), theme->mode_fg, mode_bg, 0);
    }
    if (st == STATUS_OK) {
        st = draw_digits(row, info->col, theme->mode_fg, mode_bg, 0);
    }
    if (st == STATUS_OK) {
        st = ui_row_spaces(row, 1, theme->mode_fg, mode_bg, 0);
    }
    if (st == STATUS_OK && (shown & STATUS_SEG_CLOCK) != 0) {
        st = put_sep(row, ICON_SEP_LEFT, theme->status_clock_bg, mode_bg);
        if (st == STATUS_OK) {
            st = ui_row_icon(row, ICON_CLOCK, theme->status_clock_fg, theme->status_clock_bg, 0);
        }
        uint8_t text[5] = {
            u8_from_u32((uint32_t)info->clock_minute / 60U / 10U + '0'),
            u8_from_u32((uint32_t)info->clock_minute / 60U % 10U + '0'),
            ':',
            u8_from_u32((uint32_t)info->clock_minute % 60U / 10U + '0'),
            u8_from_u32((uint32_t)info->clock_minute % 60U % 10U + '0'),
        };
        if (st == STATUS_OK) {
            st = ui_row_text(
                row, slice_from_parts(text, 5), theme->status_clock_fg, theme->status_clock_bg, 0
            );
        }
        if (st == STATUS_OK) {
            st = ui_row_spaces(row, 1, theme->status_clock_fg, theme->status_clock_bg, 0);
        }
    }
    return st;
}

ExecStatus statusline_draw(
    CellGrid* grid,
    uint16_t row_idx,
    uint16_t x,
    uint16_t cols,
    const StatusInfo* info,
    const Theme* theme,
    bool nerd,
    WidthMode wm,
    StatusSpans* out_spans
) {
    assert(grid != nullptr);
    assert(info != nullptr);
    assert(out_spans != nullptr);
    *out_spans = (StatusSpans){ 0 };
    CellColor mode_bg = mode_color(theme, info->mode);
    if (!info->focused) {
        mode_bg = theme->status_unfocused_bg;
    }
    uint32_t shown = statusline_plan(info, cols, nerd, wm);
    UiRow row = ui_row_make(grid, row_idx, x, cols, wm, nerd);
    ExecStatus st = ui_row_fill(&row, theme->status_mid_fg, theme->status_mid_bg, 0);
    if (st != STATUS_OK) {
        return st;
    }
    st = draw_left(&row, info, theme, shown, mode_bg, out_spans);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t left = (uint32_t)row.used;
    uint32_t right_cells = icon_cells(ICON_SEP_LEFT, nerd) + pos_cells(info);
    for (uint32_t i = 0; i < STATUS_SEG_COUNT; i += 1U) {
        StatusSeg seg = (StatusSeg)(1U << i);
        bool is_right = seg == STATUS_SEG_ENCODING || seg == STATUS_SEG_LANG || seg == STATUS_SEG_SEL
            || seg == STATUS_SEG_PERCENT || seg == STATUS_SEG_CLOCK;
        if (is_right && (shown & (uint32_t)seg) != 0) {
            right_cells += seg_cells(seg, info, nerd, wm);
        }
    }
    right_cells = min_u32(right_cells, (uint32_t)cols - left);
    uint32_t mid_cells = (uint32_t)cols - left - right_cells;
    if (info->extra.len > 0 && mid_cells > 2U) {
        CellColor efg = info->extra_error ? theme->message_error_fg : theme->status_mid_fg;
        st = ui_row_spaces(&row, 1, efg, theme->status_mid_bg, 0);
        if (st == STATUS_OK) {
            ByteSlice fit = ui_text_fit(info->extra, mid_cells - 2U, wm);
            uint8_t extra_attrs = info->extra_error ? CELL_ATTR_BOLD : 0U;
            st = ui_row_text(&row, fit, efg, theme->status_mid_bg, extra_attrs);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    UiRow right_row =
        ui_row_make(grid, row_idx, u16_from_u32((uint32_t)x + cols - right_cells),
                    u16_from_u32(right_cells), wm, nerd);
    return draw_right(&right_row, info, theme, shown, mode_bg);
}
