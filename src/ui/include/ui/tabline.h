/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/hit_map.h"
#include "ui/icons.h"
#include "ui/theme.h"

constexpr u32 TABLINE_NAME_MAX_CELLS = 24U;

/**
 * describes the read-only presentation data for one open tab.
 */
typedef struct {
    u32 buffer_id;
    ByteSlice name;
    IconId icon;
    u64 errors;
    u64 warnings;
    bool dirty;
    bool active;
} TabItemView;

/**
 * groups the ordered tab list, active index, theme, and rendering flags for tabline_render.
 */
typedef struct {
    const TabItemView* items;
    u32 count;
    u32 active_index;
    const Theme* theme;
    bool nerd_icons;
    WidthMode width_mode;
} TabListView;

/**
 * renders row zero of grid with visible buffer tabs and records click hit regions.
 *
 * scrolls the starting tab so the active tab remains fully visible when tabs overflow,
 * drawing thin arrows at edges with hidden tabs.
 *
 * @param view non-null read-only tab list view model.
 * @param grid non-null target cell grid whose row zero receives the tabline.
 * @param hits non-null hit map receiving HIT_TAB and HIT_TAB_CLOSE regions.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus tabline_render(const TabListView* view, CellGrid* grid, HitMap* hits);
