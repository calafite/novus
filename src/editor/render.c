/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
 */
#include "editor/render.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/filter.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/job.h"
#include "editor/picker.h"
#include "editor/popup.h"
#include "editor/tree.h"
#include "editor/workspace.h"
#include "grammar/parse.h"
#include "selection/cursor.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "lsp/diag.h"
#include "lsp/overlay.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/grid.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "ui/githead.h"
#include "ui/icons.h"
#include "ui/paint.h"
#include "ui/statusline.h"
#include "ui/tabline.h"
#include "ui/tree_view.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t STATUS_LINE_CAP = 1024;
constexpr uint64_t STATUS_PATH_MIN = 12;
constexpr uint64_t STATUS_TAIL_LEAD = 3;
constexpr uint64_t SPANS_PER_SELECTION = 3;

typedef struct {
    uint8_t data[STATUS_LINE_CAP];
    uint32_t len;
} StatusLine;

CursorShape render_cursor_shape(const Workspace* ws) {
    assert(ws != nullptr);
    switch (ws->mode) {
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

static bool is_focused(const EditCtx* ed) {
    return view_id_eq(ed->view_id, ed->ws->focus);
}

static ExecStatus resolve_primary_cursor(
    const EditCtx* ed,
    Arena* frame,
    uint64_t* out_byte,
    CursorCell* out_cell,
    bool* out_has_cell
) {
    Selection primary = sel_set_primary(ed->view->sel);
    if (ed->ws->mode == MODE_INSERT && is_focused(ed)) {
        *out_byte = min_u64(primary.head, buffer_total_bytes(ed->buf));
        *out_has_cell = false;
        return STATUS_OK;
    }
    ExecStatus st = sel_cursor_cell(ed->buf, frame, primary, out_cell);
    *out_byte = out_cell->start;
    *out_has_cell = true;
    return st;
}

typedef struct {
    LayoutSpan* spans;
    uint64_t count;
    uint64_t last_end;
} SpanList;

static void span_emit(SpanList* list, uint64_t start, uint64_t end, CellColor fg, CellColor bg) {
    bool was_empty = start == end;
    uint64_t clipped = max_u64(start, list->last_end);
    if (was_empty ? clipped != start : clipped >= end) {
        return;
    }
    list->spans[list->count] = (LayoutSpan){
        .start = clipped,
        .end = end,
        .fg = fg,
        .bg = bg,
        .attrs = 0,
    };
    list->count += 1U;
    list->last_end = end;
}

static uint64_t first_overlapping(const SelectionSet* set, uint64_t top) {
    const Selection* items = sel_set_items(set);
    uint64_t lo = 0;
    uint64_t hi = sel_set_count(set);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (sel_end(items[mid]) < top) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static ExecStatus visible_byte_bounds(const EditCtx* ed, uint64_t* out_top, uint64_t* out_bound) {
    uint64_t total = buffer_total_bytes(ed->buf);
    uint64_t line = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(
        ed->buf, min_u64(ed->view->anchor.top_line_byte, total), &line, &line_start
    );
    if (st != STATUS_OK) {
        return st;
    }
    *out_top = line_start;
    uint64_t end_line = line + editor_view_rows(ed);
    if (end_line >= buffer_line_count(ed->buf)) {
        *out_bound = total;
        return STATUS_OK;
    }
    return buffer_line_start(ed->buf, end_line, out_bound);
}

static ExecStatus build_spans(
    EditCtx* ed,
    Arena* frame,
    const CursorCell* primary_cell,
    SpanList* list
) {
    uint64_t top = 0;
    uint64_t bound = 0;
    ExecStatus st = visible_byte_bounds(ed, &top, &bound);
    if (st != STATUS_OK) {
        return st;
    }
    const Selection* items = sel_set_items(ed->view->sel);
    uint64_t total = sel_set_count(ed->view->sel);
    uint64_t first = first_overlapping(ed->view->sel, top);
    uint64_t last = first;
    while (last < total && sel_start(items[last]) <= bound) {
        last += 1U;
    }
    void* raw = nullptr;
    st = arena_alloc(
        frame, (last - first) * SPANS_PER_SELECTION * (uint64_t)sizeof(LayoutSpan), 8, &raw
    );
    if (st != STATUS_OK) {
        return st;
    }
    *list = (SpanList){ .spans = raw };
    const Theme* theme = ed->ws->theme;
    for (uint64_t i = first; i < last; i += 1U) {
        bool primary = is_focused(ed) && i == sel_set_primary_index(ed->view->sel);
        Selection sel = items[i];
        CellColor sel_fg = theme_role_color(
            theme, primary ? THEME_ROLE_SELECTION_FG : THEME_ROLE_SECONDARY_SELECTION_FG
        );
        CellColor sel_bg = theme_role_color(
            theme, primary ? THEME_ROLE_SELECTION_BG : THEME_ROLE_SECONDARY_SELECTION_BG
        );
        CellColor cur_fg = theme_role_color(
            theme, primary ? THEME_ROLE_CURSOR_FG : THEME_ROLE_SECONDARY_CURSOR_FG
        );
        CellColor cur_bg = theme_role_color(
            theme, primary ? THEME_ROLE_CURSOR_BG : THEME_ROLE_SECONDARY_CURSOR_BG
        );
        if (primary && ed->ws->mode == MODE_INSERT) {
            span_emit(list, sel_start(sel), sel_end(sel), sel_fg, sel_bg);
            continue;
        }
        CursorCell cell = { 0 };
        if (i == sel_set_primary_index(ed->view->sel) && primary_cell != nullptr) {
            cell = *primary_cell;
        } else {
            st = sel_cursor_cell(ed->buf, frame, sel, &cell);
            if (st != STATUS_OK) {
                return st;
            }
        }
        if (cell.start > sel_start(sel)) {
            span_emit(list, sel_start(sel), cell.start, sel_fg, sel_bg);
        }
        span_emit(list, cell.start, cell.end, cur_fg, cur_bg);
        if (sel_end(sel) > cell.end) {
            span_emit(list, cell.end, sel_end(sel), sel_fg, sel_bg);
        }
    }
    return STATUS_OK;
}

static ExecStatus collect_lexer_spans(
    EditCtx* ed,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** found,
    uint64_t* count
) {
    SyntaxCache* cache = ed->slot->syntax;
    uint64_t render_ns = ed->ws->syntax_render_ns;
    SyntaxBudget budget = {
        .max_lines = ed->ws->syntax_step_lines,
        .deadline_ns = render_ns == UINT64_MAX ? 0 : fs_monotonic_ns() + render_ns,
    };
    syntax_want(cache, bound);
    ExecStatus st = syntax_advance(cache, ed->buf, budget);
    if (st != STATUS_OK) {
        return st;
    }
    return syntax_collect(
        cache, ed->buf, (SyntaxRangeSpec){ .top = top, .bound = bound }, found, count
    );
}

static ExecStatus collect_grammar_spans(
    EditCtx* ed,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** found,
    uint64_t* count
) {
    GrammarParse* parse = ed->slot->gparse;
    uint64_t render_ns = ed->ws->syntax_render_ns;
    uint64_t deadline = render_ns == UINT64_MAX ? 0 : fs_monotonic_ns() + render_ns;
    ExecStatus st = grammar_parse_advance(parse, ed->buf, deadline);
    if (st != STATUS_OK) {
        return st;
    }
    GrammarSpanList list = { 0 };
    st = grammar_parse_collect(
        parse, ed->ws->grammars, ed->buf, range_new(byte_offset(top), byte_offset(bound)), &list
    );
    *found = list.spans;
    *count = list.count;
    return st;
}

static ExecStatus build_syntax_spans(EditCtx* ed, Arena* frame, SpanList* list) {
    *list = (SpanList){ 0 };
    bool grammar = grammar_parse_is_active(ed->slot->gparse);
    if (!grammar && syntax_cache_kind(ed->slot->syntax) == LEXER_PLAIN) {
        return STATUS_OK;
    }
    uint64_t top = 0;
    uint64_t bound = 0;
    ExecStatus st = visible_byte_bounds(ed, &top, &bound);
    if (st != STATUS_OK) {
        return st;
    }
    const SyntaxSpan* found = nullptr;
    uint64_t count = 0;
    st = grammar ? collect_grammar_spans(ed, top, bound, &found, &count)
                 : collect_lexer_spans(ed, top, bound, &found, &count);
    if (st != STATUS_OK || count == 0) {
        return st;
    }
    void* raw = nullptr;
    st = arena_alloc(frame, count * (uint64_t)sizeof(LayoutSpan), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    LayoutSpan* spans = raw;
    const Theme* theme = ed->ws->theme;
    for (uint64_t i = 0; i < count; i += 1U) {
        spans[i] = (LayoutSpan){
            .start = found[i].start,
            .end = found[i].end,
            .fg = theme_token_color(theme, found[i].kind),
            .bg = color_default(),
            .attrs = 0,
        };
    }
    *list = (SpanList){ .spans = spans, .count = count, .last_end = found[count - 1U].end };
    return STATUS_OK;
}

static ExecStatus build_semantic_spans(EditCtx* ed, Arena* frame, SpanList* list) {
    *list = (SpanList){ 0 };
    if (!ed->ws->options.ui.semantic_tokens) {
        return STATUS_OK;
    }
    bool grammar = grammar_parse_is_active(ed->slot->gparse);
    if (ed->slot->syntax_overridden && !grammar
        && syntax_cache_kind(ed->slot->syntax) == LEXER_PLAIN) {
        return STATUS_OK;
    }
    const LspSemanticTokens* sem = &ed->slot->lsp.sem_tokens;
    uint64_t total = lsp_sem_count(sem);
    if (total == 0) {
        return STATUS_OK;
    }
    uint64_t top = 0;
    uint64_t bound = 0;
    ExecStatus st = visible_byte_bounds(ed, &top, &bound);
    if (st != STATUS_OK || top >= bound) {
        return st;
    }
    const SyntaxSpan* items = lsp_sem_items(sem);
    uint64_t lo = 0;
    uint64_t hi = total;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (items[mid].end <= top) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    uint64_t first = lo;
    uint64_t last = first;
    while (last < total && items[last].start < bound) {
        last += 1U;
    }
    if (first == last) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    st = arena_alloc(frame, (last - first) * (uint64_t)sizeof(LayoutSpan), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    LayoutSpan* spans = raw;
    const Theme* theme = ed->ws->theme;
    uint64_t out_count = 0;
    for (uint64_t i = first; i < last; i += 1U) {
        uint64_t start = max_u64(items[i].start, top);
        uint64_t end = min_u64(items[i].end, bound);
        if (start >= end) {
            continue;
        }
        CellColor fg = theme_token_color(theme, items[i].kind);
        if (color_is_default(fg)) {
            continue;
        }
        spans[out_count] = (LayoutSpan){
            .start = start,
            .end = end,
            .fg = fg,
            .bg = color_default(),
            .attrs = 0,
        };
        out_count += 1U;
    }
    if (out_count > 0) {
        *list = (SpanList){
            .spans = spans,
            .count = out_count,
            .last_end = spans[out_count - 1U].end,
        };
    }
    return STATUS_OK;
}

typedef struct {
    const LayoutSpan* items;
    uint64_t count;
    uint64_t idx;
    uint64_t lo;
} SyntaxCursor;

static void merged_push(SpanList* out, uint64_t start, uint64_t end, const LayoutSpan* style) {
    out->spans[out->count] = (LayoutSpan){
        .start = start,
        .end = end,
        .fg = style->fg,
        .bg = style->bg,
        .attrs = style->attrs,
    };
    out->count += 1U;
}

static void merged_push_over(
    SpanList* out,
    uint64_t start,
    uint64_t end,
    const LayoutSpan* under,
    const LayoutSpan* over
) {
    LayoutSpan style = {
        .fg = color_is_default(over->fg) ? under->fg : over->fg,
        .bg = color_is_default(over->bg) ? under->bg : over->bg,
        .attrs = u8_from_u32((uint32_t)under->attrs | over->attrs),
    };
    merged_push(out, start, end, &style);
}

static void syntax_flush_before(SpanList* out, SyntaxCursor* sc, uint64_t limit) {
    while (sc->idx < sc->count) {
        const LayoutSpan* under = &sc->items[sc->idx];
        uint64_t lo = max_u64(sc->lo, under->start);
        if (lo >= under->end) {
            sc->idx += 1U;
        } else if (under->end <= limit) {
            merged_push(out, lo, under->end, under);
            sc->idx += 1U;
        } else {
            if (lo < limit) {
                merged_push(out, lo, limit, under);
                sc->lo = limit;
            }
            return;
        }
    }
}

static void merge_one_over(SpanList* out, SyntaxCursor* sc, const LayoutSpan* over) {
    syntax_flush_before(out, sc, over->start);
    if (over->start == over->end) {
        merged_push(out, over->start, over->end, over);
        return;
    }
    uint64_t cur = over->start;
    while (cur < over->end) {
        while (sc->idx < sc->count && sc->items[sc->idx].end <= cur) {
            sc->idx += 1U;
        }
        if (sc->idx < sc->count) {
            const LayoutSpan* under = &sc->items[sc->idx];
            uint64_t lo = max_u64(max_u64(sc->lo, under->start), cur);
            if (lo < over->end) {
                if (lo > cur) {
                    merged_push(out, cur, lo, over);
                }
                uint64_t hi = min_u64(under->end, over->end);
                merged_push_over(out, lo, hi, under, over);
                cur = hi;
                sc->lo = hi;
                continue;
            }
        }
        merged_push(out, cur, over->end, over);
        cur = over->end;
    }
}

constexpr uint64_t DIAG_BACKSCAN_MAX = 64;

static CellColor diag_color(const Theme* theme, LspSeverity severity) {
    switch (severity) {
    case LSP_SEV_ERROR:
        return theme_role_color(theme, THEME_ROLE_DIAG_ERROR);
    case LSP_SEV_WARNING:
        return theme_role_color(theme, THEME_ROLE_DIAG_WARNING);
    case LSP_SEV_INFO:
        return theme_role_color(theme, THEME_ROLE_DIAG_INFO);
    case LSP_SEV_HINT:
        return theme_role_color(theme, THEME_ROLE_DIAG_HINT);
    }
    return color_default();
}

static uint8_t diag_glyph(LspSeverity severity) {
    switch (severity) {
    case LSP_SEV_ERROR:
        return 'E';
    case LSP_SEV_WARNING:
        return 'W';
    case LSP_SEV_INFO:
        return 'I';
    case LSP_SEV_HINT:
        return 'H';
    }
    return '?';
}

typedef struct {
    LayoutMark* marks;
    uint64_t mark_count;
} MarkList;

static uint64_t diag_first_visible(const LspDiagSet* set, uint64_t top) {
    const LspDiag* items = lsp_diags_items(set);
    uint64_t lo = 0;
    uint64_t hi = lsp_diags_count(set);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (items[mid].start < top) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    uint64_t first = lo;
    for (uint64_t back = 1; back <= DIAG_BACKSCAN_MAX && back <= lo; back += 1U) {
        if (lsp_diag_cover_end(&items[lo - back]) > top) {
            first = lo - back;
        }
    }
    return first;
}

static ExecStatus build_diag_spans(
    const EditCtx* ed,
    Arena* frame,
    SpanList* list,
    MarkList* marks
) {
    *list = (SpanList){ 0 };
    *marks = (MarkList){ 0 };
    const LspDiagSet* set = &ed->slot->lsp.diags;
    uint64_t total = lsp_diags_count(set);
    if (total == 0) {
        return STATUS_OK;
    }
    uint64_t top = 0;
    uint64_t bound = 0;
    ExecStatus st = visible_byte_bounds(ed, &top, &bound);
    if (st != STATUS_OK) {
        return st;
    }
    const LspDiag* items = lsp_diags_items(set);
    uint64_t first = diag_first_visible(set, top);
    uint64_t last = first;
    while (last < total && items[last].start < bound) {
        last += 1U;
    }
    void* raw_spans = nullptr;
    void* raw_marks = nullptr;
    uint64_t room = (last - first) + 1U;
    st = arena_alloc(frame, room * (uint64_t)sizeof(LayoutSpan), 8, &raw_spans);
    if (st == STATUS_OK) {
        st = arena_alloc(frame, room * (uint64_t)sizeof(LayoutMark), 8, &raw_marks);
    }
    if (st != STATUS_OK) {
        return st;
    }
    list->spans = raw_spans;
    marks->marks = raw_marks;
    const Theme* theme = ed->ws->theme;
    for (uint64_t i = first; i < last; i += 1U) {
        CellColor color = diag_color(theme, items[i].severity);
        if (items[i].start >= top) {
            marks->marks[marks->mark_count] = (LayoutMark){
                .byte = items[i].start,
                .fg = color,
                .glyph = diag_glyph(items[i].severity),
                .rank = (uint8_t)items[i].severity,
            };
            marks->mark_count += 1U;
        }
        uint64_t before = list->count;
        span_emit(list, items[i].start, lsp_diag_cover_end(&items[i]), color, color_default());
        if (list->count > before) {
            list->spans[list->count - 1U].attrs = CELL_ATTR_UNDERLINE;
        }
    }
    return STATUS_OK;
}

constexpr uint8_t GIT_MARK_RANK = 8;

/*
 * picks the one-byte gutter glyph of a region kind. plain ASCII is used because a gutter mark
 * is a single byte wide.
 */
static uint8_t git_glyph(GitHunkKind kind) {
    switch (kind) {
    case GIT_HUNK_ADDED:
        return '+';
    case GIT_HUNK_MODIFIED:
        return '~';
    case GIT_HUNK_REMOVED:
        return '_';
    }
    return '?';
}

/* picks the theme color of a region kind. */
static CellColor git_color(const Theme* theme, GitHunkKind kind) {
    switch (kind) {
    case GIT_HUNK_ADDED:
        return theme_role_color(theme, THEME_ROLE_GIT_ADD);
    case GIT_HUNK_MODIFIED:
        return theme_role_color(theme, THEME_ROLE_GIT_CHANGE);
    case GIT_HUNK_REMOVED:
        return theme_role_color(theme, THEME_ROLE_GIT_DELETE);
    }
    return color_default();
}

/*
 * appends one mark per visible line a changed region covers, in line order. a removed region
 * covers no lines, so it marks the line it sits on. the room limit keeps regions that touch the
 * same line from overflowing the array. fails only when a line cannot be located.
 */
static ExecStatus push_hunk_marks(
    const EditCtx* ed,
    const GitHunk* hunk,
    uint64_t top_line,
    uint64_t end_line,
    uint64_t room,
    MarkList* marks
) {
    uint64_t first = (uint64_t)hunk->start_line - 1U;
    uint64_t last = first + (hunk->line_count == 0 ? 1U : (uint64_t)hunk->line_count);
    first = first < top_line ? top_line : first;
    last = min_u64(last, end_line);
    CellColor color = git_color(ed->ws->theme, hunk->kind);
    for (uint64_t line = first; line < last && marks->mark_count < room; line += 1U) {
        uint64_t byte = 0;
        ExecStatus st = buffer_line_start(ed->buf, line, &byte);
        if (st != STATUS_OK) {
            return st;
        }
        marks->marks[marks->mark_count] = (LayoutMark){
            .byte = byte,
            .fg = color,
            .glyph = git_glyph(hunk->kind),
            .rank = GIT_MARK_RANK,
        };
        marks->mark_count += 1U;
    }
    return STATUS_OK;
}

/*
 * builds the gutter marks of the buffer's git regions for the visible lines only. nothing is
 * built when the option is off or the buffer has no regions. the marks come out sorted by
 * position because the regions are sorted and are walked in order. memory comes from the
 * frame arena.
 */
static ExecStatus build_git_marks(const EditCtx* ed, Arena* frame, MarkList* marks) {
    *marks = (MarkList){ 0 };
    const GitSignSlot* signs = &ed->slot->signs;
    if (!ed->ws->options.ui.git_signs || signs->count == 0) {
        return STATUS_OK;
    }
    uint64_t total = buffer_total_bytes(ed->buf);
    uint64_t top_line = 0;
    uint64_t top_start = 0;
    ExecStatus st = buffer_byte_to_line(
        ed->buf, min_u64(ed->view->anchor.top_line_byte, total), &top_line, &top_start
    );
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t end_line = min_u64(top_line + editor_view_rows(ed), buffer_line_count(ed->buf));
    uint64_t room = end_line - top_line;
    if (room == 0) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    st = arena_alloc(frame, room * (uint64_t)sizeof(LayoutMark), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    marks->marks = raw;
    const GitHunkList* list = gsign_slot_list(signs);
    uint32_t count = git_hunk_list_count(list);
    for (uint32_t i = 0; i < count; i += 1U) {
        GitHunk hunk = git_hunk_list_at(list, i);
        if ((uint64_t)hunk.start_line > end_line) {
            break;
        }
        st = push_hunk_marks(ed, &hunk, top_line, end_line, room, marks);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

/*
 * merges two mark lists that are each sorted by position into one sorted list. on equal
 * positions the first list goes first. when one list is empty the other is used as is.
 */
static ExecStatus merge_marks(Arena* frame, MarkList first, MarkList second, MarkList* out) {
    if (second.mark_count == 0 || first.mark_count == 0) {
        *out = first.mark_count == 0 ? second : first;
        return STATUS_OK;
    }
    uint64_t total = first.mark_count + second.mark_count;
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, total * (uint64_t)sizeof(LayoutMark), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    *out = (MarkList){ .marks = raw };
    uint64_t a = 0;
    uint64_t b = 0;
    while (a < first.mark_count || b < second.mark_count) {
        bool take_first = b == second.mark_count
                          || (a < first.mark_count && first.marks[a].byte <= second.marks[b].byte);
        out->marks[out->mark_count] = take_first ? first.marks[a] : second.marks[b];
        out->mark_count += 1U;
        a += take_first ? 1U : 0U;
        b += take_first ? 0U : 1U;
    }
    return STATUS_OK;
}

static ExecStatus merge_spans(
    Arena* frame,
    const SpanList* syntax,
    const SpanList* over,
    SpanList* out
) {
    if (syntax->count == 0 || over->count == 0) {
        *out = syntax->count == 0 ? *over : *syntax;
        return STATUS_OK;
    }
    uint64_t cap = 3U * (syntax->count + over->count) + 4U;
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, cap * (uint64_t)sizeof(LayoutSpan), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    *out = (SpanList){ .spans = raw };
    SyntaxCursor sc = { .items = syntax->spans, .count = syntax->count };
    for (uint64_t i = 0; i < over->count; i += 1U) {
        merge_one_over(out, &sc, &over->spans[i]);
    }
    syntax_flush_before(out, &sc, UINT64_MAX);
    return STATUS_OK;
}

static void status_append(StatusLine* line, ByteSlice text) {
    uint64_t room = (uint64_t)STATUS_LINE_CAP - line->len;
    uint64_t take = min_u64(text.len, room);
    core_memcpy(line->data + line->len, text.ptr, take);
    line->len += u32_from_u64(take);
}

static void status_append_cstr(StatusLine* line, const char* text) {
    status_append(line, slice_from_cstr(text));
}

static void status_append_u64(StatusLine* line, uint64_t value) {
    uint8_t digits[20];
    uint32_t count = 0;
    do {
        digits[count] = u8_from_u64('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0);
    for (uint32_t i = count; i > 0; i -= 1U) {
        status_append(line, slice_from_parts(&digits[i - 1U], 1));
    }
}

static void status_append_path(StatusLine* line, const EditCtx* ed) {
    ByteSlice path = buffer_file_path(ed->buf);
    uint64_t budget = max_u64((uint64_t)ed->view->rect.w / 3U, STATUS_PATH_MIN);
    if (path.len <= budget) {
        status_append(line, path);
        return;
    }
    uint64_t skip = path.len - budget;
    while (skip < path.len && (path.ptr[skip] & 0xC0U) == 0x80U) {
        skip += 1U;
    }
    status_append_cstr(line, "...");
    status_append(line, slice_drop(path, skip));
}

static const char* mode_label(EditorMode mode) {
    switch (mode) {
    case MODE_NORMAL:
        return "NOR";
    case MODE_SELECT:
        return "SEL";
    case MODE_INSERT:
        return "INS";
    case MODE_COMMAND:
        return "CMD";
    case MODE_PICKER:
        return "PCK";
    }
    return "???";
}

static void status_append_pending(StatusLine* line, const EditCtx* ed) {
    if (ed->ws->count > 0) {
        status_append_u64(line, ed->ws->count);
    }
    if (ed->ws->reg_char != 0) {
        status_append_cstr(line, "\"");
        status_append(line, slice_from_parts(&ed->ws->reg_char, 1));
    }
    status_append(line, slice_from_parts(ed->ws->pending_keys, ed->ws->pending_len));
}

static const char* structural_label(StructOp op) {
    switch (op) {
    case STRUCT_SELECT:
        return " | selecting ";
    case STRUCT_SPLIT:
        return " | splitting ";
    case STRUCT_KEEP:
    case STRUCT_REMOVE:
        return " | filtering ";
    case STRUCT_SUBSTITUTE:
        return " | substituting ";
    }
    return "";
}

static const char* job_label(const Job* job) {
    switch (job->kind) {
    case JOB_NONE:
        return "";
    case JOB_SEARCH:
        return " | searching ";
    case JOB_STRUCTURAL:
        return structural_label(job->structural.op);
    }
    return "";
}

static void status_append_diag_counts(StatusLine* line, const LspDiagSet* set) {
    static const char LETTERS[] = "EWIH";
    bool first = true;
    for (uint32_t sev = LSP_SEV_ERROR; sev <= (uint32_t)LSP_SEV_HINT; sev += 1U) {
        if (set->counts[sev] == 0) {
            continue;
        }
        status_append_cstr(line, first ? " | " : " ");
        first = false;
        status_append(line, slice_from_parts((const uint8_t*)&LETTERS[sev - 1U], 1));
        status_append_u64(line, set->counts[sev]);
    }
}

static void status_append_diag_message(StatusLine* line, const LspDiagSet* set, uint64_t pos) {
    uint64_t idx = lsp_diags_at(set, pos);
    if (idx == UINT64_MAX) {
        return;
    }
    ByteSlice text = lsp_diag_message(set, &lsp_diags_items(set)[idx]);
    uint64_t eol = text.len;
    (void)slice_find_byte(text, '\n', &eol);
    status_append_cstr(line, " | ");
    status_append(line, slice_take(text, eol));
}

constexpr uint32_t CRUMB_MIN_CELLS = 12;
constexpr uint32_t CRUMB_ELLIPSIS_CELLS = 1;

/*
 * "mod > impl > fn" for the symbols around pos, cut from the left to fit budget cells: outer names
 * go first and an ellipsis marks the cut; when even the innermost name is too long it is cut on
 * the right instead.
 */
static ExecStatus breadcrumb_text(
    Arena* frame,
    const LspSymbols* symbols,
    uint64_t pos,
    uint32_t budget,
    WidthMode wm,
    ByteSlice* out
) {
    ByteSlice names[LSP_SYMBOL_CHAIN_MAX];
    uint32_t n = lsp_symbol_chain(symbols, pos, names);
    *out = slice_empty();
    if (n == 0) {
        return STATUS_OK;
    }
    static const char SEP[] = " > ";
    constexpr uint32_t SEP_CELLS = 3;
    uint32_t first = 0;
    uint32_t used = 0;
    for (uint32_t i = n; i > 0; i -= 1U) {
        uint32_t add = ui_text_cols(names[i - 1U], wm) + (i < n ? SEP_CELLS : 0U);
        uint32_t cut_marker = i > 1U ? CRUMB_ELLIPSIS_CELLS + SEP_CELLS : 0U;
        if (used + add + cut_marker > budget && i < n) {
            break;
        }
        used += add;
        first = i - 1U;
    }
    uint64_t total = 0;
    for (uint32_t i = first; i < n; i += 1U) {
        total += names[i].len + (i > first ? 3U : 0U);
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, total + 8U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = raw;
    uint64_t len = 0;
    if (first > 0) {
        static const uint8_t DOTS[] = { 0xE2, 0x80, 0xA6 };
        for (uint32_t k = 0; k < 3U; k += 1U) {
            dst[len] = DOTS[k];
            len += 1U;
        }
    }
    for (uint32_t i = first; i < n; i += 1U) {
        if (i > first || first > 0) {
            for (uint32_t k = 0; k < 3U; k += 1U) {
                dst[len] = (uint8_t)SEP[k];
                len += 1U;
            }
        }
        ByteSlice name = names[i];
        if (i + 1U == n && first + 1U == n) {
            name = ui_text_fit(name, max_u32(budget, 1U), wm);
        }
        for (uint64_t k = 0; k < name.len; k += 1U) {
            dst[len] = name.ptr[k];
            len += 1U;
        }
    }
    *out = slice_from_parts(dst, len);
    return STATUS_OK;
}

static ByteSlice encoding_label(const Buffer* buf) {
    if (buffer_has_bom(buf)) {
        return slice_from_cstr(buffer_is_crlf(buf) ? "BOM CRLF" : "BOM");
    }
    return buffer_is_crlf(buf) ? slice_from_cstr("CRLF") : slice_empty();
}

static void status_append_tail(StatusLine* line, const EditCtx* ed, uint64_t cursor_byte) {
    if (ed->ws->count > 0 || ed->ws->reg_char != 0 || ed->ws->pending != PENDING_NONE) {
        status_append_cstr(line, " | ");
        status_append_pending(line, ed);
    }
    if (!ed->view->cfg.wrap) {
        status_append_cstr(line, " | nowrap");
    }
    ByteSlice encoding = encoding_label(ed->buf);
    if (!ed->ws->options.ui.powerline && encoding.len > 0) {
        status_append_cstr(line, " | ");
        status_append(line, encoding);
    }
    if (editor_has_jobs(ed->ws) && view_id_eq(ed->ws->job.view, ed->view_id)) {
        status_append_cstr(line, job_label(&ed->ws->job));
        status_append_u64(line, job_progress_percent(ed->ws));
        status_append_cstr(line, "%");
    }
    if (editor_has_filter(ed->ws)) {
        uint64_t done = 0;
        uint64_t total = 0;
        filter_progress(ed->ws, &done, &total);
        bool pending = ed->ws->filter.phase == FILTER_READY;
        status_append_cstr(line, pending ? " | filter pending " : " | filtering ");
        status_append_u64(line, done);
        status_append_cstr(line, "/");
        status_append_u64(line, total);
    }
    if (ginst_has_active(ed->ws)) {
        status_append_cstr(line, " | installing ");
        status_append_cstr(line, ed->ws->ginst.spec.name);
    }
    if (ed->ws->message_len > 0) {
        status_append_cstr(line, " | ");
        status_append(line, slice_from_parts(ed->ws->message, ed->ws->message_len));
    } else {
        status_append_diag_message(line, &ed->slot->lsp.diags, cursor_byte);
    }
}

static ExecStatus cursor_position(
    const EditCtx* ed,
    uint64_t cursor_byte,
    uint64_t* out_line,
    uint64_t* out_col
) {
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(ed->buf, cursor_byte, out_line, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    Scan scan = { 0 };
    scan_init(&scan, ed->buf);
    *out_col = scan_column_of(
        &scan, ed->view->cfg.tabstop, ed->view->cfg.width_mode, line_start, cursor_byte
    );
    return scan.status;
}

static ExecStatus build_status(const EditCtx* ed, uint64_t cursor_byte, StatusLine* line) {
    bool focused = is_focused(ed);
    uint64_t line_idx = 0;
    uint64_t col = 0;
    ExecStatus st = cursor_position(ed, cursor_byte, &line_idx, &col);
    if (st != STATUS_OK) {
        return st;
    }
    status_append_cstr(line, " ");
    if (focused) {
        status_append_cstr(line, mode_label(ed->ws->mode));
        status_append_cstr(line, " ");
    }
    if (buffer_file_path(ed->buf).len == 0) {
        status_append_cstr(line, "[No Name]");
    } else {
        status_append_path(line, ed);
    }
    if (ws_buffer_dirty(ed->ws, ed->view->buffer)) {
        status_append_cstr(line, " [+]");
    }
    status_append_cstr(line, " | ");
    status_append_u64(line, line_idx + 1U);
    status_append_cstr(line, ":");
    status_append_u64(line, col + 1U);
    status_append_cstr(line, " | ");
    uint64_t sel_count = sel_set_count(ed->view->sel);
    status_append_u64(line, sel_count);
    status_append_cstr(line, sel_count == 1 ? " sel" : " sels");
    status_append_diag_counts(line, &ed->slot->lsp.diags);
    if (!focused) {
        return STATUS_OK;
    }
    status_append_tail(line, ed, cursor_byte);
    return STATUS_OK;
}

static StatusMode status_mode(const EditCtx* ed) {
    if (!is_focused(ed)) {
        return STATUS_MODE_NORMAL;
    }
    switch (ed->ws->mode) {
    case MODE_NORMAL:
    case MODE_PICKER:
        return STATUS_MODE_NORMAL;
    case MODE_INSERT:
        return STATUS_MODE_INSERT;
    case MODE_SELECT:
        return STATUS_MODE_SELECT;
    case MODE_COMMAND:
        return STATUS_MODE_COMMAND;
    }
    return STATUS_MODE_NORMAL;
}

static ExecStatus draw_powerline(
    const EditCtx* ed,
    CellGrid* grid,
    Arena* frame,
    uint64_t cursor_byte
) {
    Workspace* ws = ed->ws;
    BufferSlot* slot = ed->slot;
    uint64_t line_idx = 0;
    uint64_t col = 0;
    ExecStatus st = cursor_position(ed, cursor_byte, &line_idx, &col);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice path = buffer_file_path(ed->buf);
    if (!slot->git_fresh) {
        st = git_head_read(frame, path, &slot->git);
        if (st != STATUS_OK) {
            return st;
        }
        slot->git_fresh = true;
    }
    StatusLine tail = { 0 };
    if (is_focused(ed)) {
        status_append_tail(&tail, ed, cursor_byte);
    }
    ByteSlice extra = slice_from_parts(tail.data, tail.len);
    extra = extra.len >= STATUS_TAIL_LEAD ? slice_drop(extra, STATUS_TAIL_LEAD) : extra;
    ByteSlice language = slice_empty();
    bool has_language = ws_buffer_language(ws, slot, &language);
    uint64_t lines = buffer_line_count(ed->buf);
    ByteSlice symbol = slice_empty();
    if (slot->lsp.state == LSP_DOC_OPEN) {
        uint32_t budget = max_u32(CRUMB_MIN_CELLS, ed->view->rect.w / 3U);
        st = breadcrumb_text(
            frame, &slot->lsp.symbols, cursor_byte, budget, ed->view->cfg.width_mode, &symbol
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    StatusInfo info = {
        .mode = status_mode(ed),
        .focused = is_focused(ed),
        .git = slot->git,
        .errors = slot->lsp.diags.counts[LSP_SEV_ERROR],
        .warnings = slot->lsp.diags.counts[LSP_SEV_WARNING],
        .path = path.len == 0 ? slice_from_cstr("[No Name]") : path,
        .symbol = symbol,
        .language = has_language ? language : slice_empty(),
        .encoding = encoding_label(ed->buf),
        .language_icon = has_language ? icon_for_language(language) : ICON_FILE_GENERIC,
        .file_icon = path.len == 0 ? ICON_FILE_GENERIC : icon_for_path(path),
        .selections = sel_set_count(ed->view->sel),
        .percent = u32_from_u64(lines == 0 ? 0U : (line_idx + 1U) * 100U / lines),
        .line = line_idx + 1U,
        .column = col + 1U,
        .clock_minute = ws->options.ui.clock ? ws->clock_minute : -1,
        .extra = extra,
        .extra_error = is_focused(ed) && ws->message_len > 0 && ws->message_is_error,
        .dirty = ws_buffer_dirty(ws, ed->view->buffer),
    };
    ViewRect rect = ed->view->rect;
    uint16_t row = u16_from_u32((uint32_t)rect.y + rect.h - 1U);
    StatusSpans spans = { 0 };
    StatusDrawRequest request = {
        .row = row,
        .column = rect.x,
        .cols = rect.w,
        .info = &info,
        .theme = ws->theme,
        .nerd = ws->options.ui.icons,
        .width_mode = ed->view->cfg.width_mode,
    };
    st = statusline_draw(grid, request, &spans);
    if (st != STATUS_OK || spans.diag_w == 0) {
        return st;
    }
    ViewRect diag = {
        .x = u16_from_u32((uint32_t)rect.x + spans.diag_x),
        .y = row,
        .w = spans.diag_w,
        .h = 1,
    };
    return hit_map_push(ws->mouse.hits, diag, HIT_STATUS_DIAG, ed->view_id.raw);
}

static ExecStatus draw_status_row(const EditCtx* ed, CellGrid* grid, ByteSlice text) {
    bool focused = is_focused(ed);
    const Theme* theme = ed->ws->theme;
    CellColor fg = theme_role_color(
        theme, focused ? THEME_ROLE_STATUS_FOCUSED_FG : THEME_ROLE_STATUS_UNFOCUSED_FG
    );
    CellColor bg = theme_role_color(
        theme, focused ? THEME_ROLE_STATUS_FOCUSED_BG : THEME_ROLE_STATUS_UNFOCUSED_BG
    );
    uint8_t attrs = theme_status_attrs(theme, focused);
    ViewRect rect = ed->view->rect;
    uint16_t row = u16_from_u32((uint32_t)rect.y + rect.h - 1U);
    uint64_t col = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        off = next;
        if (token_is_control(tok)) {
            cluster = slice_from_cstr("?");
        }
        uint32_t width =
            token_is_control(tok) ? 1U : grapheme_width(cluster, ed->view->cfg.width_mode);
        if (width == 0) {
            continue;
        }
        width = min_u32(width, 2U);
        if (col + width > rect.w) {
            break;
        }
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u64((uint64_t)rect.x + col),
                      .cluster = cluster,
                      .width = u8_from_u32(width),
                      .style = { .foreground = fg, .background = bg, .attrs = attrs },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        col += width;
    }
    ByteSlice space = slice_from_cstr(" ");
    for (uint32_t c = u32_from_u64(col); c < rect.w; c += 1U) {
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)rect.x + c),
                      .cluster = space,
                      .width = 1,
                      .style = { .foreground = fg, .background = bg, .attrs = attrs },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus render_view(
    Workspace* ws,
    ViewId id,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    View* view = ws_view(ws, id);
    if (!ws_view_visible(view)) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_buffer(ws, view->buffer);
    EditCtx ed = { .ws = ws, .view_id = id, .view = view, .slot = slot, .buf = slot->buf };
    uint64_t cursor_byte = 0;
    CursorCell primary_cell = { 0 };
    bool have_primary_cell = false;
    ExecStatus st =
        resolve_primary_cursor(&ed, frame, &cursor_byte, &primary_cell, &have_primary_cell);
    if (st != STATUS_OK) {
        return st;
    }
    uint16_t text_rows = editor_view_rows(&ed);
    if (text_rows > 0) {
        LayoutEnv env = editor_layout_env(&ed);
        st = layout_ensure_cursor_visible(&env, text_rows, &view->anchor, cursor_byte);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList list = { 0 };
        st = build_spans(&ed, frame, have_primary_cell ? &primary_cell : nullptr, &list);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList syntax_list = { 0 };
        st = build_syntax_spans(&ed, frame, &syntax_list);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList sem_list = { 0 };
        st = build_semantic_spans(&ed, frame, &sem_list);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList highlighted = { 0 };
        st = merge_spans(frame, &syntax_list, &sem_list, &highlighted);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList diag_list = { 0 };
        MarkList diag_marks = { 0 };
        st = build_diag_spans(&ed, frame, &diag_list, &diag_marks);
        if (st != STATUS_OK) {
            return st;
        }
        MarkList git_marks = { 0 };
        st = build_git_marks(&ed, frame, &git_marks);
        if (st != STATUS_OK) {
            return st;
        }
        MarkList marks = { 0 };
        st = merge_marks(frame, diag_marks, git_marks, &marks);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList under = { 0 };
        st = merge_spans(frame, &highlighted, &diag_list, &under);
        if (st != STATUS_OK) {
            return st;
        }
        SpanList merged = { 0 };
        st = merge_spans(frame, &under, &list, &merged);
        if (st != STATUS_OK) {
            return st;
        }
        RenderCursor cursor = { 0 };
        LayoutRenderSpec spec = {
            .rect = editor_view_rect(&ed),
            .anchor = &view->anchor,
            .cursor_byte = cursor_byte,
            .spans = merged.spans,
            .span_count = merged.count,
            .marks = marks.marks,
            .mark_count = marks.mark_count,
        };
        st = layout_render_buffer_view(&env, grid, &spec, &cursor);
        if (st != STATUS_OK) {
            return st;
        }
        if (is_focused(&ed)) {
            *out_cursor = cursor;
        }
    }
    if (ws->options.ui.powerline) {
        return draw_powerline(&ed, grid, frame, cursor_byte);
    }
    StatusLine line = { 0 };
    st = build_status(&ed, cursor_byte, &line);
    if (st != STATUS_OK) {
        return st;
    }
    return draw_status_row(&ed, grid, slice_from_parts(line.data, line.len));
}

static ExecStatus render_borders(const Workspace* ws, CellGrid* grid) {
    const Theme* theme = ws->theme;
    CellColor raw_border_bg = theme_role_color(theme, THEME_ROLE_BORDER_BG);
    CellColor border_bg =
        color_is_default(raw_border_bg) ? theme_role_color(theme, THEME_ROLE_BG) : raw_border_bg;
    ByteSlice bar = slice_from_cstr("\xE2\x94\x82");
    for (uint32_t i = 1; i < slab_capacity(ws->splits); i += 1U) {
        if (!slab_is_live(ws->splits, i)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(ws, (SplitId){ .raw = i });
        if (node->kind != SPLIT_VERTICAL || !node->has_border) {
            continue;
        }
        for (uint32_t row = 0; row < node->rect.h; row += 1U) {
            ExecStatus st = cell_grid_put(
                grid,
                (CellPutSpec){
                    .row = u16_from_u32((uint32_t)node->rect.y + row),
                    .column = node->border_x,
                    .cluster = bar,
                    .width = 1,
                    .style = {
                        .foreground = theme_role_color(theme, THEME_ROLE_BORDER_FG),
                        .background = border_bg,
                        .attrs = 0U,
                    },
                }
            );
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static uint64_t prompt_visual_cols(ByteSlice text, WidthMode width_mode) {
    uint64_t col = 0;
    uint64_t off = 0;
    while (off < text.len) {
        uint64_t next = grapheme_next_break(text, off);
        ByteSlice cluster = slice_sub(text, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        off = next;
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, width_mode);
        if (width == 0) {
            continue;
        }
        col += min_u32(width, 2U);
    }
    return col;
}

static ByteSlice prompt_label(const Workspace* ws, PromptKind kind) {
    switch (kind) {
    case PROMPT_COMMAND:
        return slice_from_cstr(":");
    case PROMPT_SEARCH_FWD:
        return slice_from_cstr("/");
    case PROMPT_SEARCH_BWD:
        return slice_from_cstr("?");
    case PROMPT_SELECT:
        return slice_from_cstr("select:");
    case PROMPT_SPLIT:
        return slice_from_cstr("split:");
    case PROMPT_KEEP:
        return slice_from_cstr("keep:");
    case PROMPT_REMOVE:
        return slice_from_cstr("remove:");
    case PROMPT_PIPE:
        return slice_from_cstr("pipe:");
    case PROMPT_INSERT_OUTPUT:
        return slice_from_cstr("insert-output:");
    case PROMPT_APPEND_OUTPUT:
        return slice_from_cstr("append-output:");
    case PROMPT_RENAME:
        return slice_from_cstr("rename:");
    case PROMPT_TREE_ADD:
        return slice_from_cstr("add:");
    case PROMPT_TREE_RENAME:
        return slice_from_cstr("rename to:");
    case PROMPT_TREE_DELETE:
        return tree_prompt_label(ws);
    }
    return slice_from_cstr(":");
}

static ExecStatus render_command_bar(
    const Workspace* ws,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    uint16_t row = u16_from_u32((uint32_t)ws->rows - 1U);
    const Theme* theme = ws->theme;
    CellColor raw_fg = theme_role_color(theme, THEME_ROLE_COMMAND_FG);
    CellColor raw_bg = theme_role_color(theme, THEME_ROLE_COMMAND_BG);
    CellColor fg = color_is_default(raw_fg) ? theme_role_color(theme, THEME_ROLE_FG) : raw_fg;
    CellColor bg = color_is_default(raw_bg) ? theme_role_color(theme, THEME_ROLE_BG) : raw_bg;
    ByteSlice space = slice_from_cstr(" ");
    CellStyle cmd_style = { .foreground = fg, .background = bg, .attrs = 0U };
    for (uint16_t c = 0; c < ws->cols; c += 1U) {
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row, .column = c, .cluster = space, .width = 1, .style = cmd_style }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    ByteSlice label = prompt_label(ws, ws->prompt.kind);
    uint64_t label_cols = min_u64(label.len, ws->cols);
    for (uint64_t i = 0; i < label_cols; i += 1U) {
        ExecStatus put = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u64(i),
                      .cluster = slice_sub(label, i, i + 1U),
                      .width = 1,
                      .style = cmd_style,
                  }
        );
        if (put != STATUS_OK) {
            return put;
        }
    }
    ExecStatus st = STATUS_OK;
    if (ws->cols <= label.len) {
        *out_cursor = (RenderCursor){ .row = row, .col = 0, .visible = true };
        return STATUS_OK;
    }

    WidthMode width_mode = ws->options.layout.width_mode;
    ByteSlice full = slice_from_parts(ws->prompt.text.data, ws->prompt.text.len);
    uint64_t cur_bytes = min_u64(ws->prompt.cursor, full.len);
    uint64_t cursor_vis = prompt_visual_cols(slice_take(full, cur_bytes), width_mode);
    uint64_t text_avail = (uint64_t)ws->cols - label.len;
    uint64_t scroll_col = cursor_vis >= text_avail ? cursor_vis + 1U - text_avail : 0U;

    uint64_t vcol = 0;
    uint64_t off = 0;
    while (off < full.len) {
        uint64_t next = grapheme_next_break(full, off);
        ByteSlice cluster = slice_sub(full, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        off = next;
        if (token_is_control(tok)) {
            cluster = slice_from_cstr("?");
        }
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, width_mode);
        if (width == 0) {
            continue;
        }
        width = min_u32(width, 2U);
        if (vcol + width <= scroll_col) {
            vcol += width;
            continue;
        }
        if (vcol < scroll_col) {
            st = cell_grid_put(
                grid, (CellPutSpec){
                          .row = row,
                          .column = u16_from_u64(label.len),
                          .cluster = space,
                          .width = 1,
                          .style = cmd_style,
                      }
            );
            if (st != STATUS_OK) {
                return st;
            }
            vcol += width;
            continue;
        }
        uint64_t screen_col = label.len + (vcol - scroll_col);
        if (screen_col >= ws->cols) {
            break;
        }
        if (screen_col + width > ws->cols) {
            st = cell_grid_put(
                grid, (CellPutSpec){
                          .row = row,
                          .column = u16_from_u64(screen_col),
                          .cluster = space,
                          .width = 1,
                          .style = cmd_style,
                      }
            );
            if (st != STATUS_OK) {
                return st;
            }
            break;
        }
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u64(screen_col),
                      .cluster = cluster,
                      .width = u8_from_u32(width),
                      .style = cmd_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        vcol += width;
    }

    uint64_t cursor_col = min_u64(label.len + (cursor_vis - scroll_col), (uint64_t)ws->cols - 1U);
    uint16_t prompt_col = u16_from_u64(cursor_col);
    *out_cursor = (RenderCursor){ .row = row, .col = prompt_col, .visible = true };
    return STATUS_OK;
}

static uint32_t format_u32_str(uint32_t val, uint8_t* out) {
    uint8_t rev[16];
    uint32_t n = 0U;
    do {
        rev[n] = u8_from_u32('0' + (val % 10U));
        n += 1U;
        val /= 10U;
    } while (val > 0U);
    for (uint32_t i = 0U; i < n; i += 1U) {
        out[i] = rev[n - 1U - i];
    }
    return n;
}

static ExecStatus draw_picker_query_text(
    CellGrid* grid,
    uint16_t row,
    uint16_t start_col,
    uint16_t avail,
    ByteSlice query,
    uint32_t cursor_bytes,
    WidthMode width_mode,
    CellColor fg,
    CellColor bg,
    RenderCursor* out_cursor
) {
    if (avail == 0U) {
        *out_cursor = (RenderCursor){
            .row = row,
            .col = start_col > 0U ? u16_from_u32((uint32_t)start_col - 1U) : 0U,
            .visible = true,
        };
        return STATUS_OK;
    }
    ByteSlice space = slice_from_cstr(" ");
    uint64_t cur_bytes = min_u64(cursor_bytes, query.len);
    uint64_t cursor_vis = prompt_visual_cols(slice_take(query, cur_bytes), width_mode);
    uint64_t scroll_col = cursor_vis >= avail ? cursor_vis + 1U - avail : 0U;

    uint64_t vcol = 0;
    uint64_t off = 0;
    while (off < query.len) {
        uint64_t next = grapheme_next_break(query, off);
        ByteSlice cluster = slice_sub(query, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        off = next;
        if (token_is_control(tok)) {
            cluster = slice_from_cstr("?");
        }
        uint32_t width = token_is_control(tok) ? 1U : grapheme_width(cluster, width_mode);
        if (width == 0U) {
            continue;
        }
        width = min_u32(width, 2U);
        if (vcol + width <= scroll_col) {
            vcol += width;
            continue;
        }
        if (vcol < scroll_col) {
            ExecStatus st = cell_grid_put(
                grid, (CellPutSpec){
                          .row = row,
                          .column = start_col,
                          .cluster = space,
                          .width = 1,
                          .style = { .foreground = fg, .background = bg, .attrs = 0U },
                      }
            );
            if (st != STATUS_OK) {
                return st;
            }
            vcol += width;
            continue;
        }
        uint64_t rel = vcol - scroll_col;
        if (rel >= avail) {
            break;
        }
        uint16_t screen_col = u16_from_u64((uint64_t)start_col + rel);
        if (rel + width > avail) {
            ExecStatus st = cell_grid_put(
                grid, (CellPutSpec){
                          .row = row,
                          .column = screen_col,
                          .cluster = space,
                          .width = 1,
                          .style = { .foreground = fg, .background = bg, .attrs = 0U },
                      }
            );
            if (st != STATUS_OK) {
                return st;
            }
            break;
        }
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = screen_col,
                      .cluster = cluster,
                      .width = u8_from_u32(width),
                      .style = { .foreground = fg, .background = bg, .attrs = 0U },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        vcol += width;
    }

    uint64_t cursor_rel = min_u64(cursor_vis - scroll_col, (uint64_t)avail - 1U);
    *out_cursor = (RenderCursor){
        .row = row,
        .col = u16_from_u64((uint64_t)start_col + cursor_rel),
        .visible = true,
    };
    return STATUS_OK;
}

static ExecStatus draw_picker_item_row(
    CellGrid* grid,
    uint16_t row,
    uint16_t start_col,
    uint16_t width,
    ByteSlice label,
    ByteSlice query,
    bool is_selected,
    WidthMode width_mode,
    const Theme* theme
) {
    CellColor row_fg =
        theme_role_color(theme, is_selected ? THEME_ROLE_PICKER_SEL_FG : THEME_ROLE_PICKER_FG);
    CellColor row_bg =
        theme_role_color(theme, is_selected ? THEME_ROLE_PICKER_SEL_BG : THEME_ROLE_PICKER_BG);
    ByteSlice space = slice_from_cstr(" ");
    CellStyle row_style = { .foreground = row_fg, .background = row_bg, .attrs = 0U };
    for (uint16_t c = 0U; c < width; c += 1U) {
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)start_col + c),
                      .cluster = space,
                      .width = 1,
                      .style = row_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }

    uint16_t text_col = start_col;
    uint16_t text_w = width;
    if (width >= 4U) {
        ByteSlice mark = is_selected ? slice_from_cstr(">") : space;
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = start_col,
                      .cluster = mark,
                      .width = 1,
                      .style = row_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        text_col = u16_from_u32((uint32_t)start_col + 2U);
        text_w = u16_from_u32((uint32_t)width - 2U);
    }

    constexpr uint32_t MATCH_POS_CAP = 64U;
    uint32_t match_pos[MATCH_POS_CAP];
    uint32_t match_total = picker_match_positions(label, query, match_pos, MATCH_POS_CAP);
    uint32_t mp = 0U;
    uint32_t col = 0U;
    uint64_t off = 0U;
    while (off < label.len) {
        uint64_t next = grapheme_next_break(label, off);
        ByteSlice cluster = slice_sub(label, off, next);
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(cluster, 0, &tok);
        assert(decoded);
        (void)decoded;
        if (token_is_control(tok)) {
            cluster = slice_from_cstr("?");
        }
        uint32_t w = token_is_control(tok) ? 1U : grapheme_width(cluster, width_mode);
        if (w == 0U) {
            off = next;
            continue;
        }
        w = min_u32(w, 2U);
        if (col + w > text_w) {
            break;
        }
        while (mp < match_total && match_pos[mp] < off) {
            mp += 1U;
        }
        bool matched = mp < match_total && match_pos[mp] >= off && match_pos[mp] < next;
        CellColor fg = matched ? theme_role_color(theme, THEME_ROLE_PICKER_MATCH_FG) : row_fg;
        uint8_t attrs = matched ? CELL_ATTR_BOLD : 0U;
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)text_col + col),
                      .cluster = cluster,
                      .width = u8_from_u32(w),
                      .style = { .foreground = fg, .background = row_bg, .attrs = attrs },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        col += w;
        off = next;
    }
    return STATUS_OK;
}

static ExecStatus draw_picker_hline(
    CellGrid* grid,
    uint16_t row,
    uint16_t box_x,
    uint16_t box_w,
    const char* left_glyph,
    const char* right_glyph,
    CellColor fg,
    CellColor bg
) {
    ByteSlice hbar = slice_from_cstr("\xE2\x94\x80");
    CellStyle style = { .foreground = fg, .background = bg, .attrs = 0U };
    ExecStatus st = cell_grid_put(
        grid, (CellPutSpec){
                  .row = row,
                  .column = box_x,
                  .cluster = slice_from_cstr(left_glyph),
                  .width = 1,
                  .style = style,
              }
    );
    if (st != STATUS_OK) {
        return st;
    }
    for (uint16_t c = 1U; c + 1U < box_w; c += 1U) {
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)box_x + c),
                      .cluster = hbar,
                      .width = 1,
                      .style = style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    return cell_grid_put(
        grid, (CellPutSpec){
                  .row = row,
                  .column = u16_from_u32((uint32_t)box_x + box_w - 1U),
                  .cluster = slice_from_cstr(right_glyph),
                  .width = 1,
                  .style = style,
              }
    );
}

static ByteSlice picker_title(PickerKind kind) {
    switch (kind) {
    case PICKER_FILES:
        return slice_from_cstr(" Files (");
    case PICKER_BUFFERS:
        return slice_from_cstr(" Buffers (");
    case PICKER_DIAGNOSTICS:
        return slice_from_cstr(" Diagnostics (");
    case PICKER_LOCATIONS:
        return slice_from_cstr(" Locations (");
    case PICKER_ACTIONS:
        return slice_from_cstr(" Code actions (");
    case PICKER_KEYHELP:
        return slice_from_cstr(" Keys (");
    case PICKER_GRAMMARS:
        return slice_from_cstr(" Grammars (");
    }
    return slice_empty();
}

static ExecStatus draw_picker_top_border(
    CellGrid* grid,
    uint16_t row,
    uint16_t box_x,
    uint16_t box_w,
    const PickerState* p,
    uint32_t match_count,
    const Theme* theme
) {
    CellColor fg = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG);
    CellColor bg = theme_role_color(theme, THEME_ROLE_PICKER_BG);
    ExecStatus st =
        draw_picker_hline(grid, row, box_x, box_w, "\xE2\x94\x8C", "\xE2\x94\x90", fg, bg);
    if (st != STATUS_OK) {
        return st;
    }

    uint8_t title[64];
    uint32_t tlen = 0U;
    ByteSlice kind_name = picker_title(p->kind);
    core_memcpy(title + tlen, kind_name.ptr, kind_name.len);
    tlen += u32_from_u64(kind_name.len);
    tlen += format_u32_str(match_count, title + tlen);
    title[tlen] = '/';
    tlen += 1U;
    tlen += format_u32_str(picker_item_count(p), title + tlen);
    title[tlen] = ')';
    tlen += 1U;
    title[tlen] = ' ';
    tlen += 1U;

    uint16_t col = u16_from_u32((uint32_t)box_x + 2U);
    uint16_t limit = u16_from_u32((uint32_t)box_x + box_w - 1U);
    for (uint32_t i = 0U; i < tlen && col < limit; i += 1U) {
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = col,
                      .cluster = slice_from_parts(&title[i], 1U),
                      .width = 1,
                      .style = { .foreground = fg, .background = bg, .attrs = 0U },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        col = u16_from_u32((uint32_t)col + 1U);
    }
    return STATUS_OK;
}

static ExecStatus render_picker_compact(Workspace* ws, CellGrid* grid, RenderCursor* out_cursor) {
    const PickerState* p = &ws->picker;
    const Theme* theme = ws->theme;
    WidthMode width_mode = ws->options.layout.width_mode;
    ByteSlice query = slice_from_parts(p->query.data, p->query.len);
    ByteSlice space = slice_from_cstr(" ");

    CellStyle picker_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    for (uint16_t c = 0U; c < ws->cols; c += 1U) {
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = 0,
                      .column = c,
                      .cluster = space,
                      .width = 1,
                      .style = picker_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    ExecStatus st = cell_grid_put(
        grid, (CellPutSpec){
                  .row = 0,
                  .column = 0,
                  .cluster = slice_from_cstr(">"),
                  .width = 1,
                  .style = picker_style,
              }
    );
    if (st != STATUS_OK) {
        return st;
    }
    if (ws->cols < 3U) {
        *out_cursor = (RenderCursor){
            .row = 0,
            .col = u16_from_u32((uint32_t)ws->cols - 1U),
            .visible = true,
        };
    } else {
        st = draw_picker_query_text(
            grid, 0, 2, u16_from_u32((uint32_t)ws->cols - 2U), query, p->cursor, width_mode,
            theme_role_color(theme, THEME_ROLE_PICKER_FG),
            theme_role_color(theme, THEME_ROLE_PICKER_BG), out_cursor
        );
        if (st != STATUS_OK) {
            return st;
        }
    }

    uint32_t match_count = picker_match_count(p);
    for (uint16_t r = 1U; r < ws->rows; r += 1U) {
        uint32_t idx = p->scroll_top + (uint32_t)(r - 1U);
        if (idx < match_count) {
            const PickerMatch* m = picker_match_at(p, idx);
            ByteSlice label = picker_item_label(p, picker_item_at(p, m->item_idx));
            st = draw_picker_item_row(
                grid, r, 0, ws->cols, label, query, idx == p->selected, width_mode, theme
            );
            if (st == STATUS_OK) {
                ViewRect cells = { .x = 0, .y = r, .w = ws->cols, .h = 1 };
                st = hit_map_push(ws->mouse.hits, cells, HIT_PICKER_ITEM, idx);
            }
        } else {
            for (uint16_t c = 0U; c < ws->cols; c += 1U) {
                st = cell_grid_put(
                    grid, (CellPutSpec){
                              .row = r,
                              .column = c,
                              .cluster = space,
                              .width = 1,
                              .style = picker_style,
                          }
                );
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus render_picker_overlay(Workspace* ws, CellGrid* grid, RenderCursor* out_cursor) {
    PickerState* p = &ws->picker;
    uint32_t match_count = picker_match_count(p);
    uint32_t list_rows = picker_visible_list_rows(ws->rows, ws->cols);
    if (match_count == 0U) {
        p->selected = 0U;
        p->scroll_top = 0U;
    } else {
        if (p->selected >= match_count) {
            p->selected = match_count - 1U;
        }
        if (p->selected < p->scroll_top) {
            p->scroll_top = p->selected;
        } else if (list_rows > 0U && p->selected >= p->scroll_top + list_rows) {
            p->scroll_top = p->selected - list_rows + 1U;
        }
    }

    if (ws->rows < 5U || ws->cols < 12U) {
        return render_picker_compact(ws, grid, out_cursor);
    }

    uint16_t box_w = u16_from_u32(max_u32(12U, min_u32(ws->cols, ((uint32_t)ws->cols * 4U) / 5U)));
    uint16_t box_h = u16_from_u32(max_u32(5U, min_u32(ws->rows, ((uint32_t)ws->rows * 4U) / 5U)));
    uint16_t box_x = u16_from_u32(((uint32_t)ws->cols - box_w) / 2U);
    uint16_t box_y = u16_from_u32(((uint32_t)ws->rows - box_h) / 2U);
    uint16_t inner_w = u16_from_u32((uint32_t)box_w - 2U);
    const Theme* theme = ws->theme;
    WidthMode width_mode = ws->options.layout.width_mode;
    ByteSlice query = slice_from_parts(p->query.data, p->query.len);
    ByteSlice vbar = slice_from_cstr("\xE2\x94\x82");
    ByteSlice space = slice_from_cstr(" ");

    ExecStatus st = draw_picker_top_border(grid, box_y, box_x, box_w, p, match_count, theme);
    if (st != STATUS_OK) {
        return st;
    }

    CellStyle border_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    CellStyle picker_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    uint16_t qrow = u16_from_u32((uint32_t)box_y + 1U);
    st = cell_grid_put(
        grid, (CellPutSpec){
                  .row = qrow, .column = box_x, .cluster = vbar, .width = 1, .style = border_style }
    );
    if (st != STATUS_OK) {
        return st;
    }
    for (uint16_t c = 0U; c < inner_w; c += 1U) {
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = qrow,
                      .column = u16_from_u32((uint32_t)box_x + 1U + c),
                      .cluster = space,
                      .width = 1,
                      .style = picker_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    st = cell_grid_put(
        grid, (CellPutSpec){
                  .row = qrow,
                  .column = u16_from_u32((uint32_t)box_x + 1U),
                  .cluster = slice_from_cstr(">"),
                  .width = 1,
                  .style = picker_style,
              }
    );
    if (st != STATUS_OK) {
        return st;
    }
    st = draw_picker_query_text(
        grid, qrow, u16_from_u32((uint32_t)box_x + 3U), u16_from_u32((uint32_t)inner_w - 2U), query,
        p->cursor, width_mode, theme_role_color(theme, THEME_ROLE_PICKER_FG),
        theme_role_color(theme, THEME_ROLE_PICKER_BG), out_cursor
    );
    if (st != STATUS_OK) {
        return st;
    }
    st = cell_grid_put(
        grid, (CellPutSpec){
                  .row = qrow,
                  .column = u16_from_u32((uint32_t)box_x + box_w - 1U),
                  .cluster = vbar,
                  .width = 1,
                  .style = border_style,
              }
    );
    if (st != STATUS_OK) {
        return st;
    }

    st = draw_picker_hline(
        grid, u16_from_u32((uint32_t)box_y + 2U), box_x, box_w, "\xE2\x94\x9C", "\xE2\x94\xA4",
        theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        theme_role_color(theme, THEME_ROLE_PICKER_BG)
    );
    if (st != STATUS_OK) {
        return st;
    }

    for (uint32_t r = 0U; r < list_rows; r += 1U) {
        uint16_t row = u16_from_u32((uint32_t)box_y + 3U + r);
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = box_x,
                      .cluster = vbar,
                      .width = 1,
                      .style = border_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
        uint32_t idx = p->scroll_top + r;
        if (idx < match_count) {
            const PickerMatch* m = picker_match_at(p, idx);
            ByteSlice label = picker_item_label(p, picker_item_at(p, m->item_idx));
            st = draw_picker_item_row(
                grid, row, u16_from_u32((uint32_t)box_x + 1U), inner_w, label, query,
                idx == p->selected, width_mode, theme
            );
            if (st == STATUS_OK) {
                ViewRect cells = {
                    .x = u16_from_u32((uint32_t)box_x + 1U),
                    .y = row,
                    .w = inner_w,
                    .h = 1,
                };
                st = hit_map_push(ws->mouse.hits, cells, HIT_PICKER_ITEM, idx);
            }
        } else {
            for (uint16_t c = 0U; c < inner_w; c += 1U) {
                st = cell_grid_put(
                    grid, (CellPutSpec){
                              .row = row,
                              .column = u16_from_u32((uint32_t)box_x + 1U + c),
                              .cluster = space,
                              .width = 1,
                              .style = picker_style,
                          }
                );
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        if (st != STATUS_OK) {
            return st;
        }
        st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = row,
                      .column = u16_from_u32((uint32_t)box_x + box_w - 1U),
                      .cluster = vbar,
                      .width = 1,
                      .style = border_style,
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }

    return draw_picker_hline(
        grid, u16_from_u32((uint32_t)box_y + box_h - 1U), box_x, box_w, "\xE2\x94\x94",
        "\xE2\x94\x98", theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        theme_role_color(theme, THEME_ROLE_PICKER_BG)
    );
}

static ByteSlice path_base_name(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    return slice_drop(path, base);
}

static ExecStatus render_tabline_view(const Workspace* ws, CellGrid* grid, Arena* frame) {
    if (ws->top_rows == 0 || ws->cols == 0) {
        return STATUS_OK;
    }
    uint32_t total = ws_buffer_count(ws);
    if (total == 0) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, (uint64_t)total * (uint64_t)sizeof(TabItemView), 8, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    TabItemView* items = raw;
    BufferId focused = ws_focused_view_const(ws)->buffer;
    uint32_t active_index = 0;
    uint32_t count = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice path = buffer_file_path(slot->buf);
        IconId icon = path.len == 0 ? ICON_FILE_GENERIC : icon_for_path(path);
        ByteSlice language = slice_empty();
        if (ws_buffer_language(ws, slot, &language)) {
            IconId by_language = icon_for_language(language);
            if (by_language != ICON_FILE_GENERIC) {
                icon = by_language;
            }
        }
        bool active = buffer_id_eq(id, focused);
        items[count] = (TabItemView){
            .buffer_id = id.raw,
            .name = path.len == 0 ? slice_from_cstr("[No Name]") : path_base_name(path),
            .icon = icon,
            .errors = slot->lsp.diags.counts[LSP_SEV_ERROR],
            .warnings = slot->lsp.diags.counts[LSP_SEV_WARNING],
            .dirty = ws_buffer_dirty(ws, id),
            .active = active,
        };
        if (active) {
            active_index = count;
        }
        count += 1U;
    }
    TabListView view = {
        .items = items,
        .count = count,
        .active_index = active_index,
        .theme = ws->theme,
        .nerd_icons = ws->options.ui.icons,
        .width_mode = ws->options.layout.width_mode,
    };
    return tabline_render(&view, grid, ws->mouse.hits);
}

static bool tree_path_covers(ByteSlice entry_path, ByteSlice real, bool is_dir) {
    if (!is_dir) {
        return slice_eq(entry_path, real);
    }
    return real.len > entry_path.len && slice_starts_with(real, entry_path)
           && real.ptr[entry_path.len] == '/';
}

static TreeRowOverlay tree_row_overlay_for(const Workspace* ws, ByteSlice path, bool is_dir) {
    TreeRowOverlay overlay = { 0 };
    BufferId focused = ws_focused_view_const(ws)->buffer;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice real = slice_from_parts(slot->real_path.data, slot->real_path.len);
        if (real.len == 0 || !tree_path_covers(path, real, is_dir)) {
            continue;
        }
        overlay.open = true;
        overlay.current = overlay.current || buffer_id_eq(id, focused);
        overlay.modified = overlay.modified || ws_buffer_dirty(ws, id);
        overlay.error = overlay.error || slot->lsp.diags.counts[LSP_SEV_ERROR] > 0;
        overlay.warning = overlay.warning || slot->lsp.diags.counts[LSP_SEV_WARNING] > 0;
    }
    return overlay;
}

static ExecStatus render_tree_sidebar(Workspace* ws, CellGrid* grid, Arena* frame) {
    if (ws->tree_cols == 0 || !ftree_has_root(ws->tree.model)) {
        return STATUS_OK;
    }
    uint32_t taken = (uint32_t)ws->reserved_rows + ws->top_rows;
    uint16_t height = ws->rows > taken ? u16_from_u32((uint32_t)ws->rows - taken) : 0U;
    if (height == 0) {
        return STATUS_OK;
    }
    tree_scroll_selected_into_view(ws);
    const FileTree* tree = ws->tree.model;
    uint32_t list_rows = tree_list_rows(ws);
    uint32_t count = ftree_count(tree);
    uint32_t scroll_top = ftree_scroll_top(tree);
    uint32_t overlay_count = 0;
    TreeRowOverlay* overlays = nullptr;
    if (scroll_top < count && list_rows > 0) {
        overlay_count = min_u32(list_rows, count - scroll_top);
        void* raw = nullptr;
        ExecStatus st =
            arena_alloc(frame, (uint64_t)overlay_count * (uint64_t)sizeof(TreeRowOverlay), 8, &raw);
        if (st != STATUS_OK) {
            return st;
        }
        overlays = raw;
        for (uint32_t i = 0; i < overlay_count; i += 1U) {
            uint32_t idx = scroll_top + i;
            ArenaMark mark = arena_mark(frame);
            ByteSlice path = slice_empty();
            st = ftree_path(tree, idx, frame, &path);
            if (st != STATUS_OK) {
                arena_rewind(frame, mark);
                return st;
            }
            const TreeEntry* entry = ftree_entry(tree, idx);
            overlays[i] = tree_row_overlay_for(ws, path, entry->is_dir);
            arena_rewind(frame, mark);
        }
    }
    TreeViewModel model = {
        .tree = tree,
        .overlays = overlays,
        .overlay_count = overlay_count,
        .list_rows = list_rows,
        .x = 0,
        .y = ws->top_rows,
        .width = ws->tree_cols,
        .height = height,
        .theme = ws->theme,
        .focused = ws->tree.focused,
        .show_chrome = height >= TREE_MIN_ROWS,
        .nerd_icons = ws->options.ui.icons,
        .width_mode = ws->options.layout.width_mode,
    };
    return tree_view_render(&model, grid);
}

[[nodiscard]] ExecStatus render_workspace(
    Workspace* ws,
    CellGrid* grid,
    Arena* frame,
    RenderCursor* out_cursor
) {
    assert(ws != nullptr);
    assert(grid != nullptr);
    assert(out_cursor != nullptr);
    assert(cell_grid_rows(grid) == ws->rows && cell_grid_cols(grid) == ws->cols);
    *out_cursor = (RenderCursor){ 0 };
    cell_grid_clear(grid);
    hit_map_clear(ws->mouse.hits);
    if (ws->rows == 0 || ws->cols == 0) {
        return STATUS_OK;
    }
    ExecStatus tab_st = render_tabline_view(ws, grid, frame);
    if (tab_st != STATUS_OK) {
        return tab_st;
    }
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        ExecStatus st = render_view(ws, id, grid, frame, out_cursor);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ExecStatus st = render_borders(ws, grid);
    if (st == STATUS_OK) {
        st = render_tree_sidebar(ws, grid, frame);
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (ws->tree.focused && ws->mode != MODE_COMMAND) {
        out_cursor->visible = false;
    }
    if (ws->mode == MODE_COMMAND) {
        st = render_command_bar(ws, grid, out_cursor);
        return st == STATUS_OK ? popup_render_prompt(ws, grid, ws->mouse.hits) : st;
    }
    if (ws->mode == MODE_PICKER) {
        return render_picker_overlay(ws, grid, out_cursor);
    }
    st = popup_render(ws, grid, *out_cursor, ws->mouse.hits);
    if (st == STATUS_OK) {
        st = popup_render_which_key(ws, grid, frame);
    }
    return st;
}
