/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#include "editor/render.h"
#include "render_internal.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/popup.h"
#include "selection/cursor.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/layout.h"
#include "workspace_internal.h"

#include <assert.h>

/**
 * return the terminal cursor shape matching the workspace modal state.
 *
 * @param workspace active workspace to inspect, must not be null.
 * @return block cursor for normal and select modes, bar cursor otherwise.
 */
[[nodiscard]] CursorShape render_cursor_shape(const Workspace* workspace) {
    assert(workspace != nullptr);

    switch (workspace->modal.mode) {
    case MODE_NORMAL:
    case MODE_SELECT:
        return CURSOR_BLOCK_STEADY;
    case MODE_INSERT:
    case MODE_COMMAND:
    case MODE_PICKER:
        return CURSOR_BAR_STEADY;
    }
    return CURSOR_BLOCK_STEADY;
}

/**
 * resolve the primary cursor byte offset and optional grapheme cell for one view.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing cursor cell lookup.
 * @param out_byte output receiving the cursor byte offset.
 * @param out_cell output receiving the primary cursor cell outside insert mode.
 * @param out_has_cell output flag indicating whether out_cell was populated.
 * @return success on completion, or a cursor cell lookup error.
 */
[[nodiscard]] static ExecStatus resolve_cursor(
    const EditCtx* context,
    Arena* frame,
    u64* out_byte,
    CursorCell* out_cell,
    bool* out_has_cell
) {
    Selection primary = sel_set_primary(context->view->sel);
    if (context->ws->modal.mode == MODE_INSERT && render_is_focused(context)) {
        *out_byte = min_u64(primary.head, buffer_total_bytes(context->buf));
        *out_has_cell = false;
        return STATUS_OK;
    }
    TRY(sel_cursor_cell(context->buf, frame, primary, out_cell));
    *out_byte = out_cell->start;
    *out_has_cell = true;
    return STATUS_OK;
}
/**
 * compose all span and gutter mark layers for one visible text viewport.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing intermediate arrays.
 * @param primary_cell cached primary cursor cell, or null in insert mode.
 * @param out_spans output receiving merged final highlight spans.
 * @param out_marks output receiving merged gutter marks.
 * @return success on completion, or a highlight or allocation error.
 */
[[nodiscard]] static ExecStatus build_view_layers(
    EditCtx* context,
    Arena* frame,
    const CursorCell* primary_cell,
    SpanList* out_spans,
    MarkList* out_marks
) {
    SpanList selection_spans = { 0 };
    TRY(render_selection_spans(context, frame, primary_cell, &selection_spans));
    SpanList syntax_spans = { 0 };
    TRY(render_syntax_spans(context, frame, &syntax_spans));
    SpanList semantic_spans = { 0 };
    TRY(render_semantic_spans(context, frame, &semantic_spans));
    SpanList highlighted = { 0 };
    TRY(render_merge_spans(frame, &syntax_spans, &semantic_spans, &highlighted));
    SpanList diag_spans = { 0 };
    MarkList diag_marks = { 0 };
    TRY(render_diag_spans(context, frame, &diag_spans, &diag_marks));
    MarkList git_marks = { 0 };
    TRY(render_git_marks(context, frame, &git_marks));
    TRY(render_merge_marks(frame, diag_marks, git_marks, out_marks));
    SpanList under = { 0 };
    TRY(render_merge_spans(frame, &highlighted, &diag_spans, &under));
    return render_merge_spans(frame, &under, &selection_spans, out_spans);
}

/**
 * render one visible workspace view including text, gutter, and status row.
 *
 * @param workspace active workspace.
 * @param id identifier of the view to render.
 * @param grid destination cell grid.
 * @param frame scratch arena valid for this frame.
 * @param out_cursor output updated when id is the focused view.
 * @return success on completion, or a layout, allocation, or grid error.
 */
[[nodiscard]] static ExecStatus render_view(
    Workspace* workspace,
    ViewId id,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    View* view = ws_view(workspace, id);
    if (!ws_view_visible(view)) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_buffer(workspace, view->buffer);
    EditCtx context = {
        .ws = workspace, .view_id = id, .view = view, .slot = slot, .buf = slot->buf
    };
    u64 cursor_byte = 0U;
    CursorCell primary_cell = { 0 };
    bool have_cell = false;
    TRY(resolve_cursor(&context, frame, &cursor_byte, &primary_cell, &have_cell));

    u16 text_rows = editor_view_rows(&context);
    if (text_rows > 0U) {
        LayoutEnv env = editor_layout_env(&context);
        TRY(layout_reveal_cursor(&env, text_rows, &view->anchor, cursor_byte));
        const CursorCell* cached = nullptr;
        if (have_cell) {
            cached = &primary_cell;
        }
        SpanList merged = { 0 };
        MarkList marks = { 0 };
        TRY(build_view_layers(&context, frame, cached, &merged, &marks));
        RenderCursor cursor = { 0 };
        LayoutRenderSpec spec = {
            .rect = editor_view_rect(&context),
            .anchor = &view->anchor,
            .cursor_byte = cursor_byte,
            .spans = merged.spans,
            .span_count = merged.count,
            .marks = marks.marks,
            .mark_count = marks.mark_count,
        };
        TRY(layout_render_view(&env, grid, &spec, &cursor));
        if (render_is_focused(&context)) {
            *out_cursor = cursor;
        }
    }
    if (workspace->options.ui.powerline) {
        return render_draw_powerline(&context, grid, frame, cursor_byte);
    }
    RenderStatusLine line = { 0 };
    TRY(render_build_status(&context, cursor_byte, &line));
    return render_draw_status(&context, grid, slice_from_parts(line.data, line.length));
}
/**
 * draw every visible view, split borders, tabline, file tree, popups, and
 * active overlays into grid, which must match workspace dimensions.
 *
 * @param workspace active workspace to render, must not be null.
 * @param grid destination cell grid matching workspace rows and columns.
 * @param frame scratch arena valid for this render call.
 * @param out_cursor output receiving the hardware cursor position and visibility.
 * @return success on completion, or a layout, allocation, or grid error.
 */
[[nodiscard]] ExecStatus render_workspace(
    Workspace* workspace,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    assert(workspace != nullptr);
    assert(grid != nullptr);
    assert(out_cursor != nullptr);
    assert(
        cell_grid_rows(grid) == workspace->view_dims.rows
        && cell_grid_cols(grid) == workspace->view_dims.cols
    );

    *out_cursor = (RenderCursor){ 0 };
    cell_grid_clear(grid);
    hit_map_clear(workspace->mouse.hits);
    if (workspace->view_dims.rows == 0U || workspace->view_dims.cols == 0U) {
        return STATUS_OK;
    }
    TRY(render_tabline_view(workspace, grid, frame));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        TRY(render_view(workspace, id, grid, frame, out_cursor));
    }
    TRY(render_borders(workspace, grid));
    TRY(render_tree_sidebar(workspace, grid, frame));

    if (workspace->tree.focused && workspace->modal.mode != MODE_COMMAND) {
        out_cursor->visible = false;
    }
    if (workspace->modal.mode == MODE_COMMAND) {
        TRY(render_cmd_bar(workspace, grid, out_cursor));
        return popup_render_prompt(workspace, grid, workspace->mouse.hits);
    }
    if (workspace->modal.mode == MODE_PICKER) {
        return render_picker_box(workspace, grid, out_cursor);
    }
    TRY(popup_render(workspace, grid, *out_cursor, workspace->mouse.hits));
    return popup_render_which_key(workspace, grid, frame);
}
