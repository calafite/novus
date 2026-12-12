/*
 * author: Walter Linhares
 * created: 2026-09-22
 * modified: 2026-12-12
 */

#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/mem.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"

#include <stdint.h>

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
} ViewRect;

typedef struct {
    uint8_t tabstop;
    WidthMode width_mode;
    bool wrap;
    bool wordwrap;
    bool show_line_numbers;
    bool relative_line_numbers;
} LayoutConfig;

typedef struct {
    uint64_t top_line_byte;
    uint64_t top_visual_row;
    uint64_t horiz_col;
} ScrollAnchor;

typedef struct {
    uint64_t line_start;
    uint64_t byte_in_line;
    uint64_t visual_row;
    uint64_t visual_col;
} LayoutCheckpoint;

typedef enum : uint8_t {
    LAYOUT_VIRT_STYLE_DEFAULT = 0,
    LAYOUT_VIRT_STYLE_TYPE,
    LAYOUT_VIRT_STYLE_PARAMETER,
} LayoutVirtualStyle;

typedef struct {
    HeapBuf checkpoints;
    uint64_t key_cols;
    uint64_t key_virt_epoch;
    uint64_t key_virt_count;
    uint8_t key_tabstop;
    WidthMode key_width_mode;
    bool key_wrap;
    bool key_wordwrap;
    bool key_valid;
} LayoutCache;

/*
 * virtual text: text shown in the layout that is not in the buffer. it sits before the buffer
 * byte it names (a byte past the line's last grapheme sits before the line break), takes layout
 * columns, wraps with the line and is never part of a selection or a byte offset. text points at
 * the bytes of every item back to back. Items are sorted by byte; epoch changes whenever the set
 * does, so cached checkpoints made with another set are dropped.
 */
typedef struct {
    uint64_t byte;
    uint32_t text_off;
    uint32_t text_len;
    LayoutVirtualStyle style;
} LayoutVirtual;

/*
 * the colors of the environment, plus the extras a view can switch on. cursorline_bg, when not
 * default, fills the text area of the row holding the cursor. guide_width, when not zero, draws
 * a guide glyph in every blank cell of a line's leading whitespace whose column is a multiple of
 * it and lies inside that whitespace, never over a cell a span gave a background. The virtual
 * text uses virt_fg, virt_bg and virt_attrs; with virt_cursor_before a cursor at the byte a hint
 * sits before is placed before the hint, which is where typed text goes.
 */
typedef struct {
    LayoutCache* cache;
    const Buffer* buf;
    LayoutConfig cfg;
    uint32_t text_cols;
    CellColor fg;
    CellColor bg;
    CellColor gutter_fg;
    CellColor gutter_bg;
    CellColor gutter_active_fg;
    uint8_t gutter_active_attrs;
    CellColor cursorline_bg;
    CellColor guide_fg;
    uint8_t guide_width;
    bool guide_ascii;
    const LayoutVirtual* virt;
    const uint8_t* virt_text;
    uint64_t virt_count;
    uint64_t virt_epoch;
    CellColor virt_fg;
    CellColor virt_bg;
    uint8_t virt_attrs;
    CellColor virt_type_fg;
    CellColor virt_parameter_fg;
    bool virt_cursor_before;
} LayoutEnv;

typedef struct {
    uint64_t row;
    uint64_t col;
    uint8_t width;
} VisualPos;

typedef struct {
    uint16_t row;
    uint16_t col;
    bool visible;
} RenderCursor;

typedef struct {
    uint64_t start;
    uint64_t end;
    CellColor fg;
    CellColor bg;
    uint8_t attrs;
} LayoutSpan;

/*
 * a gutter mark: the glyph is drawn in the separator column of the line that contains byte, in
 * fg. Of several marks on one line the lowest rank wins. Marks must be sorted by byte.
 */
typedef struct {
    uint64_t byte;
    CellColor fg;
    uint8_t glyph;
    uint8_t rank;
} LayoutMark;

LayoutConfig layout_config_default(void);

void layout_cache_init(LayoutCache* cache);
void layout_cache_destroy(LayoutCache* cache);
void layout_cache_invalidate_all(LayoutCache* cache);
void layout_cache_on_changes(LayoutCache* cache, const Buffer* buf, const ChangeSet* changes);

uint16_t layout_gutter_width(const Buffer* buf, const LayoutConfig* cfg, uint16_t rect_w);
LayoutEnv layout_env_make(
    LayoutCache* cache,
    const Buffer* buf,
    const LayoutConfig* cfg,
    ViewRect rect
);

uint64_t layout_count_visual_rows(const LayoutEnv* env, uint64_t line_start);
VisualPos layout_byte_to_visual(const LayoutEnv* env, uint64_t line_start, uint64_t byte);
uint64_t layout_visual_to_byte(
    const LayoutEnv* env,
    uint64_t line_start,
    uint64_t row,
    uint64_t col
);

/*
 * resolves a screen cell of a view drawn with layout_render_buffer_view* to a byte offset, by
 * walking the rows from anchor exactly as the renderer does. rect is the rectangle the view was
 * drawn into (gutter included) and the cell must lie inside it. A cell in the gutter or past the
 * end of a line resolves to the line's start or its line break; a hint cell resolves to the byte
 * the hint sits before; a cell below the last line resolves to the end of the buffer.
 */
[[nodiscard]] ExecStatus layout_hit_test(
    const LayoutEnv* env,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint16_t cell_col,
    uint16_t cell_row,
    uint64_t* out_byte
);

[[nodiscard]] ExecStatus layout_ensure_cursor_visible(
    const LayoutEnv* env,
    uint16_t view_rows,
    ScrollAnchor* anchor,
    uint64_t cursor_byte
);
[[nodiscard]] ExecStatus layout_render_buffer_view(
    const LayoutEnv* env,
    CellGrid* grid,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint64_t cursor_byte,
    RenderCursor* out_cursor
);

/*
 * same as layout_render_buffer_view, additionally styling cells. spans must be sorted by start
 * and must not overlap. A cell is styled when its source byte lies in [start, end); the
 * terminator cell of a line (the blank cell after its last glyph) is styled when its byte lies
 * in the span or when the span is empty and starts there. Non-default colors and attrs replace
 * or add to the cell's own.
 */
[[nodiscard]] ExecStatus layout_render_buffer_view_styled(
    const LayoutEnv* env,
    CellGrid* grid,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint64_t cursor_byte,
    const LayoutSpan* spans,
    uint64_t span_count,
    RenderCursor* out_cursor
);

/* same as layout_render_buffer_view_styled, additionally drawing gutter marks. */
[[nodiscard]] ExecStatus layout_render_buffer_view_marked(
    const LayoutEnv* env,
    CellGrid* grid,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint64_t cursor_byte,
    const LayoutSpan* spans,
    uint64_t span_count,
    const LayoutMark* marks,
    uint64_t mark_count,
    RenderCursor* out_cursor
);
