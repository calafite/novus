/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#include "render_internal.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/types.h"
#include "editor.h"
#include "gitsigns.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "term/grid.h"
#include "term/layout.h"
#include "ui/theme.h"

static constexpr u64 DIAG_BACKSCAN_MAX = 64U;
static constexpr u8 GIT_MARK_RANK = 8U;

typedef struct {
    u64 top_line;
    u64 end_line;
    u64 room;
} HunkBounds;

/**
 * map a diagnostic severity to its configured theme color.
 *
 * @param theme active color theme.
 * @param severity diagnostic severity value.
 * @return theme color corresponding to severity, or default color.
 */
[[nodiscard]] static CellColor diag_color(const Theme* theme, LspSeverity severity) {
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

/**
 * map a diagnostic severity to its single-byte ASCII gutter glyph.
 *
 * @param severity diagnostic severity value.
 * @return uppercase letter identifying severity.
 */
[[nodiscard]] static u8 diag_glyph(LspSeverity severity) {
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

/**
 * locate the first diagnostic index whose covered byte range can overlap top.
 *
 * @param diags diagnostic set sorted by starting byte offset.
 * @param top starting byte offset of the visible viewport.
 * @return index of the earliest potentially visible diagnostic.
 */
[[nodiscard]] static u64 diag_first_visible(const LspDiagSet* diags, u64 top) {
    const LspDiag* items = lsp_diags_items(diags);
    u64 low = 0U;
    u64 high = lsp_diags_count(diags);
    while (low < high) {
        u64 middle = low + (high - low) / 2U;
        if (items[middle].start < top) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    u64 first = low;
    for (u64 back = 1U; back <= DIAG_BACKSCAN_MAX; back += 1U) {
        if (back > low) {
            break;
        }
        if (lsp_diag_cover_end(&items[low - back]) > top) {
            first = low - back;
        }
    }
    return first;
}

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
) {
    *out_spans = (SpanList){ 0 };
    *out_marks = (MarkList){ 0 };
    const LspDiagSet* diags = lsp_doc_diags(context->slot->lsp);
    u64 total = lsp_diags_count(diags);
    if (total == 0U) {
        return STATUS_OK;
    }
    u64 top = 0U;
    u64 bound = 0U;
    TRY(render_visible_bounds(context, &top, &bound));

    const LspDiag* items = lsp_diags_items(diags);
    u64 first = diag_first_visible(diags, top);
    u64 last = first;
    while (last < total && items[last].start < bound) {
        last += 1U;
    }
    void* raw_spans = nullptr;
    void* raw_marks = nullptr;
    u64 room = (last - first) + 1U;
    TRY(arena_alloc(frame, room * static_cast(u64, sizeof(LayoutSpan)), 8U, &raw_spans));
    TRY(arena_alloc(frame, room * static_cast(u64, sizeof(LayoutMark)), 8U, &raw_marks));
    out_spans->spans = raw_spans;
    out_marks->marks = raw_marks;

    const Theme* theme = context->ws->theme;
    for (u64 index = first; index < last; index += 1U) {
        CellColor color = diag_color(theme, items[index].severity);
        if (items[index].start >= top) {
            out_marks->marks[out_marks->mark_count] = (LayoutMark){
                .byte = items[index].start,
                .fg = color,
                .glyph = diag_glyph(items[index].severity),
                .rank = static_cast(u8, items[index].severity),
            };
            out_marks->mark_count += 1U;
        }
        u64 before = out_spans->count;
        SpanEntry entry = {
            .start = items[index].start,
            .end = lsp_diag_cover_end(&items[index]),
            .foreground = color,
            .background = color_default(),
        };
        render_span_emit(out_spans, entry);
        if (out_spans->count > before) {
            out_spans->spans[out_spans->count - 1U].attrs = CELL_ATTR_UNDERLINE;
        }
    }
    return STATUS_OK;
}

/**
 * pick the single-byte ASCII gutter glyph for a git diff hunk kind.
 *
 * @param kind git diff hunk classification.
 * @return gutter character representing added, modified, or removed lines.
 */
[[nodiscard]] static u8 git_glyph(GitHunkKind kind) {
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

/**
 * pick the theme color matching a git diff hunk kind.
 *
 * @param theme active color theme.
 * @param kind git diff hunk classification.
 * @return role color assigned to kind.
 */
[[nodiscard]] static CellColor git_color(const Theme* theme, GitHunkKind kind) {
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

/**
 * append one gutter mark for each visible line covered by hunk.
 *
 * a removed hunk covers zero lines, so it marks its anchor line.
 *
 * @param context edit context supplying buffer and theme.
 * @param hunk git diff hunk to project onto visible lines.
 * @param bounds visible line range and mark array room limit.
 * @param out_marks destination mark list receiving appended entries.
 * @return success on completion, or a buffer line lookup error.
 */
[[nodiscard]] static ExecStatus push_hunk_marks(
    const EditCtx* context,
    const GitHunk* hunk,
    HunkBounds bounds,
    MarkList* out_marks
) {
    u64 first = static_cast(u64, hunk->start_line) - 1U;
    u64 span_lines = 1U;
    if (hunk->line_count != 0U) {
        span_lines = static_cast(u64, hunk->line_count);
    }
    u64 last = first + span_lines;
    if (first < bounds.top_line) {
        first = bounds.top_line;
    }
    last = min_u64(last, bounds.end_line);
    CellColor color = git_color(context->ws->theme, hunk->kind);
    for (u64 line = first; line < last; line += 1U) {
        if (out_marks->mark_count >= bounds.room) {
            break;
        }
        u64 byte = 0U;
        TRY(buffer_line_start(context->buf, line, &byte));
        out_marks->marks[out_marks->mark_count] = (LayoutMark){
            .byte = byte,
            .fg = color,
            .glyph = git_glyph(hunk->kind),
            .rank = GIT_MARK_RANK,
        };
        out_marks->mark_count += 1U;
    }
    return STATUS_OK;
}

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
) {
    *out_marks = (MarkList){ 0 };
    const GitSignSlot* signs = &context->slot->signs;
    if (!context->ws->options.ui.git_signs || signs->count == 0U) {
        return STATUS_OK;
    }
    u64 total = buffer_total_bytes(context->buf);
    u64 top_line = 0U;
    u64 top_start = 0U;
    u64 anchor = min_u64(context->view->anchor.top_line_byte, total);
    TRY(buffer_line_at(context->buf, anchor, &top_line, &top_start));

    u64 end_line = min_u64(top_line + editor_view_rows(context), buffer_line_count(context->buf));
    u64 room = end_line - top_line;
    if (room == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(frame, room * static_cast(u64, sizeof(LayoutMark)), 8U, &raw));
    out_marks->marks = raw;

    HunkBounds bounds = { .top_line = top_line, .end_line = end_line, .room = room };
    const GitHunkList* list = gsign_slot_list(signs);
    u32 count = git_hunk_list_count(list);
    for (u32 index = 0U; index < count; index += 1U) {
        GitHunk hunk = git_hunk_list_at(list, index);
        if (static_cast(u64, hunk.start_line) > end_line) {
            break;
        }
        TRY(push_hunk_marks(context, &hunk, bounds, out_marks));
    }
    return STATUS_OK;
}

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
) {
    if (first.mark_count == 0U) {
        *out_marks = second;
        return STATUS_OK;
    }
    if (second.mark_count == 0U) {
        *out_marks = first;
        return STATUS_OK;
    }
    u64 total = first.mark_count + second.mark_count;
    void* raw = nullptr;
    TRY(arena_alloc(frame, total * static_cast(u64, sizeof(LayoutMark)), 8U, &raw));
    *out_marks = (MarkList){ .marks = raw };

    u64 first_index = 0U;
    u64 second_index = 0U;
    while (first_index < first.mark_count || second_index < second.mark_count) {
        bool take_first = false;
        if (second_index == second.mark_count) {
            take_first = true;
        } else if (first_index < first.mark_count) {
            take_first = first.marks[first_index].byte <= second.marks[second_index].byte;
        }
        if (take_first) {
            out_marks->marks[out_marks->mark_count] = first.marks[first_index];
            first_index += 1U;
        } else {
            out_marks->marks[out_marks->mark_count] = second.marks[second_index];
            second_index += 1U;
        }
        out_marks->mark_count += 1U;
    }
    return STATUS_OK;
}
