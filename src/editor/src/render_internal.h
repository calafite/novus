/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/editor.h"
#include "workspace_internal.h"
#include "selection/cursor.h"
#include "term/grid.h"
#include "term/layout.h"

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
    return view_id_eq(context->view_id, context->ws->focus);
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
