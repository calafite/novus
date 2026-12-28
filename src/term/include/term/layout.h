/*
 * author: Walter Linhares
 * created: 2026-09-22
 * modified: 2026-12-28
 */

#pragma once

#include "core/allocator.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"

typedef struct Buffer Buffer;
typedef struct ChangeSet ChangeSet;

typedef struct {
    u16 x;
    u16 y;
    u16 w;
    u16 h;
} ViewRect;

typedef struct {
    u8 tabstop;
    WidthMode width_mode;
    bool wrap;
    bool wordwrap;
    bool show_line_numbers;
    bool relative_line_numbers;
} LayoutConfig;

typedef struct {
    u64 top_line_byte;
    u64 top_visual_row;
    u64 horiz_col;
} ScrollAnchor;

typedef enum : u8 {
    LAYOUT_VIRT_STYLE_DEFAULT = 0,
    LAYOUT_VIRT_STYLE_TYPE,
    LAYOUT_VIRT_STYLE_PARAMETER,
} LayoutVirtualStyle;

typedef struct LayoutCache LayoutCache;

typedef struct {
    u64 byte;
    u32 text_off;
    u32 text_len;
    LayoutVirtualStyle style;
} LayoutVirtual;

typedef struct {
    CellColor fg;
    CellColor bg;
    CellColor gutter_fg;
    CellColor gutter_bg;
    CellColor gutter_active_fg;
    u8 gutter_active_attrs;
    CellColor cursorline_bg;
} LayoutColors;

typedef struct {
    CellColor fg;
    u8 width;
    bool ascii;
} LayoutGuides;

typedef struct {
    const LayoutVirtual* items;
    const u8* text;
    u64 count;
    u64 epoch;
    CellColor fg;
    CellColor bg;
    u8 attrs;
    CellColor type_fg;
    CellColor parameter_fg;
    bool cursor_before;
} LayoutVirtualEnv;

typedef struct {
    LayoutCache* cache;
    const Buffer* buf;
    LayoutConfig cfg;
    u32 text_cols;
    LayoutColors colors;
    LayoutGuides guides;
    LayoutVirtualEnv virt;
} LayoutEnv;

typedef struct {
    u64 row;
    u64 col;
    u8 width;
} VisualPos;

typedef struct {
    u16 row;
    u16 col;
    bool visible;
} RenderCursor;

typedef struct {
    u64 start;
    u64 end;
    CellColor fg;
    CellColor bg;
    u8 attrs;
} LayoutSpan;

typedef struct {
    u64 byte;
    CellColor fg;
    u8 glyph;
    u8 rank;
} LayoutMark;

typedef struct {
    u16 column;
    u16 row;
} LayoutCell;

typedef struct {
    ViewRect rect;
    const ScrollAnchor* anchor;
    u64 cursor_byte;
    const LayoutSpan* spans;
    u64 span_count;
    const LayoutMark* marks;
    u64 mark_count;
} LayoutRenderSpec;

/**
 * return default layout settings with wrapping, word wrap, and line numbers enabled.
 *
 * @return default layout configuration
 */
[[nodiscard]] LayoutConfig layout_config_default(void);

/**
 * allocate an empty layout cache backed by allocator.
 *
 * @param allocator valid allocator owning the cache and checkpoint storage
 * @param out_cache non-null output receiving the created cache handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus layout_cache_create(Allocator allocator, LayoutCache** out_cache);

/**
 * release a layout cache and its checkpoint storage.
 *
 * @param cache cache handle to destroy, or null for a no-op
 */
void layout_cache_destroy(LayoutCache* cache);

/**
 * discard all cached layout checkpoints and mark the cache key invalid.
 *
 * @param cache non-null layout cache handle
 */
void layout_cache_invalidate_all(LayoutCache* cache);

/**
 * remap or prune cached layout checkpoints after a batch of buffer edits.
 *
 * @param cache non-null layout cache handle
 * @param buffer non-null buffer holding post-edit contents
 * @param changes non-null change set describing the edits
 */
void layout_cache_on_changes(LayoutCache* cache, const Buffer* buffer, const ChangeSet* changes);

/**
 * compute the gutter width in columns reserved for line numbers and separator.
 *
 * @param buffer non-null buffer supplying the line count
 * @param config non-null layout configuration
 * @param rect_w total view width in columns
 * @return gutter width in columns, or zero when disabled or too narrow
 */
[[nodiscard]] u16 layout_gutter_width(const Buffer* buffer, const LayoutConfig* config, u16 rect_w);

/**
 * create a layout environment with default colors and derived text width.
 *
 * @param cache non-null layout cache handle
 * @param buffer non-null buffer being laid out
 * @param config non-null layout configuration
 * @param rect view rectangle with positive width
 * @return initialized layout environment ready for optional styling configuration
 */
[[nodiscard]] LayoutEnv layout_env_make(
    LayoutCache* cache,
    const Buffer* buffer,
    const LayoutConfig* config,
    ViewRect rect
);

/**
 * count the visual rows occupied by the logical line beginning at line_start.
 *
 * @param env non-null layout environment
 * @param line_start byte offset of the logical line start
 * @return number of visual rows, always at least one
 */
[[nodiscard]] u64 layout_visual_rows(const LayoutEnv* env, u64 line_start);

/**
 * map a byte offset inside a logical line to its visual row, column, and cell width.
 *
 * @param env non-null layout environment
 * @param line_start byte offset of the logical line start
 * @param byte_pos target byte offset at or after line_start
 * @return visual row, column, and display width at byte_pos
 */
[[nodiscard]] VisualPos layout_to_visual(const LayoutEnv* env, u64 line_start, u64 byte_pos);

/**
 * map a visual row and column within a logical line back to a source byte offset.
 *
 * @param env non-null layout environment
 * @param line_start byte offset of the logical line start
 * @param visual_row zero-based visual row within the logical line
 * @param visual_col zero-based visual column within the row
 * @return resolved source byte offset
 */
[[nodiscard]] u64 layout_to_byte(
    const LayoutEnv* env,
    u64 line_start,
    u64 visual_row,
    u64 visual_col
);

/**
 * resolve a screen cell inside rect to its corresponding buffer byte offset.
 *
 * @param env non-null layout environment
 * @param rect view rectangle previously rendered, including gutter
 * @param anchor non-null scroll anchor matching the rendered view
 * @param cell screen cell coordinate inside rect
 * @param out_byte non-null output receiving the resolved byte offset
 * @return execution status; STATUS_OK on success, or the first buffer lookup error
 */
[[nodiscard]] ExecStatus layout_hit_test(
    const LayoutEnv* env,
    ViewRect rect,
    const ScrollAnchor* anchor,
    LayoutCell cell,
    u64* out_byte
);

/**
 * adjust anchor so cursor_byte falls within a viewport of view_rows rows.
 *
 * @param env non-null layout environment
 * @param view_rows positive viewport height in rows
 * @param anchor non-null scroll anchor updated in place
 * @param cursor_byte cursor byte offset to keep visible
 * @return execution status; STATUS_OK on success, or the first buffer lookup error
 */
[[nodiscard]] ExecStatus layout_reveal_cursor(
    const LayoutEnv* env,
    u16 view_rows,
    ScrollAnchor* anchor,
    u64 cursor_byte
);

/**
 * render a buffer view with optional syntax spans, virtual text, and gutter marks.
 *
 * spans must be sorted by start and non-overlapping; marks must be sorted by byte.
 *
 * @param env non-null layout environment
 * @param grid non-null target cell grid
 * @param spec non-null rendering specification containing rect, anchor, cursor, spans, and marks
 * @param out_cursor non-null output receiving rendered cursor placement and visibility
 * @return execution status; STATUS_OK on success, or the first grid or buffer access error
 */
[[nodiscard]] ExecStatus layout_render_view(
    const LayoutEnv* env,
    CellGrid* grid,
    const LayoutRenderSpec* spec,
    RenderCursor* out_cursor
);
