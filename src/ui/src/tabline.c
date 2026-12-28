/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "ui/tabline.h"

#include "ui/paint.h"

#include <assert.h>

static constexpr u16 TAB_GAP = 1U;
static constexpr u16 TAB_MIN_VISIBLE = 4U;

typedef struct {
    u32 buffer_id;
    ByteSlice name;
    bool cut;
    IconId file_icon;
    IconId diag_icon;
    u64 diag_count;
    bool dirty;
    bool active;
    CellColor diag_color;
} TabLayout;

typedef struct {
    const TabListView* view;
    CellGrid* grid;
    HitMap* hits;
    u16 total_cols;
} TabDrawContext;

/**
 * builds display metrics and truncated name for one tab item.
 *
 * @param view non-null tab list view model holding theme and width policy.
 * @param item non-null read-only tab item.
 * @return computed layout data for drawing and hit testing.
 */
static TabLayout make_tab_layout(const TabListView* view, const TabItemView* item) {
    u32 name_cols = ui_text_cols(item->name, view->width_mode);
    bool cut = name_cols > TABLINE_NAME_MAX_CELLS;
    ByteSlice name = item->name;
    if (cut) {
        name = ui_text_fit(item->name, TABLINE_NAME_MAX_CELLS - 1U, view->width_mode);
    }
    IconId diag_icon = ICON_WARNING;
    ThemeRole diag_role = THEME_ROLE_DIAG_WARNING;
    if (item->errors > 0U) {
        diag_icon = ICON_ERROR;
        diag_role = THEME_ROLE_DIAG_ERROR;
    }
    return (TabLayout){
        .buffer_id = item->buffer_id,
        .name = name,
        .cut = cut,
        .file_icon = item->icon,
        .diag_icon = diag_icon,
        .diag_count = item->errors + item->warnings,
        .dirty = item->dirty,
        .active = item->active,
        .diag_color = theme_role_color(view->theme, diag_role),
    };
}

/**
 * computes the total cell width required to render one tab without clipping.
 *
 * @param view non-null tab list view model.
 * @param layout non-null tab layout descriptor.
 * @return required width in cells.
 */
static u32 tab_cols(const TabListView* view, const TabLayout* layout) {
    bool nerd = view->nerd_icons;
    u32 cols = 1U + icon_slot_cells(layout->file_icon, nerd)
               + ui_text_cols(layout->name, view->width_mode);
    if (layout->cut) {
        cols += icon_cells(ICON_ELLIPSIS, nerd);
    }
    if (layout->diag_count > 0U) {
        u8 digits[UI_U64_DIGITS_MAX];
        cols += 1U + icon_slot_cells(layout->diag_icon, nerd);
        cols += ui_u64_text(digits, layout->diag_count);
    }
    if (layout->dirty) {
        cols += 1U + icon_cells(ICON_MODIFIED, nerd);
    }
    return cols + 1U + icon_cells(ICON_CLOSE, nerd) + 1U;
}

/**
 * draws one tab span into row using active or inactive theme roles.
 *
 * @param row non-null row writer bounded to the visible tab span.
 * @param view non-null tab list view model.
 * @param layout non-null tab layout descriptor.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_tab(UiRow* row, const TabListView* view, const TabLayout* layout) {
    ThemeRole fg_role = THEME_ROLE_TAB_INACTIVE_FG;
    ThemeRole bg_role = THEME_ROLE_TAB_INACTIVE_BG;
    ThemeRole close_role = THEME_ROLE_TAB_INACTIVE_FG;
    u8 attrs = 0U;
    if (layout->active) {
        fg_role = THEME_ROLE_TAB_ACTIVE_FG;
        bg_role = THEME_ROLE_TAB_ACTIVE_BG;
        close_role = THEME_ROLE_TAB_CLOSE;
        attrs = narrow_u8(static_cast(u32, CELL_ATTR_BOLD) | static_cast(u32, CELL_ATTR_ITALIC));
    }
    CellColor foreground = theme_role_color(view->theme, fg_role);
    CellColor background = theme_role_color(view->theme, bg_role);
    TRY(ui_row_spaces(row, 1U, foreground, background, 0U));
    TRY(ui_row_icon(row, layout->file_icon, foreground, background, attrs));
    TRY(ui_row_text(row, layout->name, foreground, background, attrs));
    if (layout->cut) {
        TRY(ui_row_glyph(row, ICON_ELLIPSIS, foreground, background, attrs));
    }
    if (layout->diag_count > 0U) {
        u8 digits[UI_U64_DIGITS_MAX];
        u32 length = ui_u64_text(digits, layout->diag_count);
        TRY(ui_row_spaces(row, 1U, foreground, background, 0U));
        TRY(ui_row_icon(row, layout->diag_icon, layout->diag_color, background, 0U));
        TRY(ui_row_text(
            row, slice_from_parts(digits, length), layout->diag_color, background, attrs
        ));
    }
    if (layout->dirty) {
        CellColor modified_fg = theme_role_color(view->theme, THEME_ROLE_TAB_MODIFIED);
        TRY(ui_row_spaces(row, 1U, foreground, background, 0U));
        TRY(ui_row_glyph(row, ICON_MODIFIED, modified_fg, background, 0U));
    }
    TRY(ui_row_spaces(row, 1U, foreground, background, 0U));
    TRY(ui_row_glyph(row, ICON_CLOSE, theme_role_color(view->theme, close_role), background, 0U));
    return ui_row_spaces(row, 1U, foreground, background, 0U);
}

/**
 * pushes tab and optional close-button hit regions for one rendered tab.
 *
 * @param context non-null tab draw context.
 * @param layout non-null tab layout descriptor.
 * @param start_x starting column of the tab on row zero.
 * @param need full unclipped width of the tab.
 * @param shown clipped visible width of the tab.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus record_tab_hits(
    const TabDrawContext* context,
    const TabLayout* layout,
    u32 start_x,
    u32 need,
    u32 shown
) {
    ViewRect tab = {
        .x = narrow_u16(start_x),
        .y = 0U,
        .w = narrow_u16(shown),
        .h = 1U,
    };
    TRY(hit_map_push(context->hits, tab, HIT_TAB, layout->buffer_id));
    u32 close_w = icon_cells(ICON_CLOSE, context->view->nerd_icons);
    u32 close_at = start_x + need - 1U - close_w;
    if (need >= close_w + 2U && close_at + close_w + 1U <= start_x + shown) {
        ViewRect close = {
            .x = narrow_u16(close_at),
            .y = 0U,
            .w = narrow_u16(close_w + 1U),
            .h = 1U,
        };
        TRY(hit_map_push(context->hits, close, HIT_TAB_CLOSE, layout->buffer_id));
    }
    return STATUS_OK;
}

/**
 * finds the first tab index allowing active_index to stay fully visible.
 *
 * @param view non-null tab list view model.
 * @param total_cols total row width available in cells.
 * @return index of the first tab to display.
 */
static u32 choose_first_tab(const TabListView* view, u32 total_cols) {
    u32 active = min_u32(view->active_index, view->count - 1U);
    u32 right_reserve = 0U;
    if (active + 1U < view->count) {
        right_reserve = 1U;
    }
    for (u32 first = 0U; first < active; first += 1U) {
        u32 need = 0U;
        for (u32 step = first; step <= active; step += 1U) {
            TabLayout layout = make_tab_layout(view, &view->items[step]);
            need += tab_cols(view, &layout);
            if (step > first) {
                need += TAB_GAP;
            }
        }
        u32 left_reserve = 0U;
        if (first > 0U) {
            left_reserve = 1U;
        }
        if (need + left_reserve + right_reserve <= total_cols) {
            return first;
        }
    }
    return active;
}

/**
 * draws one overflow edge arrow at column edge_x on row zero.
 *
 * @param context non-null tab draw context.
 * @param edge_x column coordinate for the arrow cell.
 * @param icon arrow glyph identifier.
 * @param foreground arrow foreground color.
 * @param background arrow background color.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_edge_arrow(
    const TabDrawContext* context,
    u16 edge_x,
    IconId icon,
    CellColor foreground,
    CellColor background
) {
    UiRow edge = ui_row_make((UiRowSpec){
        .grid = context->grid,
        .row = 0U,
        .x = edge_x,
        .width = 1U,
        .width_mode = context->view->width_mode,
        .nerd = context->view->nerd_icons,
    });
    return ui_row_glyph(&edge, icon, foreground, background, 0U);
}

/**
 * draws visible tabs from first onward and reports whether tabs remain hidden on the right.
 *
 * @param context non-null tab draw context.
 * @param first index of the first tab to render.
 * @param out_hidden_right non-null output set true when tabs are clipped or omitted on the right.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus draw_visible_tabs(
    const TabDrawContext* context,
    u32 first,
    bool* out_hidden_right
) {
    const TabListView* view = context->view;
    u32 start_x = 0U;
    if (first > 0U) {
        start_x = 1U;
    }
    u32 last_shown = first;
    bool clipped_last = false;
    for (u32 step = first; step < view->count; step += 1U) {
        TabLayout layout = make_tab_layout(view, &view->items[step]);
        u32 need = tab_cols(view, &layout);
        u32 room_limit = context->total_cols;
        if (step + 1U < view->count) {
            room_limit = context->total_cols - 1U;
        }
        u32 room = 0U;
        if (start_x < room_limit) {
            room = room_limit - start_x;
        }
        if (room == 0U) {
            break;
        }
        if (need > room && room < TAB_MIN_VISIBLE) {
            if (step > first) {
                break;
            }
        }
        u32 shown = min_u32(need, room);
        UiRow span = ui_row_make((UiRowSpec){
            .grid = context->grid,
            .row = 0U,
            .x = narrow_u16(start_x),
            .width = narrow_u16(shown),
            .width_mode = view->width_mode,
            .nerd = view->nerd_icons,
        });
        TRY(draw_tab(&span, view, &layout));
        TRY(record_tab_hits(context, &layout, start_x, need, shown));
        last_shown = step;
        start_x += need + TAB_GAP;
        if (need > room) {
            clipped_last = true;
            break;
        }
    }
    *out_hidden_right = clipped_last || last_shown + 1U < view->count;
    return STATUS_OK;
}

/**
 * renders row zero of grid with visible buffer tabs and records click hit regions.
 *
 * @param view non-null read-only tab list view model.
 * @param grid non-null target cell grid whose row zero receives the tabline.
 * @param hits non-null hit map receiving HIT_TAB and HIT_TAB_CLOSE regions.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus tabline_render(const TabListView* view, CellGrid* grid, HitMap* hits) {
    assert(view != nullptr);
    assert(grid != nullptr);
    u16 total_cols = cell_grid_cols(grid);
    if (view->count == 0U || total_cols == 0U) {
        return STATUS_OK;
    }
    CellColor bar_fg = theme_role_color(view->theme, THEME_ROLE_TABLINE_FG);
    CellColor bar_bg = theme_role_color(view->theme, THEME_ROLE_TABLINE_BG);
    UiRow row = ui_row_make((UiRowSpec){
        .grid = grid,
        .row = 0U,
        .x = 0U,
        .width = total_cols,
        .width_mode = view->width_mode,
        .nerd = view->nerd_icons,
    });
    TRY(ui_row_fill(&row, bar_fg, bar_bg, 0U));
    TabDrawContext context = {
        .view = view,
        .grid = grid,
        .hits = hits,
        .total_cols = total_cols,
    };
    u32 first = choose_first_tab(view, total_cols);
    bool hidden_right = false;
    TRY(draw_visible_tabs(&context, first, &hidden_right));
    if (first > 0U) {
        TRY(draw_edge_arrow(&context, 0U, ICON_SEP_THIN_LEFT, bar_fg, bar_bg));
    }
    if (hidden_right) {
        TRY(draw_edge_arrow(
            &context, narrow_u16(static_cast(u32, total_cols) - 1U), ICON_SEP_THIN_RIGHT, bar_fg,
            bar_bg
        ));
    }
    return STATUS_OK;
}
