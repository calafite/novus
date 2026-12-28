/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#include "render_internal.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/types.h"
#include "editor/editor.h"
#include "workspace_internal.h"
#include "grammar/parse.h"
#include "lsp/overlay.h"
#include "selection/cursor.h"
#include "selection/selection.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/grid.h"
#include "term/layout.h"
#include "ui/theme.h"

constexpr u64 SPANS_PER_SELECTION = 3U;

typedef struct {
    const LayoutSpan* items;
    u64 count;
    u64 index;
    u64 low;
} SyntaxCursor;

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
) {
    u64 total = buffer_total_bytes(context->buf);
    u64 line = 0U;
    u64 line_start = 0U;
    u64 anchor = min_u64(context->view->anchor.top_line_byte, total);
    TRY(buffer_line_at(context->buf, anchor, &line, &line_start));
    *out_top = line_start;
    u64 end_line = line + editor_view_rows(context);
    if (end_line >= buffer_line_count(context->buf)) {
        *out_bound = total;
        return STATUS_OK;
    }
    return buffer_line_start(context->buf, end_line, out_bound);
}

/**
 * append a clipped non-overlapping style span into list.
 *
 * @param list destination span list with preallocated capacity.
 * @param entry span range and foreground/background colors to emit.
 */
void render_span_emit(SpanList* list, SpanEntry entry) {
    bool was_empty = entry.start == entry.end;
    u64 clipped = max_u64(entry.start, list->last_end);
    if (was_empty && clipped != entry.start) {
        return;
    }
    if (!was_empty && clipped >= entry.end) {
        return;
    }
    list->spans[list->count] = (LayoutSpan){
        .start = clipped,
        .end = entry.end,
        .fg = entry.foreground,
        .bg = entry.background,
        .attrs = 0U,
    };
    list->count += 1U;
    list->last_end = entry.end;
}

/**
 * find the first selection index whose end offset reaches or passes top.
 *
 * @param selections selection set sorted by offset.
 * @param top starting byte offset of the visible range.
 * @return index of the first potentially overlapping selection.
 */
[[nodiscard]] static u64 first_overlapping(const SelectionSet* selections, u64 top) {
    const Selection* items = sel_set_items(selections);
    u64 low = 0U;
    u64 high = sel_set_count(selections);
    while (low < high) {
        u64 middle = low + (high - low) / 2U;
        if (sel_end(items[middle]) < top) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

/**
 * resolve theme role colors for either a primary or secondary selection.
 *
 * @param theme active color theme.
 * @param primary true when styling the focused view primary selection.
 * @param out_range output receiving selection body foreground and background colors.
 * @param out_cursor output receiving cursor cell foreground and background colors.
 */
static void selection_colors(
    const Theme* theme,
    bool primary,
    SpanEntry* out_range,
    SpanEntry* out_cursor
) {
    ThemeRole sel_fg_role = THEME_ROLE_SECONDARY_SELECTION_FG;
    ThemeRole sel_bg_role = THEME_ROLE_SECONDARY_SELECTION_BG;
    ThemeRole cur_fg_role = THEME_ROLE_SECONDARY_CURSOR_FG;
    ThemeRole cur_bg_role = THEME_ROLE_SECONDARY_CURSOR_BG;
    if (primary) {
        sel_fg_role = THEME_ROLE_SELECTION_FG;
        sel_bg_role = THEME_ROLE_SELECTION_BG;
        cur_fg_role = THEME_ROLE_CURSOR_FG;
        cur_bg_role = THEME_ROLE_CURSOR_BG;
    }
    out_range->foreground = theme_role_color(theme, sel_fg_role);
    out_range->background = theme_role_color(theme, sel_bg_role);
    out_cursor->foreground = theme_role_color(theme, cur_fg_role);
    out_cursor->background = theme_role_color(theme, cur_bg_role);
}

/**
 * emit selection range and cursor cell spans for one selection index.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena used for cursor cell resolution.
 * @param index selection index inside the view selection set.
 * @param primary_cell cached primary cursor cell, or null in insert mode.
 * @param out_list destination span list.
 * @return success on completion, or a cursor resolution error.
 */
[[nodiscard]] static ExecStatus emit_indexed_selection(
    EditCtx* context,
    Arena* frame,
    u64 index,
    const CursorCell* primary_cell,
    SpanList* out_list
) {
    const SelectionSet* set = context->view->sel;
    Selection selection = sel_set_items(set)[index];
    u64 primary_index = sel_set_primary_index(set);
    bool is_primary = render_is_focused(context) && index == primary_index;
    SpanEntry range_style = { 0 };
    SpanEntry cursor_style = { 0 };
    selection_colors(context->ws->theme, is_primary, &range_style, &cursor_style);

    if (is_primary && context->ws->modal.mode == MODE_INSERT) {
        range_style.start = sel_start(selection);
        range_style.end = sel_end(selection);
        render_span_emit(out_list, range_style);
        return STATUS_OK;
    }

    CursorCell cell = { 0 };
    if (index == primary_index && primary_cell != nullptr) {
        cell = *primary_cell;
    } else {
        TRY(sel_cursor_cell(context->buf, frame, selection, &cell));
    }
    if (cell.start > sel_start(selection)) {
        range_style.start = sel_start(selection);
        range_style.end = cell.start;
        render_span_emit(out_list, range_style);
    }
    cursor_style.start = cell.start;
    cursor_style.end = cell.end;
    render_span_emit(out_list, cursor_style);
    if (sel_end(selection) > cell.end) {
        range_style.start = cell.end;
        range_style.end = sel_end(selection);
        render_span_emit(out_list, range_style);
    }
    return STATUS_OK;
}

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
) {
    u64 top = 0U;
    u64 bound = 0U;
    TRY(render_visible_bounds(context, &top, &bound));

    const SelectionSet* set = context->view->sel;
    const Selection* items = sel_set_items(set);
    u64 total = sel_set_count(set);
    u64 first = first_overlapping(set, top);
    u64 last = first;
    while (last < total && sel_start(items[last]) <= bound) {
        last += 1U;
    }

    void* raw = nullptr;
    u64 bytes = (last - first) * SPANS_PER_SELECTION * static_cast(u64, sizeof(LayoutSpan));
    TRY(arena_alloc(frame, bytes, 8U, &raw));
    *out_list = (SpanList){ .spans = raw };

    for (u64 index = first; index < last; index += 1U) {
        TRY(emit_indexed_selection(context, frame, index, primary_cell, out_list));
    }
    return STATUS_OK;
}

/**
 * compute the monotonic render deadline for incremental syntax highlighting.
 *
 * @param render_ns configured time budget in nanoseconds, or UINT64_MAX for unlimited.
 * @return absolute monotonic deadline in nanoseconds, or zero when unlimited.
 */
[[nodiscard]] static u64 highlight_deadline(u64 render_ns) {
    if (render_ns == UINT64_MAX) {
        return 0U;
    }
    return fs_monotonic_ns() + render_ns;
}

/**
 * advance and collect spans from the built-in lexer cache for one viewport range.
 *
 * @param context edit context for the target view.
 * @param top inclusive starting byte offset of visible text.
 * @param bound exclusive ending byte offset of visible text.
 * @param out_spans output receiving borrowed syntax spans.
 * @param out_count output receiving span count.
 * @return success on completion, or a syntax advance or collect error.
 */
[[nodiscard]] static ExecStatus collect_lexer_spans(
    EditCtx* context,
    u64 top,
    u64 bound,
    const SyntaxSpan** out_spans,
    u64* out_count
) {
    SyntaxCache* cache = context->slot->syntax;
    SyntaxBudget budget = {
        .max_lines = context->ws->timing.syntax_step_lines,
        .deadline_ns = highlight_deadline(context->ws->timing.syntax_render_ns),
    };
    syntax_want(cache, bound);
    TRY(syntax_advance(cache, context->buf, budget));
    SyntaxRangeSpec spec = { .top = top, .bound = bound };
    return syntax_collect(cache, context->buf, spec, out_spans, out_count);
}

/**
 * advance and collect spans from the tree-sitter grammar parser for one range.
 *
 * @param context edit context for the target view.
 * @param top inclusive starting byte offset of visible text.
 * @param bound exclusive ending byte offset of visible text.
 * @param out_spans output receiving borrowed syntax spans.
 * @param out_count output receiving span count.
 * @return success on completion, or a parse or collect error.
 */
[[nodiscard]] static ExecStatus collect_grammar_spans(
    EditCtx* context,
    u64 top,
    u64 bound,
    const SyntaxSpan** out_spans,
    u64* out_count
) {
    GrammarParse* parse = context->slot->gparse;
    u64 deadline = highlight_deadline(context->ws->timing.syntax_render_ns);
    TRY(grammar_parse_advance(parse, context->buf, deadline));
    GrammarSpanList list = { 0 };
    ByteRange range = range_new(byte_offset(top), byte_offset(bound));
    TRY(grammar_parse_collect(parse, context->ws->grammars, context->buf, range, &list));
    *out_spans = list.spans;
    *out_count = list.count;
    return STATUS_OK;
}

/**
 * build syntax highlight spans from the buffer grammar parser or built-in lexer.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing the returned span array.
 * @param out_list output receiving syntax spans for the visible range.
 * @return success on completion, or a highlighting or allocation error.
 */
[[nodiscard]] ExecStatus render_syntax_spans(EditCtx* context, Arena* frame, SpanList* out_list) {
    *out_list = (SpanList){ 0 };
    bool use_grammar = grammar_parse_is_active(context->slot->gparse);
    if (!use_grammar && syntax_cache_kind(context->slot->syntax) == LEXER_PLAIN) {
        return STATUS_OK;
    }
    u64 top = 0U;
    u64 bound = 0U;
    TRY(render_visible_bounds(context, &top, &bound));

    const SyntaxSpan* found = nullptr;
    u64 count = 0U;
    if (use_grammar) {
        TRY(collect_grammar_spans(context, top, bound, &found, &count));
    } else {
        TRY(collect_lexer_spans(context, top, bound, &found, &count));
    }
    if (count == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(frame, count * static_cast(u64, sizeof(LayoutSpan)), 8U, &raw));
    LayoutSpan* spans = raw;
    const Theme* theme = context->ws->theme;
    for (u64 index = 0U; index < count; index += 1U) {
        spans[index] = (LayoutSpan){
            .start = found[index].start,
            .end = found[index].end,
            .fg = theme_token_color(theme, found[index].kind),
            .bg = color_default(),
            .attrs = 0U,
        };
    }
    *out_list = (SpanList){
        .spans = spans,
        .count = count,
        .last_end = found[count - 1U].end,
    };
    return STATUS_OK;
}

/**
 * locate the first semantic token span whose end offset passes top.
 *
 * @param items semantic token span array sorted by position.
 * @param total number of entries in items.
 * @param top inclusive starting byte offset of visible text.
 * @return index of the first potentially visible semantic token.
 */
[[nodiscard]] static u64 first_semantic_visible(const SyntaxSpan* items, u64 total, u64 top) {
    u64 low = 0U;
    u64 high = total;
    while (low < high) {
        u64 middle = low + (high - low) / 2U;
        if (items[middle].end <= top) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

/**
 * check whether LSP semantic token highlighting applies to the active buffer.
 *
 * @param context edit context to inspect.
 * @return true when semantic tokens should be collected.
 */
[[nodiscard]] static bool semantic_enabled(const EditCtx* context) {
    if (!context->ws->options.ui.semantic_tokens) {
        return false;
    }
    bool use_grammar = grammar_parse_is_active(context->slot->gparse);
    bool plain_override = context->slot->syntax_overridden && !use_grammar;
    if (plain_override && syntax_cache_kind(context->slot->syntax) == LEXER_PLAIN) {
        return false;
    }
    return lsp_sem_count(lsp_doc_sem_tokens(context->slot->lsp)) > 0U;
}

/**
 * build semantic token highlight spans from LSP data when enabled.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing the returned span array.
 * @param out_list output receiving semantic spans for the visible range.
 * @return success on completion, or a buffer or allocation error.
 */
[[nodiscard]] ExecStatus render_semantic_spans(EditCtx* context, Arena* frame, SpanList* out_list) {
    *out_list = (SpanList){ 0 };
    if (!semantic_enabled(context)) {
        return STATUS_OK;
    }
    u64 top = 0U;
    u64 bound = 0U;
    TRY(render_visible_bounds(context, &top, &bound));
    if (top >= bound) {
        return STATUS_OK;
    }
    const LspSemanticTokens* tokens = lsp_doc_sem_tokens(context->slot->lsp);
    const SyntaxSpan* items = lsp_sem_items(tokens);
    u64 total = lsp_sem_count(tokens);
    u64 first = first_semantic_visible(items, total, top);
    u64 last = first;
    while (last < total && items[last].start < bound) {
        last += 1U;
    }
    if (first == last) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(frame, (last - first) * static_cast(u64, sizeof(LayoutSpan)), 8U, &raw));
    LayoutSpan* spans = raw;
    const Theme* theme = context->ws->theme;
    u64 count = 0U;
    for (u64 index = first; index < last; index += 1U) {
        u64 start = max_u64(items[index].start, top);
        u64 end = min_u64(items[index].end, bound);
        CellColor foreground = theme_token_color(theme, items[index].kind);
        if (start >= end || color_is_default(foreground)) {
            continue;
        }
        spans[count] = (LayoutSpan){
            .start = start,
            .end = end,
            .fg = foreground,
            .bg = color_default(),
            .attrs = 0U,
        };
        count += 1U;
    }
    if (count > 0U) {
        *out_list = (SpanList){
            .spans = spans,
            .count = count,
            .last_end = spans[count - 1U].end,
        };
    }
    return STATUS_OK;
}

/**
 * append a pre-styled span directly to the merged output array.
 *
 * @param out_list destination span list.
 * @param start inclusive starting byte offset.
 * @param end exclusive ending byte offset.
 * @param style colors and attributes to copy into the output span.
 */
static void merged_push(SpanList* out_list, u64 start, u64 end, const LayoutSpan* style) {
    out_list->spans[out_list->count] = (LayoutSpan){
        .start = start,
        .end = end,
        .fg = style->fg,
        .bg = style->bg,
        .attrs = style->attrs,
    };
    out_list->count += 1U;
}

/**
 * composite an overlay style over a base style and append the combined span.
 *
 * @param out_list destination span list.
 * @param start inclusive starting byte offset.
 * @param end exclusive ending byte offset.
 * @param under base style providing defaults for transparent overlay colors.
 * @param over overlay style whose non-default colors and attributes take priority.
 */
static void merged_push_over(
    SpanList* out_list,
    u64 start,
    u64 end,
    const LayoutSpan* under,
    const LayoutSpan* over
) {
    CellColor foreground = over->fg;
    if (color_is_default(foreground)) {
        foreground = under->fg;
    }
    CellColor background = over->bg;
    if (color_is_default(background)) {
        background = under->bg;
    }
    LayoutSpan style = {
        .fg = foreground,
        .bg = background,
        .attrs = narrow_u8(static_cast(u32, under->attrs) | over->attrs),
    };
    merged_push(out_list, start, end, &style);
}

/**
 * emit base spans strictly preceding limit and advance the cursor state.
 *
 * @param out_list destination span list.
 * @param cursor mutable traversal state over the base span list.
 * @param limit exclusive byte offset stopping point.
 */
static void flush_before(SpanList* out_list, SyntaxCursor* cursor, u64 limit) {
    while (cursor->index < cursor->count) {
        const LayoutSpan* under = &cursor->items[cursor->index];
        u64 low = max_u64(cursor->low, under->start);
        if (low >= under->end) {
            cursor->index += 1U;
            continue;
        }
        if (under->end <= limit) {
            merged_push(out_list, low, under->end, under);
            cursor->index += 1U;
            continue;
        }
        if (low < limit) {
            merged_push(out_list, low, limit, under);
            cursor->low = limit;
        }
        return;
    }
}

/**
 * composite one overlay span against overlapping base spans in order.
 *
 * @param out_list destination span list.
 * @param cursor mutable traversal state over the base span list.
 * @param over overlay span to apply on top of base spans.
 */
static void merge_one_over(SpanList* out_list, SyntaxCursor* cursor, const LayoutSpan* over) {
    flush_before(out_list, cursor, over->start);
    if (over->start == over->end) {
        merged_push(out_list, over->start, over->end, over);
        return;
    }
    u64 offset = over->start;
    while (offset < over->end) {
        while (cursor->index < cursor->count && cursor->items[cursor->index].end <= offset) {
            cursor->index += 1U;
        }
        if (cursor->index < cursor->count) {
            const LayoutSpan* under = &cursor->items[cursor->index];
            u64 low = max_u64(max_u64(cursor->low, under->start), offset);
            if (low < over->end) {
                if (low > offset) {
                    merged_push(out_list, offset, low, over);
                }
                u64 high = min_u64(under->end, over->end);
                merged_push_over(out_list, low, high, under, over);
                offset = high;
                cursor->low = high;
                continue;
            }
        }
        merged_push(out_list, offset, over->end, over);
        offset = over->end;
    }
}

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
) {
    if (base->count == 0U) {
        *out_list = *over;
        return STATUS_OK;
    }
    if (over->count == 0U) {
        *out_list = *base;
        return STATUS_OK;
    }
    u64 capacity = 3U * (base->count + over->count) + 4U;
    void* raw = nullptr;
    TRY(arena_alloc(frame, capacity * static_cast(u64, sizeof(LayoutSpan)), 8U, &raw));
    *out_list = (SpanList){ .spans = raw };

    SyntaxCursor cursor = { .items = base->spans, .count = base->count };
    for (u64 index = 0U; index < over->count; index += 1U) {
        merge_one_over(out_list, &cursor, &over->spans[index]);
    }
    flush_before(out_list, &cursor, UINT64_MAX);
    return STATUS_OK;
}
