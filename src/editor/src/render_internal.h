/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor.h"
#include "workspace_internal.h"
#include "selection/cursor.h"
#include "term/grid.h"
#include "term/layout.h"
#include "render.h"
#include "text/width.h"

typedef struct {
    LayoutSpan* spans;
    u64 count;
    u64 last_end;
} SpanList;

typedef struct {
    LayoutMark* marks;
    u64 mark_count;
} MarkList;

typedef struct {
    u64 start;
    u64 end;
    CellColor foreground;
    CellColor background;
} SpanEntry;

/**
 * report whether the edit context targets the currently focused workspace view.
 *
 * @param context edit context to inspect.
 * @return true when context view id matches workspace focus.
 */
[[nodiscard]] static inline bool render_is_focused(const EditCtx* context) {
    return view_id_eq(context->view_id, session_focus(context->ws->session));
}

/**
 * compute the byte range covering all logical lines currently visible in the
 * view viewport.
 *
 * @param context edit context describing the view and buffer.
 * @param out_top output receiving the starting byte offset of the top visible line.
 * @param out_bound output receiving the exclusive ending byte offset.
 * @return success on completion, or a buffer lookup error.
 */
[[nodiscard]] ExecStatus render_visible_bounds(
    const EditCtx* context,
    u64* out_top,
    u64* out_bound
);

/**
 * append a clipped non-overlapping style span into list.
 *
 * @param list destination span list with preallocated capacity.
 * @param entry span range and foreground/background colors to emit.
 */
void render_span_emit(SpanList* list, SpanEntry entry);

/**
 * build selection and cursor overlay spans for the visible viewport range.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing the returned span array.
 * @param primary_cell cached primary cursor cell, or null when in insert mode.
 * @param out_list output receiving the built span list.
 * @return success on completion, or a buffer or allocation error.
 */
[[nodiscard]] ExecStatus render_selection_spans(
    EditCtx* context,
    Arena* frame,
    const CursorCell* primary_cell,
    SpanList* out_list
);

/**
 * build syntax highlight spans from the buffer grammar parser or built-in lexer.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing the returned span array.
 * @param out_list output receiving syntax spans for the visible range.
 * @return success on completion, or a highlighting or allocation error.
 */
[[nodiscard]] ExecStatus render_syntax_spans(EditCtx* context, Arena* frame, SpanList* out_list);

/**
 * build semantic token highlight spans from LSP data when enabled.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing the returned span array.
 * @param out_list output receiving semantic spans for the visible range.
 * @return success on completion, or a buffer or allocation error.
 */
[[nodiscard]] ExecStatus render_semantic_spans(EditCtx* context, Arena* frame, SpanList* out_list);

/**
 * composite an overlay span list on top of a base span list in sorted order.
 *
 * @param frame scratch arena backing the merged span array.
 * @param base lower-priority sorted span list.
 * @param over higher-priority sorted span list.
 * @param out_list output receiving the merged span list.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus render_merge_spans(
    Arena* frame,
    const SpanList* base,
    const SpanList* over,
    SpanList* out_list
);

/**
 * build diagnostic underline spans and gutter marks for the visible range.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing returned arrays.
 * @param out_spans output receiving diagnostic underline spans.
 * @param out_marks output receiving diagnostic gutter marks.
 * @return success on completion, or a buffer or allocation error.
 */
[[nodiscard]] ExecStatus render_diag_spans(
    const EditCtx* context,
    Arena* frame,
    SpanList* out_spans,
    MarkList* out_marks
);

/**
 * build git diff gutter marks covering visible lines when git signs are enabled.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing the mark array.
 * @param out_marks output receiving sorted git sign marks.
 * @return success on completion, or a buffer or allocation error.
 */
[[nodiscard]] ExecStatus render_git_marks(
    const EditCtx* context,
    Arena* frame,
    MarkList* out_marks
);

/**
 * merge two position-sorted gutter mark lists preserving first-list order on ties.
 *
 * @param frame scratch arena backing the merged mark array.
 * @param first higher-priority sorted mark list.
 * @param second lower-priority sorted mark list.
 * @param out_marks output receiving the merged mark list.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus render_merge_marks(
    Arena* frame,
    MarkList first,
    MarkList second,
    MarkList* out_marks
);

constexpr u32 RENDER_STATUS_CAP = 1024U;

typedef struct {
    u8 data[RENDER_STATUS_CAP];
    u32 length;
} RenderStatusLine;

/**
 * fill a horizontal cell span on one grid row with spaces using style.
 *
 * @param grid destination cell grid.
 * @param row target zero-based row.
 * @param start_col starting column index.
 * @param count number of cells to fill.
 * @param style cell colors and attributes to write.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus render_fill_spaces(
    CellGrid* grid,
    u16 row,
    u16 start_col,
    u16 count,
    CellStyle style
);

/**
 * decode one grapheme cluster from text and return its clipped display width.
 *
 * @param text source UTF-8 slice.
 * @param offset byte offset of the cluster start.
 * @param width_mode active terminal display width mode.
 * @param out_next output receiving byte offset after the cluster.
 * @param out_cluster output receiving sanitized cluster bytes.
 * @return clamped display width in cells (0, 1, or 2).
 */
[[nodiscard]] u32 render_cluster_width(
    ByteSlice text,
    u64 offset,
    WidthMode width_mode,
    u64* out_next,
    ByteSlice* out_cluster
);

/**
 * compose the plain single-row status line text for one view.
 *
 * @param context edit context for the target view.
 * @param cursor_byte primary cursor byte offset.
 * @param line destination status line buffer.
 * @return success on completion, or a cursor position lookup error.
 */
[[nodiscard]] ExecStatus render_build_status(
    const EditCtx* context,
    u64 cursor_byte,
    RenderStatusLine* line
);

/**
 * render the powerline status row for one view and record diagnostic hit areas.
 *
 * @param context edit context for the target view.
 * @param grid destination cell grid.
 * @param frame scratch arena backing temporary status text.
 * @param cursor_byte primary cursor byte offset.
 * @return success on completion, or a layout, git, or grid error.
 */
[[nodiscard]] ExecStatus render_draw_powerline(
    const EditCtx* context,
    CellGrid* grid,
    Arena* frame,
    u64 cursor_byte
);

/**
 * render the plain single-row status bar for one view and pad remaining width.
 *
 * @param context edit context for the target view.
 * @param grid destination cell grid.
 * @param text formatted status line bytes.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus render_draw_status(const EditCtx* context, CellGrid* grid, ByteSlice text);

/**
 * draw vertical split separator columns between side-by-side workspace panes.
 *
 * @param workspace active workspace supplying split geometry and theme.
 * @param grid destination cell grid.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus render_borders(const Workspace* workspace, CellGrid* grid);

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
);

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
);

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
);

/**
 * render the left file tree sidebar when visible and backed by a root directory.
 *
 * @param workspace active workspace supplying tree state and theme.
 * @param grid destination cell grid.
 * @param frame scratch arena backing row overlays and temporary paths.
 * @return success on completion, or an allocation or tree render error.
 */
[[nodiscard]] ExecStatus render_tree_sidebar(Workspace* workspace, CellGrid* grid, Arena* frame);
