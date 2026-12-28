/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#include "ui/tabline.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "ui/theme.h"
#include "editor/workspace.h"
#include "lsp/diag.h"
#include "term/grid.h"
#include "ui/icons.h"
#include "ui/paint.h"

#include <assert.h>
#include <stdint.h>

constexpr uint16_t TAB_GAP = 1;
constexpr uint16_t TAB_MIN_VISIBLE = 4;

typedef struct {
    BufferId id;
    ByteSlice name;
    uint32_t name_cols;
    IconId file_icon;
    IconId diag_icon;
    uint64_t diag_count;
    bool dirty;
    bool active;
    CellColor diag_color;
} TabInfo;

static ByteSlice base_name(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    return slice_drop(path, base);
}

static TabInfo tab_info(const Workspace* ws, BufferId id) {
    const BufferSlot* slot = ws_buffer_const(ws, id);
    WidthMode wm = ws->options.layout.width_mode;
    ByteSlice path = buffer_file_path(slot->buf);
    TabInfo info = {
        .id = id,
        .name = path.len == 0 ? slice_from_cstr("[No Name]") : base_name(path),
        .file_icon = path.len == 0 ? ICON_FILE_GENERIC : icon_for_path(path),
        .dirty = ws_buffer_dirty(ws, id),
        .active = buffer_id_eq(id, ws_focused_view_const(ws)->buffer),
    };
    ByteSlice language = slice_empty();
    if (ws_buffer_language(ws, slot, &language)) {
        IconId by_language = icon_for_language(language);
        if (by_language != ICON_FILE_GENERIC) {
            info.file_icon = by_language;
        }
    }
    uint64_t errors = slot->lsp.diags.counts[LSP_SEV_ERROR];
    uint64_t warnings = slot->lsp.diags.counts[LSP_SEV_WARNING];
    info.diag_count = errors + warnings;
    info.diag_icon = errors > 0 ? ICON_ERROR : ICON_WARNING;
    info.diag_color =
        theme_role_color(ws->theme, errors > 0 ? THEME_ROLE_DIAG_ERROR : THEME_ROLE_DIAG_WARNING);
    info.name_cols = ui_text_cols(info.name, wm);
    return info;
}

static ByteSlice shown_name(const TabInfo* info, WidthMode wm, bool* out_cut) {
    *out_cut = info->name_cols > TABLINE_NAME_MAX_CELLS;
    if (!*out_cut) {
        return info->name;
    }
    return ui_text_fit(info->name, TABLINE_NAME_MAX_CELLS - 1U, wm);
}

static uint32_t tab_cols(const Workspace* ws, const TabInfo* info) {
    bool nerd = ws->options.ui.icons;
    WidthMode wm = ws->options.layout.width_mode;
    bool cut = false;
    ByteSlice name = shown_name(info, wm, &cut);
    uint32_t cols = 1U + icon_slot_cells(info->file_icon, nerd) + ui_text_cols(name, wm);
    cols += cut ? icon_cells(ICON_ELLIPSIS, nerd) : 0U;
    if (info->diag_count > 0) {
        uint8_t digits[UI_U64_DIGITS_MAX];
        cols += 1U + icon_slot_cells(info->diag_icon, nerd);
        cols += ui_u64_text(digits, info->diag_count);
    }
    if (info->dirty) {
        cols += 1U + icon_cells(ICON_MODIFIED, nerd);
    }
    cols += 1U + icon_cells(ICON_CLOSE, nerd) + 1U;
    return cols;
}

static ExecStatus draw_tab(UiRow* row, const Workspace* ws, const TabInfo* info) {
    const Theme* theme = ws->theme;
    WidthMode wm = ws->options.layout.width_mode;
    CellColor fg = theme_role_color(
        theme, info->active ? THEME_ROLE_TAB_ACTIVE_FG : THEME_ROLE_TAB_INACTIVE_FG
    );
    CellColor bg = theme_role_color(
        theme, info->active ? THEME_ROLE_TAB_ACTIVE_BG : THEME_ROLE_TAB_INACTIVE_BG
    );
    uint8_t attrs = info->active ? (uint8_t)(CELL_ATTR_BOLD | CELL_ATTR_ITALIC) : 0U;
    bool cut = false;
    ByteSlice name = shown_name(info, wm, &cut);
    ExecStatus st = ui_row_spaces(row, 1, fg, bg, 0);
    if (st == STATUS_OK) {
        st = ui_row_icon(row, info->file_icon, fg, bg, attrs);
    }
    if (st == STATUS_OK) {
        st = ui_row_text(row, name, fg, bg, attrs);
    }
    if (st == STATUS_OK && cut) {
        st = ui_row_glyph(row, ICON_ELLIPSIS, fg, bg, attrs);
    }
    if (st == STATUS_OK && info->diag_count > 0) {
        uint8_t digits[UI_U64_DIGITS_MAX];
        uint32_t len = ui_u64_text(digits, info->diag_count);
        st = ui_row_spaces(row, 1, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_icon(row, info->diag_icon, info->diag_color, bg, 0);
        }
        if (st == STATUS_OK) {
            st = ui_row_text(row, slice_from_parts(digits, len), info->diag_color, bg, attrs);
        }
    }
    if (st == STATUS_OK && info->dirty) {
        st = ui_row_spaces(row, 1, fg, bg, 0);
        if (st == STATUS_OK) {
            st = ui_row_glyph(
                row, ICON_MODIFIED, theme_role_color(theme, THEME_ROLE_TAB_MODIFIED), bg, 0
            );
        }
    }
    if (st == STATUS_OK) {
        st = ui_row_spaces(row, 1, fg, bg, 0);
    }
    if (st == STATUS_OK) {
        CellColor close_fg = theme_role_color(
            theme, info->active ? THEME_ROLE_TAB_CLOSE : THEME_ROLE_TAB_INACTIVE_FG
        );
        st = ui_row_glyph(row, ICON_CLOSE, close_fg, bg, 0);
    }
    if (st == STATUS_OK) {
        st = ui_row_spaces(row, 1, fg, bg, 0);
    }
    return st;
}

static ExecStatus record_tab_hits(
    const Workspace* ws,
    HitMap* hits,
    const TabInfo* info,
    uint32_t x,
    uint32_t need,
    uint32_t shown
) {
    ViewRect tab = { .x = u16_from_u32(x), .y = 0, .w = u16_from_u32(shown), .h = 1 };
    ExecStatus st = hit_map_push(hits, tab, HIT_TAB, info->id.raw);
    uint32_t close_w = icon_cells(ICON_CLOSE, ws->options.ui.icons);
    uint32_t close_at = x + need - 1U - close_w;
    if (st == STATUS_OK && need >= close_w + 2U && close_at + close_w + 1U <= x + shown) {
        ViewRect close = {
            .x = u16_from_u32(close_at),
            .y = 0,
            .w = u16_from_u32(close_w + 1U),
            .h = 1,
        };
        st = hit_map_push(hits, close, HIT_TAB_CLOSE, info->id.raw);
    }
    return st;
}

[[nodiscard]] ExecStatus tabline_render(
    const Workspace* ws,
    CellGrid* grid,
    Arena* frame,
    HitMap* hits
) {
    assert(ws != nullptr);
    assert(grid != nullptr);
    if (ws->top_rows == 0 || ws->cols == 0) {
        return STATUS_OK;
    }
    const Theme* theme = ws->theme;
    CellColor bar_fg = theme_role_color(theme, THEME_ROLE_TABLINE_FG);
    CellColor bar_bg = theme_role_color(theme, THEME_ROLE_TABLINE_BG);
    bool nerd = ws->options.ui.icons;
    UiRow row = ui_row_make((UiRowSpec){
        .grid = grid,
        .row = 0,
        .x = 0,
        .width = ws->cols,
        .width_mode = ws->options.layout.width_mode,
        .nerd = nerd,
    });
    ExecStatus st = ui_row_fill(&row, bar_fg, bar_bg, 0);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t total = ws_buffer_count(ws);
    void* raw = nullptr;
    st = arena_alloc(frame, (uint64_t)total * (uint64_t)sizeof(TabInfo), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    TabInfo* tabs = raw;
    uint32_t active = 0;
    uint32_t count = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        tabs[count] = tab_info(ws, id);
        if (tabs[count].active) {
            active = count;
        }
        count += 1U;
    }
    uint32_t avail_total = ws->cols;
    uint32_t right_reserve = active + 1U < count ? 1U : 0U;
    uint32_t first = 0;
    for (; first < active; first += 1U) {
        uint32_t need = 0;
        for (uint32_t i = first; i <= active; i += 1U) {
            need += tab_cols(ws, &tabs[i]) + (i > first ? TAB_GAP : 0U);
        }
        uint32_t left_reserve = first > 0 ? 1U : 0U;
        if (need + left_reserve + right_reserve <= avail_total) {
            break;
        }
    }
    uint32_t x = first > 0 ? 1U : 0U;
    uint32_t last_shown = first;
    bool clipped_last = false;
    for (uint32_t i = first; i < count; i += 1U) {
        uint32_t need = tab_cols(ws, &tabs[i]);
        uint32_t room_limit = i + 1U < count ? avail_total - 1U : avail_total;
        uint32_t room = x < room_limit ? room_limit - x : 0U;
        if (room == 0 || (need > room && room < TAB_MIN_VISIBLE && i > first)) {
            break;
        }
        UiRow span = ui_row_make((UiRowSpec){
            .grid = grid,
            .row = 0,
            .x = u16_from_u32(x),
            .width = u16_from_u32(min_u32(need, room)),
            .width_mode = ws->options.layout.width_mode,
            .nerd = nerd,
        });
        st = draw_tab(&span, ws, &tabs[i]);
        if (st != STATUS_OK) {
            return st;
        }
        st = record_tab_hits(ws, hits, &tabs[i], x, need, min_u32(need, room));
        if (st != STATUS_OK) {
            return st;
        }
        last_shown = i;
        x += need + TAB_GAP;
        if (need > room) {
            clipped_last = true;
            break;
        }
    }
    bool hidden_right = clipped_last || last_shown + 1U < count;
    if (first > 0) {
        UiRow edge = ui_row_make((UiRowSpec){
            .grid = grid,
            .row = 0,
            .x = 0,
            .width = 1,
            .width_mode = ws->options.layout.width_mode,
            .nerd = nerd,
        });
        st = ui_row_glyph(&edge, ICON_SEP_THIN_LEFT, bar_fg, bar_bg, 0);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (hidden_right) {
        UiRow edge = ui_row_make((UiRowSpec){
            .grid = grid,
            .row = 0,
            .x = u16_from_u32(avail_total - 1U),
            .width = 1,
            .width_mode = ws->options.layout.width_mode,
            .nerd = nerd,
        });
        st = ui_row_glyph(&edge, ICON_SEP_THIN_RIGHT, bar_fg, bar_bg, 0);
    }
    return st;
}
