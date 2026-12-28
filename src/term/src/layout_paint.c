/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-28
 */

#include "layout_internal.h"

#include "buffer/buffer.h"
#include "buffer/text_source.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "term/layout.h"

#include <assert.h>

static constexpr u64 INDENT_SCAN_MAX = 256U;

typedef struct {
    const LayoutSpan* spans;
    u64 count;
    u64 idx;
} SpanCursor;

typedef struct {
    const LayoutEnv* env;
    CellGrid* grid;
    ViewRect rect;
    u16 gutter;
    u64 horiz;
    CellColor gutter_fg;
    CellColor gutter_bg;
    Unit guide;
    LayoutSpan guide_style;
    LayoutSpan virt_style;
    LayoutSpan virt_type_style;
    LayoutSpan virt_param_style;
    const LayoutMark* marks;
    u64 mark_count;
    u64 mark_cursor;
    SpanCursor spans;
    u64 cursor_line;
    VisualPos cursor_pos;
    u64 line_count;
    u64 guide_cols;
    TextSource source;
    RenderCursor* output_cursor;
} PaintCtx;

typedef struct {
    u64 col;
    CellColor base_fg;
    CellColor base_bg;
    const LayoutSpan* style;
} UnitPaintStyle;

typedef struct {
    WalkState* state;
    u64 stop_ord;
    u16 row_off;
    CellColor background;
} PaintRow;

typedef struct {
    WalkState state;
    u64 line_idx;
    u64 line_start;
    bool finished;
} PaintProgress;

/**
 * return override color when non-default, otherwise fallback.
 *
 * @param override candidate override color
 * @param fallback default color used when override is unset
 * @return selected cell color
 */
[[nodiscard]] static CellColor pick_color(CellColor override, CellColor fallback) {
    if (color_is_default(override)) {
        return fallback;
    }
    return override;
}

/**
 * resolve final foreground, background, and attribute flags for a painted unit.
 *
 * @param paint_style base colors and optional span style
 * @param base_attrs intrinsic unit attribute flags
 * @return resolved CellStyle
 */
[[nodiscard]] static CellStyle resolve_unit_style(UnitPaintStyle paint_style, u8 base_attrs) {
    if (paint_style.style == nullptr) {
        return (CellStyle){
            .foreground = paint_style.base_fg,
            .background = paint_style.base_bg,
            .attrs = base_attrs,
        };
    }
    return (CellStyle){
        .foreground = pick_color(paint_style.style->fg, paint_style.base_fg),
        .background = pick_color(paint_style.style->bg, paint_style.base_bg),
        .attrs = narrow_u8(static_cast(u32, base_attrs) | paint_style.style->attrs),
    };
}

/**
 * advance cursor to the span covering byte_pos, or return null when none applies.
 *
 * @param cursor non-null span cursor over sorted non-overlapping spans
 * @param byte_pos source byte offset being painted
 * @param is_eol true when painting the logical line terminator cell
 * @return matching span pointer, or null
 */
[[nodiscard]] static const LayoutSpan* span_lookup(SpanCursor* cursor, u64 byte_pos, bool is_eol) {
    while (cursor->idx < cursor->count) {
        const LayoutSpan* span = &cursor->spans[cursor->idx];
        bool empty = span->start == span->end;
        bool ended_before = span->end == byte_pos && !empty;
        if (span->end < byte_pos || ended_before) {
            cursor->idx += 1U;
            continue;
        }
        bool at_end = empty && is_eol;
        bool in_span = byte_pos < span->end || at_end;
        if (span->start <= byte_pos && in_span) {
            return span;
        }
        return nullptr;
    }
    return nullptr;
}

/**
 * paint a multi-cell raw or control token unit clipped to the visible text viewport.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param unit non-null token unit
 * @param paint_style resolved column and colors for the unit
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus put_token_unit(
    const PaintCtx* paint,
    u16 row_off,
    const Unit* unit,
    UnitPaintStyle paint_style
) {
    CellStyle style = resolve_unit_style(paint_style, unit->attrs);
    for (u8 index = 0; index < unit->width; index += 1U) {
        u64 cell_col = paint_style.col + index;
        if (cell_col < paint->horiz || cell_col >= paint->horiz + paint->env->text_cols) {
            continue;
        }
        TRY(cell_grid_put(
            paint->grid,
            (CellPutSpec){
                .row = narrow_u16(static_cast(u64, paint->rect.y) + row_off),
                .column = narrow_u16(
                    static_cast(u64, paint->rect.x) + paint->gutter + (cell_col - paint->horiz)
                ),
                .cluster = slice_from_parts(&unit->glyph[index], 1U),
                .width = 1U,
                .style = style,
            }
        ));
    }
    return STATUS_OK;
}

/**
 * paint one layout unit (glyph, tab, synthetic space, token, virtual, or EOL) into the grid.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param unit non-null layout unit to emit
 * @param paint_style resolved column and colors for the unit
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus put_unit(
    const PaintCtx* paint,
    u16 row_off,
    const Unit* unit,
    UnitPaintStyle paint_style
) {
    u64 text_cols = paint->env->text_cols;
    if (unit->kind == UNIT_EOL) {
        if (paint_style.style == nullptr || paint_style.col < paint->horiz) {
            return STATUS_OK;
        }
        if (paint_style.col >= paint->horiz + text_cols) {
            return STATUS_OK;
        }
        CellStyle eol_style = resolve_unit_style(paint_style, 0U);
        return cell_grid_put(
            paint->grid, (CellPutSpec){
                             .row = narrow_u16(static_cast(u64, paint->rect.y) + row_off),
                             .column = narrow_u16(
                                 static_cast(u64, paint->rect.x) + paint->gutter
                                 + (paint_style.col - paint->horiz)
                             ),
                             .cluster = slice_from_parts(LAYOUT_SPACE_GLYPH, 1U),
                             .width = 1U,
                             .style = eol_style,
                         }
        );
    }
    if (unit->width == 0U || paint_style.col + unit->width <= paint->horiz) {
        return STATUS_OK;
    }
    if (paint_style.col >= paint->horiz + text_cols) {
        return STATUS_OK;
    }
    if (unit->kind == UNIT_TOKEN) {
        return put_token_unit(paint, row_off, unit, paint_style);
    }
    ByteSlice glyph = slice_from_parts(unit->glyph, unit->glyph_len);
    u8 width = unit->width;
    u8 attrs = unit->attrs;
    u64 rel = 0U;
    if (paint_style.col >= paint->horiz) {
        rel = paint_style.col - paint->horiz;
    }
    if (paint_style.col < paint->horiz || rel + width > text_cols) {
        glyph = slice_from_parts(LAYOUT_SPACE_GLYPH, 1U);
        width = 1U;
        attrs = 0U;
    }
    return cell_grid_put(
        paint->grid,
        (CellPutSpec){
            .row = narrow_u16(static_cast(u64, paint->rect.y) + row_off),
            .column = narrow_u16(static_cast(u64, paint->rect.x) + paint->gutter + rel),
            .cluster = glyph,
            .width = width,
            .style = resolve_unit_style(paint_style, attrs),
        }
    );
}

/**
 * render a right-aligned line number into the gutter of row_off.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param number positive line number to display
 * @param style cell style for the line number digits
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus put_line_number(
    const PaintCtx* paint,
    u16 row_off,
    u64 number,
    CellStyle style
) {
    u8 digits[20] = { 0 };
    u32 count = 0U;
    do {
        digits[count] = narrow_u8('0' + number % 10U);
        count += 1U;
        number /= 10U;
    } while (number > 0U);
    u32 field = static_cast(u32, paint->gutter) - 1U;
    for (u32 index = 0; index < count && index < field; index += 1U) {
        TRY(cell_grid_put(
            paint->grid,
            (CellPutSpec){
                .row = narrow_u16(static_cast(u64, paint->rect.y) + row_off),
                .column = narrow_u16(static_cast(u32, paint->rect.x) + field - 1U - index),
                .cluster = slice_from_parts(&digits[index], 1U),
                .width = 1U,
                .style = style,
            }
        ));
    }
    return STATUS_OK;
}

/**
 * fill a rectangular area of grid with blank spaces using fg and bg.
 *
 * @param grid non-null target cell grid
 * @param rect target rectangle in grid coordinates
 * @param foreground foreground color
 * @param background background color
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus fill_blank(
    CellGrid* grid,
    ViewRect rect,
    CellColor foreground,
    CellColor background
) {
    if (rect.w == 0U || rect.h == 0U) {
        return STATUS_OK;
    }
    ByteSlice space = slice_from_parts(LAYOUT_SPACE_GLYPH, 1U);
    CellStyle style = { .foreground = foreground, .background = background, .attrs = 0U };
    for (u16 dy = 0; dy < rect.h; dy += 1U) {
        u16 grid_row = narrow_u16(static_cast(u32, rect.y) + dy);
        for (u16 dx = 0; dx < rect.w; dx += 1U) {
            TRY(cell_grid_put(
                grid, (CellPutSpec){
                          .row = grid_row,
                          .column = narrow_u16(static_cast(u32, rect.x) + dx),
                          .cluster = space,
                          .width = 1U,
                          .style = style,
                      }
            ));
        }
    }
    return STATUS_OK;
}

/**
 * fill the gutter area with its configured background color when non-default.
 *
 * @param paint non-null paint context
 * @param background raw gutter background color from LayoutEnv
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus fill_gutter_bg(const PaintCtx* paint, CellColor background) {
    if (paint->gutter == 0U || color_is_default(background)) {
        return STATUS_OK;
    }
    ViewRect gutter_rect = {
        .x = paint->rect.x,
        .y = paint->rect.y,
        .w = paint->gutter,
        .h = paint->rect.h,
    };
    return fill_blank(paint->grid, gutter_rect, paint->gutter_fg, background);
}

/**
 * fill the text portion of one row with blank spaces using background.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param background row fill background color
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus fill_text_row(
    const PaintCtx* paint,
    u16 row_off,
    CellColor background
) {
    ByteSlice space = slice_from_parts(LAYOUT_SPACE_GLYPH, 1U);
    CellStyle style = {
        .foreground = paint->env->colors.fg,
        .background = background,
        .attrs = 0U,
    };
    u16 grid_row = narrow_u16(static_cast(u64, paint->rect.y) + row_off);
    for (u32 col = 0; col < paint->env->text_cols; col += 1U) {
        TRY(cell_grid_put(
            paint->grid,
            (CellPutSpec){
                .row = grid_row,
                .column = narrow_u16(static_cast(u32, paint->rect.x) + paint->gutter + col),
                .cluster = space,
                .width = 1U,
                .style = style,
            }
        ));
    }
    return STATUS_OK;
}

/**
 * record the screen cursor coordinate when visual_col falls within the visible text area.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param visual_col cursor visual column on the row
 * @param out_cursor non-null cursor placement output
 */
static void place_cursor(
    const PaintCtx* paint,
    u16 row_off,
    u64 visual_col,
    RenderCursor* out_cursor
) {
    if (visual_col < paint->horiz) {
        return;
    }
    u64 rel = visual_col - paint->horiz;
    if (rel > paint->env->text_cols) {
        return;
    }
    if (rel == paint->env->text_cols) {
        rel -= 1U;
    }
    out_cursor->row = narrow_u16(static_cast(u64, paint->rect.y) + row_off);
    out_cursor->col = narrow_u16(static_cast(u64, paint->rect.x) + paint->gutter + rel);
    out_cursor->visible = true;
}

/**
 * position walk state at the start of the logical line or horizontal scroll offset.
 *
 * @param paint non-null paint context
 * @param context non-null walking context
 * @param line_start byte offset of the logical line start
 * @param out_state non-null walk state to initialize
 */
static void begin_line(
    const PaintCtx* paint,
    const WalkCtx* context,
    u64 line_start,
    WalkState* out_state
) {
    if (paint->env->cfg.wrap) {
        WalkOrigin origin = { .byte_pos = line_start };
        layout_walk_init(out_state, context, paint->source, origin);
    } else {
        SeekQuery query = { .line_start = line_start, .kind = SEEK_COL, .target = paint->horiz };
        layout_nowrap_seek(paint->env, context, query, out_state);
    }
}

/**
 * measure a line's leading whitespace in columns and report whether non-blank text follows.
 *
 * @param paint non-null paint context
 * @param line_start byte offset of the logical line start
 * @param out_has_text non-null output set true when non-newline content follows leading blanks
 * @return leading indentation width in columns
 */
[[nodiscard]] static u64 leading_indent(const PaintCtx* paint, u64 line_start, bool* out_has_text) {
    u8 chunk[INDENT_SCAN_MAX];
    u64 total = text_source_total_bytes(paint->source);
    u64 want = min_u64(INDENT_SCAN_MAX, total - min_u64(line_start, total));
    *out_has_text = false;
    if (want == 0U) {
        return 0U;
    }
    if (text_source_read_bytes(paint->source, byte_offset(line_start), want, chunk) != STATUS_OK) {
        return 0U;
    }
    u64 tabstop = max_u32(paint->env->cfg.tabstop, 1U);
    u64 col = 0U;
    for (u64 index = 0; index < want; index += 1U) {
        if (chunk[index] == ' ') {
            col += 1U;
        } else if (chunk[index] == '\t') {
            col += tabstop - col % tabstop;
        } else {
            *out_has_text = chunk[index] != '\n' && chunk[index] != '\r';
            return col;
        }
    }
    *out_has_text = want == INDENT_SCAN_MAX;
    return col;
}

/**
 * test whether unit renders as blank whitespace eligible for an indent guide.
 *
 * @param unit non-null layout unit
 * @return true for spaces, tabs, and tab expansion cells
 */
[[nodiscard]] static bool is_blank_unit(const Unit* unit) {
    if (unit->kind == UNIT_TAB || unit->kind == UNIT_SYNTH) {
        return true;
    }
    return unit->kind == UNIT_GLYPH && unit->glyph_len == 1U && unit->glyph[0] == ' ';
}

/**
 * build the single-column glyph unit used for indentation guides.
 *
 * @param env non-null layout environment
 * @return initialized guide glyph unit
 */
[[nodiscard]] static Unit guide_unit(const LayoutEnv* env) {
    ByteSlice glyph = SLICE_LIT("\xE2\x94\x82");
    if (env->guides.ascii) {
        glyph = SLICE_LIT("|");
    }
    Unit unit = { .kind = UNIT_GLYPH, .width = 1U, .glyph_len = narrow_u8(glyph.len) };
    core_memcpy(unit.glyph, glyph.ptr, glyph.len);
    return unit;
}

/**
 * draw a gutter mark glyph in the separator column of row_off.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param mark non-null gutter mark to render
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus put_mark(
    const PaintCtx* paint,
    u16 row_off,
    const LayoutMark* mark
) {
    return cell_grid_put(
        paint->grid,
        (CellPutSpec){
            .row = narrow_u16(static_cast(u64, paint->rect.y) + row_off),
            .column = narrow_u16(static_cast(u32, paint->rect.x) + paint->gutter - 1U),
            .cluster = slice_from_parts(&mark->glyph, 1U),
            .width = 1U,
            .style = { .foreground = mark->fg, .background = paint->gutter_bg, .attrs = 0U },
        }
    );
}

/**
 * advance paint->mark_cursor past earlier lines and select the lowest-rank mark on line_idx.
 *
 * @param paint non-null paint context
 * @param line_idx zero-based logical line index
 * @param line_start byte offset of the logical line start
 * @return winning mark pointer on this line, or null
 */
[[nodiscard]] static const LayoutMark* mark_for_line(
    PaintCtx* paint,
    u64 line_idx,
    u64 line_start
) {
    while (paint->mark_cursor < paint->mark_count) {
        if (paint->marks[paint->mark_cursor].byte >= line_start) {
            break;
        }
        paint->mark_cursor += 1U;
    }
    u64 line_end = UINT64_MAX;
    if (line_idx + 1U < paint->line_count) {
        ByteOffsetResult next_start =
            text_source_line_start(paint->source, line_index(line_idx + 1U));
        if (next_start.status != STATUS_OK) {
            return nullptr;
        }
        line_end = next_start.offset.raw;
    }
    const LayoutMark* best = nullptr;
    for (u64 index = paint->mark_cursor;
         index < paint->mark_count && paint->marks[index].byte < line_end; index += 1U) {
        if (best == nullptr || paint->marks[index].rank < best->rank) {
            best = &paint->marks[index];
        }
    }
    return best;
}

/**
 * render the line number and winning gutter mark for the top visual row of a logical line.
 *
 * @param paint non-null paint context
 * @param row_off row offset within paint->rect
 * @param line_idx zero-based logical line index
 * @param line_start byte offset of the logical line start
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus paint_gutter_cell(
    PaintCtx* paint,
    u16 row_off,
    u64 line_idx,
    u64 line_start
) {
    bool is_cursor = line_idx == paint->cursor_line;
    u64 number = line_idx + 1U;
    if (paint->env->cfg.relative_line_numbers && !is_cursor) {
        if (line_idx > paint->cursor_line) {
            number = line_idx - paint->cursor_line;
        } else {
            number = paint->cursor_line - line_idx;
        }
    }
    u8 attrs = CELL_ATTR_DIM;
    CellColor foreground = paint->gutter_fg;
    if (is_cursor) {
        attrs = paint->env->colors.gutter_active_attrs;
        foreground = pick_color(paint->env->colors.gutter_active_fg, paint->gutter_fg);
    }
    CellStyle style = { .foreground = foreground, .background = paint->gutter_bg, .attrs = attrs };
    TRY(put_line_number(paint, row_off, number, style));
    const LayoutMark* mark = mark_for_line(paint, line_idx, line_start);
    if (mark != nullptr) {
        TRY(put_mark(paint, row_off, mark));
    }
    return STATUS_OK;
}

/**
 * resolve the virtual-text style span corresponding to style_kind.
 *
 * @param paint non-null paint context
 * @param style_kind virtual text style role
 * @return pointer to the resolved style span
 */
[[nodiscard]] static const LayoutSpan* virtual_style_for(
    const PaintCtx* paint,
    LayoutVirtualStyle style_kind
) {
    switch (style_kind) {
    case LAYOUT_VIRT_STYLE_DEFAULT:
        return &paint->virt_style;
    case LAYOUT_VIRT_STYLE_TYPE:
        return &paint->virt_type_style;
    case LAYOUT_VIRT_STYLE_PARAMETER:
        return &paint->virt_param_style;
    }
    return &paint->virt_style;
}

/**
 * report whether another layout unit remains to be painted on the current row.
 *
 * @param paint non-null paint context
 * @param state non-null active walk state
 * @param stop_ord exclusive ordinal limit used in wrapped mode
 * @return true while painting should continue on this row
 */
[[nodiscard]] static bool row_units_has_more(
    const PaintCtx* paint,
    const WalkState* state,
    u64 stop_ord
) {
    if (paint->env->cfg.wrap) {
        return state->ord < stop_ord;
    }
    if (state->cur.kind == UNIT_EOL) {
        return false;
    }
    return state->col < paint->horiz + paint->env->text_cols;
}

/**
 * paint all layout units belonging to one visual row.
 *
 * @param paint non-null paint context
 * @param context non-null walking context
 * @param row walk state and settings for this visual row
 * @return execution status: status_ok on success, or the first grid error
 */
[[nodiscard]] static ExecStatus paint_row_units(
    PaintCtx* paint,
    const WalkCtx* context,
    PaintRow row
) {
    WalkState* state = row.state;
    bool wrap = paint->env->cfg.wrap;
    while (row_units_has_more(paint, state, row.stop_ord)) {
        const Unit* unit = &state->cur;
        const LayoutSpan* style = nullptr;
        if (state->cur.kind == UNIT_VIRT) {
            style = virtual_style_for(paint, state->cur.virt_style);
        } else {
            style = span_lookup(&paint->spans, state->cur.byte, state->cur.kind == UNIT_EOL);
            bool plain_bg = style == nullptr || color_is_default(style->bg);
            bool on_guide_col =
                state->col < paint->guide_cols && state->col % paint->env->guides.width == 0U;
            if (on_guide_col && plain_bg) {
                if (is_blank_unit(&state->cur)) {
                    unit = &paint->guide;
                    style = &paint->guide_style;
                }
            }
        }
        UnitPaintStyle paint_style = {
            .col = state->col,
            .base_fg = paint->env->colors.fg,
            .base_bg = row.background,
            .style = style,
        };
        TRY(put_unit(paint, row.row_off, unit, paint_style));
        static_cast(void, layout_walk_place_current(state, context));
    }
    if (!wrap && state->cur.kind == UNIT_EOL) {
        const LayoutSpan* style = span_lookup(&paint->spans, state->cur.byte, true);
        UnitPaintStyle paint_style = {
            .col = state->col,
            .base_fg = paint->env->colors.fg,
            .base_bg = row.background,
            .style = style,
        };
        TRY(put_unit(paint, row.row_off, &state->cur, paint_style));
    }
    return STATUS_OK;
}

/**
 * paint one visible row and advance progress to the next visual or logical line.
 *
 * @param paint non-null paint context with an output cursor
 * @param context non-null walking context
 * @param progress current line and walk state, advanced in place
 * @param row_off row offset within the view rectangle
 * @return execution status: status_ok on success, or the first grid or text error
 */
[[nodiscard]] static ExecStatus paint_visible_row(
    PaintCtx* paint,
    const WalkCtx* context,
    PaintProgress* progress,
    u16 row_off
) {
    const LayoutEnv* env = paint->env;
    bool at_line_top = !env->cfg.wrap || progress->state.row == 0U;
    u64 row_idx = progress->state.row;
    WalkState next_state = progress->state;
    bool line_end = true;
    if (env->cfg.wrap) {
        line_end = layout_walk_row_advance(&next_state, context);
    }
    if (env->guides.width > 0U) {
        bool has_text = false;
        u64 guide_cols = 0U;
        if (at_line_top) {
            guide_cols = leading_indent(paint, progress->line_start, &has_text);
        }
        paint->guide_cols = 0U;
        if (has_text) {
            paint->guide_cols = guide_cols;
        }
    }
    CellColor row_bg = env->colors.bg;
    bool on_cursor_row = !env->cfg.wrap || paint->cursor_pos.row == row_idx;
    bool is_cursor_row = progress->line_idx == paint->cursor_line && on_cursor_row;
    if (!color_is_default(env->colors.cursorline_bg) && is_cursor_row) {
        row_bg = env->colors.cursorline_bg;
        TRY(fill_text_row(paint, row_off, row_bg));
    }
    if (paint->gutter > 0U && at_line_top) {
        TRY(paint_gutter_cell(paint, row_off, progress->line_idx, progress->line_start));
    }
    PaintRow row = {
        .state = &progress->state,
        .stop_ord = next_state.ord,
        .row_off = row_off,
        .background = row_bg,
    };
    TRY(paint_row_units(paint, context, row));
    if (is_cursor_row) {
        place_cursor(paint, row_off, paint->cursor_pos.col, paint->output_cursor);
    }
    if (!line_end) {
        progress->state = next_state;
        return STATUS_OK;
    }
    progress->line_idx += 1U;
    if (progress->line_idx >= paint->line_count) {
        progress->finished = true;
        return STATUS_OK;
    }
    if (env->cfg.wrap) {
        progress->line_start = progress->state.consumed_end;
    } else if (progress->state.cur.kind == UNIT_EOL) {
        progress->line_start = progress->state.cur.byte + progress->state.cur.byte_len;
    } else {
        ByteOffsetResult next_start =
            text_source_line_start(paint->source, line_index(progress->line_idx));
        TRY(next_start.status);
        progress->line_start = next_start.offset.raw;
    }
    begin_line(paint, context, progress->line_start, &progress->state);
    return STATUS_OK;
}

/**
 * initialize a paint context from env, grid, spec, and cursor line lookup results.
 *
 * @param env non-null layout environment
 * @param grid non-null target cell grid
 * @param spec non-null rendering specification
 * @param out_paint non-null output receiving initialized context
 * @return execution status: status_ok on success, or the first buffer lookup error
 */
[[nodiscard]] static ExecStatus paint_ctx_init(
    const LayoutEnv* env,
    CellGrid* grid,
    const LayoutRenderSpec* spec,
    PaintCtx* out_paint
) {
    TextSource source = buffer_text_source(env->buf);
    u16 gutter = layout_gutter_width(env->buf, &env->cfg, spec->rect.w);
    assert(env->text_cols == static_cast(u32, spec->rect.w) - gutter);
    u64 cursor_line = 0;
    u64 cursor_start = 0;
    TRY(layout_line_of_byte(source, spec->cursor_byte, &cursor_line, &cursor_start));
    u64 clamped_cursor = min_u64(spec->cursor_byte, text_source_total_bytes(source));
    VisualPos cursor_pos = layout_to_visual(env, cursor_start, clamped_cursor);
    u64 horiz = 0U;
    if (!env->cfg.wrap) {
        horiz = spec->anchor->horiz_col;
    }
    u8 guide_attrs = 0U;
    if (color_is_default(env->guides.fg)) {
        guide_attrs = CELL_ATTR_DIM;
    }
    *out_paint = (PaintCtx){
        .env = env,
        .grid = grid,
        .rect = spec->rect,
        .gutter = gutter,
        .horiz = horiz,
        .gutter_fg = pick_color(env->colors.gutter_fg, env->colors.fg),
        .gutter_bg = pick_color(env->colors.gutter_bg, env->colors.bg),
        .guide = guide_unit(env),
        .guide_style = {
            .fg = env->guides.fg,
            .attrs = guide_attrs,
        },
        .virt_style = { .fg = env->virt.fg, .bg = env->virt.bg, .attrs = env->virt.attrs },
        .virt_type_style = {
            .fg = pick_color(env->virt.type_fg, env->virt.fg),
            .bg = env->virt.bg,
            .attrs = env->virt.attrs,
        },
        .virt_param_style = {
            .fg = pick_color(env->virt.parameter_fg, env->virt.fg),
            .bg = env->virt.bg,
            .attrs = env->virt.attrs,
        },
        .marks = spec->marks,
        .mark_count = spec->mark_count,
        .spans = { .spans = spec->spans, .count = spec->span_count },
        .cursor_line = cursor_line,
        .cursor_pos = cursor_pos,
        .line_count = text_source_line_count(source),
        .source = source,
    };
    return STATUS_OK;
}

/**
 * render a buffer view with optional syntax spans, virtual text, and gutter marks.
 *
 * spans must be sorted by start and non-overlapping; marks must be sorted by byte.
 *
 * @param env non-null layout environment
 * @param grid non-null target cell grid
 * @param spec non-null rendering specification containing rect, anchor, cursor, spans, and marks
 * @param out_cursor non-null output receiving rendered cursor placement and visibility
 * @return execution status: status_ok on success, or the first grid or buffer access error
 */
[[nodiscard]] ExecStatus layout_render_view(
    const LayoutEnv* env,
    CellGrid* grid,
    const LayoutRenderSpec* spec,
    RenderCursor* out_cursor
) {
    assert(env != nullptr && grid != nullptr && spec != nullptr && out_cursor != nullptr);
    assert(spec->anchor != nullptr);
    assert(spec->spans != nullptr || spec->span_count == 0U);
    assert(spec->marks != nullptr || spec->mark_count == 0U);
    assert(spec->rect.w >= 1U && spec->rect.h >= 1U);
    assert(static_cast(u32, spec->rect.x) + spec->rect.w <= cell_grid_cols(grid));
    assert(static_cast(u32, spec->rect.y) + spec->rect.h <= cell_grid_rows(grid));

    *out_cursor = (RenderCursor){ 0 };
    TRY(fill_blank(grid, spec->rect, env->colors.fg, env->colors.bg));
    WalkCtx context = layout_walk_ctx_make(env);
    PaintCtx paint = { 0 };
    TRY(paint_ctx_init(env, grid, spec, &paint));
    paint.output_cursor = out_cursor;
    TRY(fill_gutter_bg(&paint, env->colors.gutter_bg));

    PaintProgress progress = { 0 };
    TRY(layout_line_of_byte(
        paint.source, spec->anchor->top_line_byte, &progress.line_idx, &progress.line_start
    ));
    if (env->cfg.wrap) {
        SeekRange initial = { 0 };
        SeekQuery query = {
            .line_start = progress.line_start,
            .kind = SEEK_ROW,
            .target = spec->anchor->top_visual_row,
        };
        layout_seek_rows(env, &context, query, &initial);
        progress.state = initial.start;
    } else {
        begin_line(&paint, &context, progress.line_start, &progress.state);
    }

    for (u16 row_off = 0; row_off < spec->rect.h; row_off += 1U) {
        TRY(paint_visible_row(&paint, &context, &progress, row_off));
        if (progress.finished) {
            break;
        }
    }
    return STATUS_OK;
}
