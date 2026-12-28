/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "render.h"
#include "render_internal.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "filter.h"
#include "grammar_install.h"
#include "job.h"
#include "lsp/diag.h"
#include "lsp/overlay.h"
#include "selection/scan.h"
#include "term/grid.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "ui/githead.h"
#include "ui/paint.h"
#include "ui/statusline.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u64 STATUS_PATH_MIN = 12U;
static constexpr u64 STATUS_TAIL_LEAD = 3U;
static constexpr u32 CRUMB_MIN_CELLS = 12U;
static constexpr u32 CRUMB_ELLIPSIS_CELLS = 1U;
static constexpr u32 CRUMB_SEP_CELLS = 3U;

typedef struct {
    const LspSymbols* symbols;
    u64 position;
    u32 budget;
    WidthMode width_mode;
} CrumbSpec;

/**
 * append a byte slice into the fixed-capacity status line buffer.
 *
 * @param line destination status line buffer.
 * @param text bytes to append, truncated when remaining capacity is smaller.
 */
static void status_append(RenderStatusLine* line, ByteSlice text) {
    u64 room = static_cast(u64, RENDER_STATUS_CAP) - line->length;
    u64 take = min_u64(text.len, room);
    core_memcpy(line->data + line->length, text.ptr, take);
    line->length += narrow_u32(take);
}

/**
 * append a nul-terminated string literal into the status line buffer.
 *
 * @param line destination status line buffer.
 * @param text nul-terminated ASCII or UTF-8 string.
 */
static void status_append_cstr(RenderStatusLine* line, const char* text) {
    status_append(line, slice_from_cstr(text));
}

/**
 * format an unsigned 64-bit integer in decimal into the status line buffer.
 *
 * @param line destination status line buffer.
 * @param value unsigned value to format.
 */
static void status_append_u64(RenderStatusLine* line, u64 value) {
    u8 digits[20];
    u32 count = 0U;
    do {
        digits[count] = narrow_u8('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    for (u32 index = count; index > 0U; index -= 1U) {
        status_append(line, slice_from_parts(&digits[index - 1U], 1U));
    }
}

/**
 * append the active buffer path into line, truncating on a UTF-8 boundary when needed.
 *
 * @param line destination status line buffer.
 * @param context edit context for the target view.
 */
static void status_append_path(RenderStatusLine* line, const EditCtx* context) {
    ByteSlice path = buffer_file_path(context->buf);
    u64 budget = max_u64(static_cast(u64, context->view->rect.w) / 3U, STATUS_PATH_MIN);
    if (path.len <= budget) {
        status_append(line, path);
        return;
    }
    u64 skip = path.len - budget;
    while (skip < path.len && (path.ptr[skip] & 0xC0U) == 0x80U) {
        skip += 1U;
    }
    status_append_cstr(line, "...");
    status_append(line, slice_drop(path, skip));
}

/**
 * return the three-letter plain statusline label for an editor mode.
 *
 * @param mode active editor mode.
 * @return short mode string.
 */
[[nodiscard]] static const char* mode_label(EditorMode mode) {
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

/**
 * append active repeat count, register prefix, and pending keys to line.
 *
 * @param line destination status line buffer.
 * @param context edit context for the focused view.
 */
static void status_append_pending(RenderStatusLine* line, const EditCtx* context) {
    if (context->ws->modal.count > 0U) {
        status_append_u64(line, context->ws->modal.count);
    }
    if (context->ws->modal.reg_char != 0U) {
        status_append_cstr(line, "\"");
        status_append(line, slice_from_parts(&context->ws->modal.reg_char, 1U));
    }
    status_append(
        line, slice_from_parts(context->ws->modal.pending_keys, context->ws->modal.pending_len)
    );
}

/**
 * return the statusline activity label for a structural regex operation.
 *
 * @param operation active structural operation kind.
 * @return descriptive status fragment.
 */
[[nodiscard]] static const char* structural_label(StructOp operation) {
    switch (operation) {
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

/**
 * return the statusline activity label for a background editor job.
 *
 * @param job active workspace job descriptor.
 * @return descriptive status fragment, or empty string when idle.
 */
[[nodiscard]] static const char* job_label(const Job* job) {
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

/**
 * append non-zero diagnostic severity counts into the plain status line.
 *
 * @param line destination status line buffer.
 * @param diags diagnostic set for the active buffer.
 */
static void status_append_diags(RenderStatusLine* line, const LspDiagSet* diags) {
    static const char LETTERS[] = "EWIH";
    bool first = true;
    for (u32 sev = LSP_SEV_ERROR; sev <= static_cast(u32, LSP_SEV_HINT); sev += 1U) {
        u32 count = lsp_diags_severity_count(diags, static_cast(LspSeverity, sev));
        if (count == 0U) {
            continue;
        }
        if (first) {
            status_append_cstr(line, " | ");
        } else {
            status_append_cstr(line, " ");
        }
        first = false;
        const u8* letter = reinterpret_cast(const u8*, &LETTERS[sev - 1U]);
        status_append(line, slice_from_parts(letter, 1U));
        status_append_u64(line, count);
    }
}

/**
 * append the first line of the diagnostic under position into line.
 *
 * @param line destination status line buffer.
 * @param diags diagnostic set for the active buffer.
 * @param position cursor byte offset.
 */
static void status_append_diag_text(RenderStatusLine* line, const LspDiagSet* diags, u64 position) {
    u64 index = lsp_diags_at(diags, position);
    if (index == UINT64_MAX) {
        return;
    }
    ByteSlice text = lsp_diag_message(diags, &lsp_diags_items(diags)[index]);
    u64 eol = text.len;
    static_cast(void, slice_find_byte(text, '\n', &eol));
    status_append_cstr(line, " | ");
    status_append(line, slice_take(text, eol));
}

/**
 * select the leading symbol index whose chain fits within the breadcrumb budget.
 *
 * @param names array of enclosing symbol names ordered outer to inner.
 * @param count number of entries in names.
 * @param budget maximum display columns available.
 * @param width_mode active terminal display width mode.
 * @return index of the first symbol included in the breadcrumb.
 */
[[nodiscard]] static u32 crumb_start_index(
    const ByteSlice* names,
    u32 count,
    u32 budget,
    WidthMode width_mode
) {
    u32 first = 0U;
    u32 used = 0U;
    for (u32 index = count; index > 0U; index -= 1U) {
        u32 add = ui_text_cols(names[index - 1U], width_mode);
        if (index < count) {
            add += CRUMB_SEP_CELLS;
        }
        u32 cut_marker = 0U;
        if (index > 1U) {
            cut_marker = CRUMB_ELLIPSIS_CELLS + CRUMB_SEP_CELLS;
        }
        if (used + add + cut_marker > budget && index < count) {
            break;
        }
        used += add;
        first = index - 1U;
    }
    return first;
}

/**
 * copy a byte slice directly into a destination byte buffer and advance offset.
 *
 * @param dest destination byte array.
 * @param offset current write cursor, incremented by source length.
 * @param source bytes to append.
 */
static void copy_bytes(u8* dest, u64* offset, ByteSlice source) {
    core_memcpy(dest + *offset, source.ptr, source.len);
    *offset += source.len;
}

/**
 * format an ellipsis-truncated symbol breadcrumb chain for the powerline.
 *
 * @param frame scratch arena backing the returned slice.
 * @param spec symbol tree, cursor byte offset, cell budget, and width mode.
 * @param out_text output receiving the formatted breadcrumb slice.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus breadcrumb_text(
    Arena* frame,
    const CrumbSpec* spec,
    ByteSlice* out_text
) {
    ByteSlice names[LSP_SYMBOL_CHAIN_MAX];
    u32 count = lsp_symbol_chain(spec->symbols, spec->position, names);
    *out_text = slice_empty();
    if (count == 0U) {
        return STATUS_OK;
    }
    u32 first = crumb_start_index(names, count, spec->budget, spec->width_mode);
    u64 total = 0U;
    for (u32 index = first; index < count; index += 1U) {
        total += names[index].len;
        if (index > first) {
            total += CRUMB_SEP_CELLS;
        }
    }
    void* raw = nullptr;
    TRY(arena_alloc(frame, total + 8U, 1U, &raw));
    u8* dest = raw;
    u64 offset = 0U;
    if (first > 0U) {
        static const u8 DOTS[] = { 0xE2U, 0x80U, 0xA6U };
        copy_bytes(dest, &offset, slice_from_parts(DOTS, 3U));
    }
    ByteSlice sep = slice_from_cstr(" > ");
    for (u32 index = first; index < count; index += 1U) {
        if (index > first || first > 0U) {
            copy_bytes(dest, &offset, sep);
        }
        ByteSlice name = names[index];
        bool only_inner = index + 1U == count && first + 1U == count;
        if (only_inner) {
            name = ui_text_fit(name, max_u32(spec->budget, 1U), spec->width_mode);
        }
        copy_bytes(dest, &offset, name);
    }
    *out_text = slice_from_parts(dest, offset);
    return STATUS_OK;
}

/**
 * return the line-ending and BOM indicator label for buffer.
 *
 * @param buffer buffer to inspect.
 * @return encoding badge slice, or empty slice for plain LF files.
 */
[[nodiscard]] static ByteSlice encoding_label(const Buffer* buffer) {
    if (buffer_has_bom(buffer)) {
        if (buffer_is_crlf(buffer)) {
            return slice_from_cstr("BOM CRLF");
        }
        return slice_from_cstr("BOM");
    }
    if (buffer_is_crlf(buffer)) {
        return slice_from_cstr("CRLF");
    }
    return slice_empty();
}

/**
 * append active job, filter, installer, and message state onto line.
 *
 * @param line destination status line buffer.
 * @param context edit context for the focused view.
 * @param cursor_byte primary cursor byte offset.
 */
static void status_append_activity(
    RenderStatusLine* line,
    const EditCtx* context,
    u64 cursor_byte
) {
    if (editor_has_jobs(context->ws) && view_id_eq(context->ws->job.view, context->view_id)) {
        status_append_cstr(line, job_label(&context->ws->job));
        status_append_u64(line, job_progress_percent(context->ws));
        status_append_cstr(line, "%");
    }
    if (editor_has_filter(context->ws)) {
        u64 done = 0U;
        u64 total = 0U;
        filter_progress(context->ws, &done, &total);
        if (context->ws->filter.phase == FILTER_READY) {
            status_append_cstr(line, " | filter pending ");
        } else {
            status_append_cstr(line, " | filtering ");
        }
        status_append_u64(line, done);
        status_append_cstr(line, "/");
        status_append_u64(line, total);
    }
    if (ginst_has_active(context->ws)) {
        status_append_cstr(line, " | installing ");
        status_append_cstr(line, context->ws->ginst.spec.name);
    }
    if (context->ws->msg_log->message_len > 0U) {
        status_append_cstr(line, " | ");
        status_append(
            line, slice_from_parts(context->ws->msg_log->message, context->ws->msg_log->message_len)
        );
    } else {
        status_append_diag_text(line, lsp_doc_diags(context->slot->lsp), cursor_byte);
    }
}

/**
 * append pending input, wrap flag, encoding, and status tail sections to line.
 *
 * @param line destination status line buffer.
 * @param context edit context for the focused view.
 * @param cursor_byte primary cursor byte offset.
 */
static void status_append_tail(RenderStatusLine* line, const EditCtx* context, u64 cursor_byte) {
    bool has_pending = context->ws->modal.count > 0U || context->ws->modal.reg_char != 0U;
    if (!has_pending) {
        has_pending = context->ws->modal.pending != PENDING_NONE;
    }
    if (has_pending) {
        status_append_cstr(line, " | ");
        status_append_pending(line, context);
    }
    if (!context->view->cfg.wrap) {
        status_append_cstr(line, " | nowrap");
    }
    ByteSlice encoding = encoding_label(context->buf);
    if (!context->ws->options.ui.powerline && encoding.len > 0U) {
        status_append_cstr(line, " | ");
        status_append(line, encoding);
    }
    status_append_activity(line, context, cursor_byte);
}

/**
 * compute zero-based line index and visual column for cursor_byte.
 *
 * @param context edit context for the target view.
 * @param cursor_byte byte offset to convert.
 * @param out_line output receiving zero-based line index.
 * @param out_column output receiving zero-based display column.
 * @return success on completion, or a buffer or scan error.
 */
[[nodiscard]] static ExecStatus cursor_position(
    const EditCtx* context,
    u64 cursor_byte,
    u64* out_line,
    u64* out_column
) {
    u64 line_start = 0U;
    TRY(buffer_line_at(context->buf, cursor_byte, out_line, &line_start));
    Scan scan = { 0 };
    scan_init(&scan, context->buf);
    ScanSpan span = { .line_start = line_start, .position = cursor_byte };
    *out_column =
        scan_column_of(&scan, context->view->cfg.tabstop, context->view->cfg.width_mode, span);
    return scan.status;
}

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
) {
    bool focused = render_is_focused(context);
    u64 line_index = 0U;
    u64 column = 0U;
    TRY(cursor_position(context, cursor_byte, &line_index, &column));
    status_append_cstr(line, " ");
    if (focused) {
        status_append_cstr(line, mode_label(context->ws->modal.mode));
        status_append_cstr(line, " ");
    }
    if (buffer_file_path(context->buf).len == 0U) {
        status_append_cstr(line, "[No Name]");
    } else {
        status_append_path(line, context);
    }
    if (ws_buffer_dirty(context->ws, context->view->buffer)) {
        status_append_cstr(line, " [+]");
    }
    status_append_cstr(line, " | ");
    status_append_u64(line, line_index + 1U);
    status_append_cstr(line, ":");
    status_append_u64(line, column + 1U);
    status_append_cstr(line, " | ");
    u64 sel_count = sel_set_count(context->view->sel);
    status_append_u64(line, sel_count);
    if (sel_count == 1U) {
        status_append_cstr(line, " sel");
    } else {
        status_append_cstr(line, " sels");
    }
    status_append_diags(line, lsp_doc_diags(context->slot->lsp));
    if (focused) {
        status_append_tail(line, context, cursor_byte);
    }
    return STATUS_OK;
}

/**
 * map the active editor mode to the powerline status mode enum.
 *
 * @param context edit context for the target view.
 * @return powerline mode value; unfocused views render as normal.
 */
[[nodiscard]] static StatusMode status_mode(const EditCtx* context) {
    if (!render_is_focused(context)) {
        return STATUS_MODE_NORMAL;
    }
    switch (context->ws->modal.mode) {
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

/**
 * populate the document section of a powerline status row.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing breadcrumb text.
 * @param cursor_byte primary cursor byte offset.
 * @param out_doc destination document status sub-struct.
 * @return success on completion, or a breadcrumb allocation error.
 */
[[nodiscard]] static ExecStatus build_status_doc(
    const EditCtx* context,
    Arena* frame,
    u64 cursor_byte,
    StatusDocument* out_doc
) {
    Workspace* workspace = context->ws;
    BufferSlot* slot = context->slot;
    ByteSlice path = buffer_file_path(context->buf);
    ByteSlice language = slice_empty();
    bool has_language = ws_buffer_language(workspace, slot, &language);
    ByteSlice symbol = slice_empty();
    if (lsp_doc_state(slot->lsp) == LSP_DOC_OPEN) {
        CrumbSpec crumb = {
            .symbols = lsp_doc_symbols(slot->lsp),
            .position = cursor_byte,
            .budget = max_u32(CRUMB_MIN_CELLS, context->view->rect.w / 3U),
            .width_mode = context->view->cfg.width_mode,
        };
        TRY(breadcrumb_text(frame, &crumb, &symbol));
    }
    ByteSlice display_path = path;
    IconId file_icon = ICON_FILE_GENERIC;
    if (path.len == 0U) {
        display_path = slice_from_cstr("[No Name]");
    } else {
        file_icon = icon_for_path(path);
    }
    IconId lang_icon = ICON_FILE_GENERIC;
    ByteSlice display_lang = slice_empty();
    if (has_language) {
        display_lang = language;
        lang_icon = icon_for_language(language);
    }
    *out_doc = (StatusDocument){
        .path = display_path,
        .symbol = symbol,
        .language = display_lang,
        .encoding = encoding_label(context->buf),
        .language_icon = lang_icon,
        .file_icon = file_icon,
        .dirty = ws_buffer_dirty(workspace, context->view->buffer),
    };
    return STATUS_OK;
}

/**
 * populate the powerline metadata struct for one rendered view.
 *
 * @param context edit context for the target view.
 * @param frame scratch arena backing breadcrumb text.
 * @param cursor_byte primary cursor byte offset.
 * @param out_info destination statusline info struct.
 * @return success on completion, or a cursor, git, or breadcrumb error.
 */
[[nodiscard]] static ExecStatus fill_status_info(
    const EditCtx* context,
    Arena* frame,
    u64 cursor_byte,
    StatusInfo* out_info
) {
    Workspace* workspace = context->ws;
    BufferSlot* slot = context->slot;
    u64 line_index = 0U;
    u64 column = 0U;
    TRY(cursor_position(context, cursor_byte, &line_index, &column));
    ByteSlice path = buffer_file_path(context->buf);
    if (!slot->git_fresh) {
        TRY(git_head_read(workspace->allocator, frame, path, &slot->git));
        slot->git_fresh = true;
    }
    StatusDocument doc = { 0 };
    TRY(build_status_doc(context, frame, cursor_byte, &doc));
    u64 lines = buffer_line_count(context->buf);
    u64 percent = 0U;
    if (lines > 0U) {
        percent = (line_index + 1U) * 100U / lines;
    }
    i32 clock_minute = -1;
    if (workspace->options.ui.clock) {
        clock_minute = workspace->timing.clock_minute;
    }
    *out_info = (StatusInfo){
        .meta = {
            .mode = status_mode(context),
            .focused = render_is_focused(context),
            .git = slot->git,
            .clock_minute = clock_minute,
            .extra_error = false,
        },
        .doc = doc,
        .cursor = {
            .selections = sel_set_count(context->view->sel),
            .percent = narrow_u32(percent),
            .line = line_index + 1U,
            .column = column + 1U,
        },
        .diag = {
            .errors = lsp_diags_severity_count(lsp_doc_diags(slot->lsp), LSP_SEV_ERROR),
            .warnings = lsp_diags_severity_count(lsp_doc_diags(slot->lsp), LSP_SEV_WARNING),
        },
    };
    return STATUS_OK;
}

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
) {
    StatusInfo info = { 0 };
    TRY(fill_status_info(context, frame, cursor_byte, &info));
    RenderStatusLine tail = { 0 };
    bool focused = render_is_focused(context);
    if (focused) {
        status_append_tail(&tail, context, cursor_byte);
    }
    ByteSlice extra = slice_from_parts(tail.data, tail.length);
    if (extra.len >= STATUS_TAIL_LEAD) {
        extra = slice_drop(extra, STATUS_TAIL_LEAD);
    }
    info.meta.extra = extra;
    if (focused && context->ws->msg_log->message_len > 0U) {
        info.meta.extra_error = context->ws->msg_log->message_is_error;
    }
    ViewRect rect = context->view->rect;
    u16 row = narrow_u16(static_cast(u32, rect.y) + rect.h - 1U);
    StatusSpans spans = { 0 };
    StatusDrawRequest request = {
        .row = row,
        .column = rect.x,
        .cols = rect.w,
        .info = &info,
        .theme = context->ws->theme,
        .nerd = context->ws->options.ui.icons,
        .width_mode = context->view->cfg.width_mode,
    };
    TRY(statusline_draw(grid, request, &spans));
    if (spans.diag_w == 0U) {
        return STATUS_OK;
    }
    ViewRect diag = {
        .x = narrow_u16(static_cast(u32, rect.x) + spans.diag_x),
        .y = row,
        .w = spans.diag_w,
        .h = 1U,
    };
    return hit_map_push(context->ws->mouse.hits, diag, HIT_STATUS_DIAG, context->view_id.raw);
}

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
) {
    ByteSlice space = slice_from_cstr(" ");
    for (u16 offset = 0U; offset < count; offset += 1U) {
        CellPutSpec spec = {
            .row = row,
            .column = narrow_u16(static_cast(u32, start_col) + offset),
            .cluster = space,
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, spec));
    }
    return STATUS_OK;
}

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
) {
    u64 next = grapheme_next_break(text, offset);
    ByteSlice cluster = slice_sub(text, offset, next);
    TextToken token = { 0 };
    bool decoded = utf8_decode_next(cluster, 0U, &token);
    assert(decoded);
    static_cast(void, decoded);
    *out_next = next;
    if (token_is_control(token)) {
        *out_cluster = slice_from_cstr("?");
        return 1U;
    }
    *out_cluster = cluster;
    return min_u32(grapheme_width(cluster, width_mode), 2U);
}

/**
 * render the plain single-row status bar for one view and pad remaining width.
 *
 * @param context edit context for the target view.
 * @param grid destination cell grid.
 * @param text formatted status line bytes.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] ExecStatus render_draw_status(
    const EditCtx* context,
    CellGrid* grid,
    ByteSlice text
) {
    bool focused = render_is_focused(context);
    const Theme* theme = context->ws->theme;
    ThemeRole fg_role = THEME_ROLE_STATUS_UNFOCUSED_FG;
    ThemeRole bg_role = THEME_ROLE_STATUS_UNFOCUSED_BG;
    if (focused) {
        fg_role = THEME_ROLE_STATUS_FOCUSED_FG;
        bg_role = THEME_ROLE_STATUS_FOCUSED_BG;
    }
    CellStyle style = {
        .foreground = theme_role_color(theme, fg_role),
        .background = theme_role_color(theme, bg_role),
        .attrs = theme_status_attrs(theme, focused),
    };
    ViewRect rect = context->view->rect;
    u16 row = narrow_u16(static_cast(u32, rect.y) + rect.h - 1U);
    u64 column = 0U;
    u64 offset = 0U;
    while (offset < text.len) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width =
            render_cluster_width(text, offset, context->view->cfg.width_mode, &next, &cluster);
        offset = next;
        if (width == 0U) {
            continue;
        }
        if (column + width > rect.w) {
            break;
        }
        CellPutSpec spec = {
            .row = row,
            .column = narrow_u16(static_cast(u64, rect.x) + column),
            .cluster = cluster,
            .width = narrow_u8(width),
            .style = style,
        };
        TRY(cell_grid_put(grid, spec));
        column += width;
    }
    u16 used = narrow_u16(column);
    u16 start_col = narrow_u16(static_cast(u32, rect.x) + used);
    u16 remain = narrow_u16(static_cast(u32, rect.w) - used);
    return render_fill_spaces(grid, row, start_col, remain, style);
}
