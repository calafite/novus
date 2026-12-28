/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#include "editor/render.h"
#include "render_internal.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/filter.h"
#include "editor/grammar_install.h"
#include "editor/job.h"
#include "editor/picker.h"
#include "editor/popup.h"
#include "editor/tree.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp/overlay.h"
#include "selection/cursor.h"
#include "selection/scan.h"
#include "selection/selection.h"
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

constexpr u32 STATUS_LINE_CAP = 1024U;
constexpr u64 STATUS_PATH_MIN = 12U;
constexpr u64 STATUS_TAIL_LEAD = 3U;
constexpr u32 CRUMB_MIN_CELLS = 12U;
constexpr u32 CRUMB_ELLIPSIS_CELLS = 1U;
constexpr u32 CRUMB_SEP_CELLS = 3U;
constexpr u32 MATCH_POS_CAP = 64U;

typedef struct {
    u8 data[STATUS_LINE_CAP];
    u32 length;
} StatusLine;

typedef struct {
    const LspSymbols* symbols;
    u64 position;
    u32 budget;
    WidthMode width_mode;
} CrumbSpec;

typedef struct {
    u16 row;
    u16 start_col;
    u16 avail;
    ByteSlice text;
    u64 cursor_bytes;
    WidthMode width_mode;
    CellStyle style;
} LineDrawSpec;

typedef struct {
    u16 row;
    u16 start_col;
    u16 width;
    ByteSlice label;
    ByteSlice query;
    bool selected;
    WidthMode width_mode;
    const Theme* theme;
} ItemRowSpec;

typedef struct {
    u16 row;
    u16 box_x;
    u16 box_w;
    const char* left_glyph;
    const char* right_glyph;
    CellColor foreground;
    CellColor background;
} HlineSpec;

typedef struct {
    u16 box_x;
    u16 box_y;
    u16 box_w;
    u16 box_h;
    u16 inner_w;
    u32 match_count;
    u32 list_rows;
} PickerBox;

/**
 * return the terminal cursor shape matching the workspace modal state.
 *
 * @param workspace active workspace to inspect, must not be null.
 * @return block cursor for normal and select modes, bar cursor otherwise.
 */
[[nodiscard]] CursorShape render_cursor_shape(const Workspace* workspace) {
    assert(workspace != nullptr);

    switch (workspace->mode) {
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
    if (context->ws->mode == MODE_INSERT && render_is_focused(context)) {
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
 * append a byte slice into the fixed-capacity status line buffer.
 *
 * @param line destination status line buffer.
 * @param text bytes to append, truncated when remaining capacity is smaller.
 */
static void status_append(StatusLine* line, ByteSlice text) {
    u64 room = static_cast(u64, STATUS_LINE_CAP) - line->length;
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
static void status_append_cstr(StatusLine* line, const char* text) {
    status_append(line, slice_from_cstr(text));
}

/**
 * format an unsigned 64-bit integer in decimal into the status line buffer.
 *
 * @param line destination status line buffer.
 * @param value unsigned value to format.
 */
static void status_append_u64(StatusLine* line, u64 value) {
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
static void status_append_path(StatusLine* line, const EditCtx* context) {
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
static void status_append_pending(StatusLine* line, const EditCtx* context) {
    if (context->ws->count > 0U) {
        status_append_u64(line, context->ws->count);
    }
    if (context->ws->reg_char != 0U) {
        status_append_cstr(line, "\"");
        status_append(line, slice_from_parts(&context->ws->reg_char, 1U));
    }
    status_append(line, slice_from_parts(context->ws->pending_keys, context->ws->pending_len));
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
static void status_append_diags(StatusLine* line, const LspDiagSet* diags) {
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
static void status_append_diag_text(StatusLine* line, const LspDiagSet* diags, u64 position) {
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
static void status_append_activity(StatusLine* line, const EditCtx* context, u64 cursor_byte) {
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
    if (context->ws->message_len > 0U) {
        status_append_cstr(line, " | ");
        status_append(line, slice_from_parts(context->ws->message, context->ws->message_len));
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
static void status_append_tail(StatusLine* line, const EditCtx* context, u64 cursor_byte) {
    bool has_pending = context->ws->count > 0U || context->ws->reg_char != 0U;
    if (!has_pending) {
        has_pending = context->ws->pending != PENDING_NONE;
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
    *out_column = scan_column_of(
        &scan, context->view->cfg.tabstop, context->view->cfg.width_mode, line_start, cursor_byte
    );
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
[[nodiscard]] static ExecStatus build_status(
    const EditCtx* context,
    u64 cursor_byte,
    StatusLine* line
) {
    bool focused = render_is_focused(context);
    u64 line_index = 0U;
    u64 column = 0U;
    TRY(cursor_position(context, cursor_byte, &line_index, &column));
    status_append_cstr(line, " ");
    if (focused) {
        status_append_cstr(line, mode_label(context->ws->mode));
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
    switch (context->ws->mode) {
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
        clock_minute = workspace->clock_minute;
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
[[nodiscard]] static ExecStatus draw_powerline(
    const EditCtx* context,
    CellGrid* grid,
    Arena* frame,
    u64 cursor_byte
) {
    StatusInfo info = { 0 };
    TRY(fill_status_info(context, frame, cursor_byte, &info));
    StatusLine tail = { 0 };
    bool focused = render_is_focused(context);
    if (focused) {
        status_append_tail(&tail, context, cursor_byte);
    }
    ByteSlice extra = slice_from_parts(tail.data, tail.length);
    if (extra.len >= STATUS_TAIL_LEAD) {
        extra = slice_drop(extra, STATUS_TAIL_LEAD);
    }
    info.meta.extra = extra;
    if (focused && context->ws->message_len > 0U) {
        info.meta.extra_error = context->ws->message_is_error;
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
[[nodiscard]] static ExecStatus fill_spaces(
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
[[nodiscard]] static u32 next_cluster_width(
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
[[nodiscard]] static ExecStatus draw_status_row(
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
            next_cluster_width(text, offset, context->view->cfg.width_mode, &next, &cluster);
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
    return fill_spaces(grid, row, start_col, remain, style);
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
        return draw_powerline(&context, grid, frame, cursor_byte);
    }
    StatusLine line = { 0 };
    TRY(build_status(&context, cursor_byte, &line));
    return draw_status_row(&context, grid, slice_from_parts(line.data, line.length));
}

/**
 * draw vertical split separator columns between side-by-side workspace panes.
 *
 * @param workspace active workspace supplying split geometry and theme.
 * @param grid destination cell grid.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus render_borders(const Workspace* workspace, CellGrid* grid) {
    const Theme* theme = workspace->theme;
    CellColor border_bg = theme_role_color(theme, THEME_ROLE_BORDER_BG);
    if (color_is_default(border_bg)) {
        border_bg = theme_role_color(theme, THEME_ROLE_BG);
    }
    CellStyle style = {
        .foreground = theme_role_color(theme, THEME_ROLE_BORDER_FG),
        .background = border_bg,
        .attrs = 0U,
    };
    ByteSlice bar = slice_from_cstr("\xE2\x94\x82");
    for (u32 index = 1U; index < slab_capacity(workspace->splits); index += 1U) {
        if (!slab_is_live(workspace->splits, index)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
        if (node->kind != SPLIT_VERTICAL || !node->has_border) {
            continue;
        }
        for (u32 row = 0U; row < node->rect.h; row += 1U) {
            CellPutSpec spec = {
                .row = narrow_u16(static_cast(u32, node->rect.y) + row),
                .column = node->border_x,
                .cluster = bar,
                .width = 1U,
                .style = style,
            };
            TRY(cell_grid_put(grid, spec));
        }
    }
    return STATUS_OK;
}

/**
 * measure the total terminal display width in columns for text.
 *
 * @param text UTF-8 byte slice to measure.
 * @param width_mode active terminal display width mode.
 * @return display column width.
 */
[[nodiscard]] static u64 prompt_visual_cols(ByteSlice text, WidthMode width_mode) {
    u64 column = 0U;
    u64 offset = 0U;
    while (offset < text.len) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = next_cluster_width(text, offset, width_mode, &next, &cluster);
        offset = next;
        column += width;
    }
    return column;
}

/**
 * return the leading prompt prefix text for a command or input prompt kind.
 *
 * @param workspace active workspace for tree deletion prompt text.
 * @param kind prompt kind being rendered.
 * @return prefix slice displayed before user input.
 */
[[nodiscard]] static ByteSlice prompt_label(const Workspace* workspace, PromptKind kind) {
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
        return tree_prompt_label(workspace);
    }
    return slice_from_cstr(":");
}

typedef struct {
    u64 scroll_col;
    u64 vcol;
    ByteSlice cluster;
    u32 width;
} ScrollStep;

/**
 * write one visible grapheme cluster into a horizontally scrolled line slot.
 *
 * @param grid destination cell grid.
 * @param spec row geometry, text, and style parameters.
 * @param step scroll position, current visual column, cluster, and display width.
 * @param out_continue output set to false when the right viewport edge is reached.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus emit_scrolled_cluster(
    CellGrid* grid,
    const LineDrawSpec* spec,
    ScrollStep* step,
    bool* out_continue
) {
    ByteSlice space = slice_from_cstr(" ");
    *out_continue = true;
    if (step->vcol + step->width <= step->scroll_col) {
        step->vcol += step->width;
        return STATUS_OK;
    }
    if (step->vcol < step->scroll_col) {
        CellPutSpec put = {
            .row = spec->row,
            .column = spec->start_col,
            .cluster = space,
            .width = 1U,
            .style = spec->style,
        };
        step->vcol += step->width;
        return cell_grid_put(grid, put);
    }
    u64 relative = step->vcol - step->scroll_col;
    if (relative >= spec->avail) {
        *out_continue = false;
        return STATUS_OK;
    }
    u16 screen_col = narrow_u16(static_cast(u64, spec->start_col) + relative);
    if (relative + step->width > spec->avail) {
        CellPutSpec put = {
            .row = spec->row,
            .column = screen_col,
            .cluster = space,
            .width = 1U,
            .style = spec->style,
        };
        *out_continue = false;
        return cell_grid_put(grid, put);
    }
    CellPutSpec put = {
        .row = spec->row,
        .column = screen_col,
        .cluster = step->cluster,
        .width = narrow_u8(step->width),
        .style = spec->style,
    };
    step->vcol += step->width;
    return cell_grid_put(grid, put);
}

/**
 * render horizontally scrolled single-line editable text and compute its cursor.
 *
 * @param grid destination cell grid.
 * @param spec target row, span, text, cursor offset, width mode, and style.
 * @param out_cursor output receiving the rendered hardware cursor position.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_scrolled_line(
    CellGrid* grid,
    const LineDrawSpec* spec,
    RenderCursor* out_cursor
) {
    if (spec->avail == 0U) {
        u16 column = 0U;
        if (spec->start_col > 0U) {
            column = narrow_u16(static_cast(u32, spec->start_col) - 1U);
        }
        *out_cursor = (RenderCursor){ .row = spec->row, .col = column, .visible = true };
        return STATUS_OK;
    }
    u64 cursor_bytes = min_u64(spec->cursor_bytes, spec->text.len);
    u64 cursor_vis = prompt_visual_cols(slice_take(spec->text, cursor_bytes), spec->width_mode);
    u64 scroll_col = 0U;
    if (cursor_vis >= spec->avail) {
        scroll_col = cursor_vis + 1U - spec->avail;
    }
    ScrollStep step = { .scroll_col = scroll_col, .vcol = 0U };
    u64 offset = 0U;
    while (offset < spec->text.len) {
        u64 next = 0U;
        u32 width = next_cluster_width(spec->text, offset, spec->width_mode, &next, &step.cluster);
        offset = next;
        if (width == 0U) {
            continue;
        }
        step.width = width;
        bool keep_going = true;
        TRY(emit_scrolled_cluster(grid, spec, &step, &keep_going));
        if (!keep_going) {
            break;
        }
    }
    u64 cursor_rel = min_u64(cursor_vis - scroll_col, static_cast(u64, spec->avail) - 1U);
    *out_cursor = (RenderCursor){
        .row = spec->row,
        .col = narrow_u16(static_cast(u64, spec->start_col) + cursor_rel),
        .visible = true,
    };
    return STATUS_OK;
}

/**
 * render the bottom command or search prompt bar and place the hardware cursor.
 *
 * @param workspace active workspace supplying prompt text and theme.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the prompt cursor position.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus render_command_bar(
    const Workspace* workspace,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    u16 row = narrow_u16(static_cast(u32, workspace->rows) - 1U);
    const Theme* theme = workspace->theme;
    CellColor foreground = theme_role_color(theme, THEME_ROLE_COMMAND_FG);
    if (color_is_default(foreground)) {
        foreground = theme_role_color(theme, THEME_ROLE_FG);
    }
    CellColor background = theme_role_color(theme, THEME_ROLE_COMMAND_BG);
    if (color_is_default(background)) {
        background = theme_role_color(theme, THEME_ROLE_BG);
    }
    CellStyle style = { .foreground = foreground, .background = background, .attrs = 0U };
    TRY(fill_spaces(grid, row, 0U, workspace->cols, style));

    ByteSlice label = prompt_label(workspace, workspace->prompt.kind);
    u64 label_cols = min_u64(label.len, workspace->cols);
    for (u64 index = 0U; index < label_cols; index += 1U) {
        CellPutSpec put = {
            .row = row,
            .column = narrow_u16(index),
            .cluster = slice_sub(label, index, index + 1U),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
    }
    if (workspace->cols <= label.len) {
        *out_cursor = (RenderCursor){ .row = row, .col = 0U, .visible = true };
        return STATUS_OK;
    }
    LineDrawSpec spec = {
        .row = row,
        .start_col = narrow_u16(label.len),
        .avail = narrow_u16(static_cast(u64, workspace->cols) - label.len),
        .text = byte_buffer_slice(workspace->prompt.text),
        .cursor_bytes = workspace->prompt.cursor,
        .width_mode = workspace->options.layout.width_mode,
        .style = style,
    };
    return draw_scrolled_line(grid, &spec, out_cursor);
}

/**
 * format an unsigned 32-bit decimal integer into out and return byte length.
 *
 * @param value unsigned value to format.
 * @param out caller buffer holding at least 16 bytes.
 * @return number of ASCII digit bytes written.
 */
[[nodiscard]] static u32 format_u32_str(u32 value, u8* out) {
    u8 reversed[16];
    u32 count = 0U;
    do {
        reversed[count] = narrow_u8('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    for (u32 index = 0U; index < count; index += 1U) {
        out[index] = reversed[count - 1U - index];
    }
    return count;
}

/**
 * draw the highlighted label text inside a picker row after the marker column.
 *
 * @param grid destination cell grid.
 * @param spec row bounds, label, query, width mode, and theme.
 * @param text_col starting column of label text.
 * @param text_width available columns for label text.
 * @param row_style default row style applied to unmatched characters.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_label(
    CellGrid* grid,
    const ItemRowSpec* spec,
    u16 text_col,
    u16 text_width,
    CellStyle row_style
) {
    u32 match_pos[MATCH_POS_CAP];
    u32 match_total = picker_match_positions(spec->label, spec->query, match_pos, MATCH_POS_CAP);
    u32 match_idx = 0U;
    u32 column = 0U;
    u64 offset = 0U;
    while (offset < spec->label.len) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = next_cluster_width(spec->label, offset, spec->width_mode, &next, &cluster);
        if (width == 0U) {
            offset = next;
            continue;
        }
        if (column + width > text_width) {
            break;
        }
        while (match_idx < match_total && match_pos[match_idx] < offset) {
            match_idx += 1U;
        }
        bool matched = false;
        if (match_idx < match_total && match_pos[match_idx] >= offset) {
            matched = match_pos[match_idx] < next;
        }
        CellStyle style = row_style;
        if (matched) {
            style.foreground = theme_role_color(spec->theme, THEME_ROLE_PICKER_MATCH_FG);
            style.attrs = CELL_ATTR_BOLD;
        }
        CellPutSpec put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, text_col) + column),
            .cluster = cluster,
            .width = narrow_u8(width),
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        column += width;
        offset = next;
    }
    return STATUS_OK;
}

/**
 * draw one picker result row with fuzzy-match highlighting.
 *
 * @param grid destination cell grid.
 * @param spec row bounds, label, query, selection state, width mode, and theme.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_item(CellGrid* grid, const ItemRowSpec* spec) {
    ThemeRole fg_role = THEME_ROLE_PICKER_FG;
    ThemeRole bg_role = THEME_ROLE_PICKER_BG;
    if (spec->selected) {
        fg_role = THEME_ROLE_PICKER_SEL_FG;
        bg_role = THEME_ROLE_PICKER_SEL_BG;
    }
    CellStyle row_style = {
        .foreground = theme_role_color(spec->theme, fg_role),
        .background = theme_role_color(spec->theme, bg_role),
        .attrs = 0U,
    };
    TRY(fill_spaces(grid, spec->row, spec->start_col, spec->width, row_style));

    u16 text_col = spec->start_col;
    u16 text_width = spec->width;
    if (spec->width >= 4U) {
        ByteSlice marker = slice_from_cstr(" ");
        if (spec->selected) {
            marker = slice_from_cstr(">");
        }
        CellPutSpec put = {
            .row = spec->row,
            .column = spec->start_col,
            .cluster = marker,
            .width = 1U,
            .style = row_style,
        };
        TRY(cell_grid_put(grid, put));
        text_col = narrow_u16(static_cast(u32, spec->start_col) + 2U);
        text_width = narrow_u16(static_cast(u32, spec->width) - 2U);
    }
    return draw_picker_label(grid, spec, text_col, text_width, row_style);
}

/**
 * draw a horizontal box-drawing border row with left and right corner glyphs.
 *
 * @param grid destination cell grid.
 * @param spec row coordinates, corner glyphs, and border colors.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_hline(CellGrid* grid, const HlineSpec* spec) {
    ByteSlice hbar = slice_from_cstr("\xE2\x94\x80");
    CellStyle style = { .foreground = spec->foreground,
                        .background = spec->background,
                        .attrs = 0U };
    CellPutSpec left = {
        .row = spec->row,
        .column = spec->box_x,
        .cluster = slice_from_cstr(spec->left_glyph),
        .width = 1U,
        .style = style,
    };
    TRY(cell_grid_put(grid, left));
    for (u16 offset = 1U; offset + 1U < spec->box_w; offset += 1U) {
        CellPutSpec mid = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->box_x) + offset),
            .cluster = hbar,
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, mid));
    }
    CellPutSpec right = {
        .row = spec->row,
        .column = narrow_u16(static_cast(u32, spec->box_x) + spec->box_w - 1U),
        .cluster = slice_from_cstr(spec->right_glyph),
        .width = 1U,
        .style = style,
    };
    return cell_grid_put(grid, right);
}

/**
 * return the title prefix label displayed on the picker border.
 *
 * @param kind active picker category.
 * @return title prefix slice.
 */
[[nodiscard]] static ByteSlice picker_title(PickerKind kind) {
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

/**
 * draw the top border of the picker modal box including match/total counts.
 *
 * @param grid destination cell grid.
 * @param box picker geometry and match count.
 * @param picker active picker state.
 * @param theme active color theme.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_top(
    CellGrid* grid,
    const PickerBox* box,
    const PickerState* picker,
    const Theme* theme
) {
    CellColor foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG);
    CellColor background = theme_role_color(theme, THEME_ROLE_PICKER_BG);
    HlineSpec hline = {
        .row = box->box_y,
        .box_x = box->box_x,
        .box_w = box->box_w,
        .left_glyph = "\xE2\x94\x8C",
        .right_glyph = "\xE2\x94\x90",
        .foreground = foreground,
        .background = background,
    };
    TRY(draw_picker_hline(grid, &hline));

    u8 title[64];
    u32 title_len = 0U;
    ByteSlice kind_name = picker_title(picker->kind);
    core_memcpy(title + title_len, kind_name.ptr, kind_name.len);
    title_len += narrow_u32(kind_name.len);
    title_len += format_u32_str(box->match_count, title + title_len);
    title[title_len] = '/';
    title_len += 1U;
    title_len += format_u32_str(picker_item_count(picker), title + title_len);
    title[title_len] = ')';
    title_len += 1U;
    title[title_len] = ' ';
    title_len += 1U;

    CellStyle style = { .foreground = foreground, .background = background, .attrs = 0U };
    u16 column = narrow_u16(static_cast(u32, box->box_x) + 2U);
    u16 limit = narrow_u16(static_cast(u32, box->box_x) + box->box_w - 1U);
    for (u32 index = 0U; index < title_len; index += 1U) {
        if (column >= limit) {
            break;
        }
        CellPutSpec put = {
            .row = box->box_y,
            .column = column,
            .cluster = slice_from_parts(&title[index], 1U),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        column = narrow_u16(static_cast(u32, column) + 1U);
    }
    return STATUS_OK;
}

/**
 * render the compact full-screen picker used when the terminal is very small.
 *
 * @param workspace active workspace supplying picker state and theme.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the query cursor position.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus render_picker_compact(
    Workspace* workspace,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    const PickerState* picker = &workspace->picker;
    const Theme* theme = workspace->theme;
    WidthMode width_mode = workspace->options.layout.width_mode;
    ByteSlice query = byte_buffer_slice(picker->query);
    CellStyle style = {
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    TRY(fill_spaces(grid, 0U, 0U, workspace->cols, style));
    CellPutSpec prompt = {
        .row = 0U,
        .column = 0U,
        .cluster = slice_from_cstr(">"),
        .width = 1U,
        .style = style,
    };
    TRY(cell_grid_put(grid, prompt));
    if (workspace->cols < 3U) {
        u16 column = narrow_u16(static_cast(u32, workspace->cols) - 1U);
        *out_cursor = (RenderCursor){ .row = 0U, .col = column, .visible = true };
    } else {
        LineDrawSpec line = {
            .row = 0U,
            .start_col = 2U,
            .avail = narrow_u16(static_cast(u32, workspace->cols) - 2U),
            .text = query,
            .cursor_bytes = picker->cursor,
            .width_mode = width_mode,
            .style = style,
        };
        TRY(draw_scrolled_line(grid, &line, out_cursor));
    }
    u32 match_count = picker_match_count(picker);
    for (u16 row = 1U; row < workspace->rows; row += 1U) {
        u32 index = picker->scroll_top + static_cast(u32, row - 1U);
        if (index >= match_count) {
            TRY(fill_spaces(grid, row, 0U, workspace->cols, style));
            continue;
        }
        const PickerMatch* match = picker_match_at(picker, index);
        ByteSlice label = picker_item_label(picker, picker_item_at(picker, match->item_idx));
        ItemRowSpec item = {
            .row = row,
            .start_col = 0U,
            .width = workspace->cols,
            .label = label,
            .query = query,
            .selected = index == picker->selected,
            .width_mode = width_mode,
            .theme = theme,
        };
        TRY(draw_picker_item(grid, &item));
        ViewRect cells = { .x = 0U, .y = row, .w = workspace->cols, .h = 1U };
        TRY(hit_map_push(workspace->mouse.hits, cells, HIT_PICKER_ITEM, index));
    }
    return STATUS_OK;
}

/**
 * clamp picker selection and scroll offset to match_count and visible rows.
 *
 * @param picker mutable picker state.
 * @param match_count current number of filtered matches.
 * @param list_rows visible list row capacity.
 */
static void clamp_picker_scroll(PickerState* picker, u32 match_count, u32 list_rows) {
    if (match_count == 0U) {
        picker->selected = 0U;
        picker->scroll_top = 0U;
        return;
    }
    if (picker->selected >= match_count) {
        picker->selected = match_count - 1U;
    }
    if (picker->selected < picker->scroll_top) {
        picker->scroll_top = picker->selected;
    } else if (list_rows > 0U && picker->selected >= picker->scroll_top + list_rows) {
        picker->scroll_top = picker->selected - list_rows + 1U;
    }
}

/**
 * render the query input row inside the framed modal picker overlay.
 *
 * @param workspace active workspace.
 * @param box framed picker geometry.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the query cursor position.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_picker_query_row(
    const Workspace* workspace,
    const PickerBox* box,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    const PickerState* picker = &workspace->picker;
    const Theme* theme = workspace->theme;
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
    ByteSlice vbar = slice_from_cstr("\xE2\x94\x82");
    u16 query_row = narrow_u16(static_cast(u32, box->box_y) + 1U);
    CellPutSpec left = {
        .row = query_row,
        .column = box->box_x,
        .cluster = vbar,
        .width = 1U,
        .style = border_style,
    };
    TRY(cell_grid_put(grid, left));
    TRY(fill_spaces(
        grid, query_row, narrow_u16(static_cast(u32, box->box_x) + 1U), box->inner_w, picker_style
    ));
    CellPutSpec prompt = {
        .row = query_row,
        .column = narrow_u16(static_cast(u32, box->box_x) + 1U),
        .cluster = slice_from_cstr(">"),
        .width = 1U,
        .style = picker_style,
    };
    TRY(cell_grid_put(grid, prompt));
    LineDrawSpec line = {
        .row = query_row,
        .start_col = narrow_u16(static_cast(u32, box->box_x) + 3U),
        .avail = narrow_u16(static_cast(u32, box->inner_w) - 2U),
        .text = byte_buffer_slice(picker->query),
        .cursor_bytes = picker->cursor,
        .width_mode = workspace->options.layout.width_mode,
        .style = picker_style,
    };
    TRY(draw_scrolled_line(grid, &line, out_cursor));
    CellPutSpec right = {
        .row = query_row,
        .column = narrow_u16(static_cast(u32, box->box_x) + box->box_w - 1U),
        .cluster = vbar,
        .width = 1U,
        .style = border_style,
    };
    return cell_grid_put(grid, right);
}

/**
 * render the visible match list rows inside the framed modal picker overlay.
 *
 * @param workspace active workspace.
 * @param box framed picker geometry.
 * @param grid destination cell grid.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus draw_picker_rows(
    Workspace* workspace,
    const PickerBox* box,
    CellGrid* grid
) {
    const PickerState* picker = &workspace->picker;
    const Theme* theme = workspace->theme;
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
    ByteSlice vbar = slice_from_cstr("\xE2\x94\x82");
    ByteSlice query = byte_buffer_slice(picker->query);
    u16 inner_x = narrow_u16(static_cast(u32, box->box_x) + 1U);
    u16 right_x = narrow_u16(static_cast(u32, box->box_x) + box->box_w - 1U);

    for (u32 offset = 0U; offset < box->list_rows; offset += 1U) {
        u16 row = narrow_u16(static_cast(u32, box->box_y) + 3U + offset);
        CellPutSpec left = {
            .row = row, .column = box->box_x, .cluster = vbar, .width = 1U, .style = border_style
        };
        TRY(cell_grid_put(grid, left));
        u32 index = picker->scroll_top + offset;
        if (index < box->match_count) {
            const PickerMatch* match = picker_match_at(picker, index);
            ByteSlice label = picker_item_label(picker, picker_item_at(picker, match->item_idx));
            ItemRowSpec item = {
                .row = row,
                .start_col = inner_x,
                .width = box->inner_w,
                .label = label,
                .query = query,
                .selected = index == picker->selected,
                .width_mode = workspace->options.layout.width_mode,
                .theme = theme,
            };
            TRY(draw_picker_item(grid, &item));
            ViewRect cells = { .x = inner_x, .y = row, .w = box->inner_w, .h = 1U };
            TRY(hit_map_push(workspace->mouse.hits, cells, HIT_PICKER_ITEM, index));
        } else {
            TRY(fill_spaces(grid, row, inner_x, box->inner_w, picker_style));
        }
        CellPutSpec right = {
            .row = row, .column = right_x, .cluster = vbar, .width = 1U, .style = border_style
        };
        TRY(cell_grid_put(grid, right));
    }
    return STATUS_OK;
}

/**
 * render the fuzzy picker overlay centered over the workspace grid.
 *
 * @param workspace active workspace supplying picker state and theme.
 * @param grid destination cell grid.
 * @param out_cursor output receiving the query cursor position.
 * @return success on completion, or a grid or hit-map error.
 */
[[nodiscard]] static ExecStatus render_picker_overlay(
    Workspace* workspace,
    CellGrid* grid,
    RenderCursor* out_cursor
) {
    PickerState* picker = &workspace->picker;
    u32 match_count = picker_match_count(picker);
    u32 list_rows = picker_visible_rows(workspace->rows, workspace->cols);
    clamp_picker_scroll(picker, match_count, list_rows);
    if (workspace->rows < 5U || workspace->cols < 12U) {
        return render_picker_compact(workspace, grid, out_cursor);
    }
    u16 box_w = narrow_u16(
        max_u32(12U, min_u32(workspace->cols, (static_cast(u32, workspace->cols) * 4U) / 5U))
    );
    u16 box_h = narrow_u16(
        max_u32(5U, min_u32(workspace->rows, (static_cast(u32, workspace->rows) * 4U) / 5U))
    );
    PickerBox box = {
        .box_x = narrow_u16((static_cast(u32, workspace->cols) - box_w) / 2U),
        .box_y = narrow_u16((static_cast(u32, workspace->rows) - box_h) / 2U),
        .box_w = box_w,
        .box_h = box_h,
        .inner_w = narrow_u16(static_cast(u32, box_w) - 2U),
        .match_count = match_count,
        .list_rows = list_rows,
    };
    const Theme* theme = workspace->theme;
    TRY(draw_picker_top(grid, &box, picker, theme));
    TRY(draw_picker_query_row(workspace, &box, grid, out_cursor));
    HlineSpec mid = {
        .row = narrow_u16(static_cast(u32, box.box_y) + 2U),
        .box_x = box.box_x,
        .box_w = box.box_w,
        .left_glyph = "\xE2\x94\x9C",
        .right_glyph = "\xE2\x94\xA4",
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
    };
    TRY(draw_picker_hline(grid, &mid));
    TRY(draw_picker_rows(workspace, &box, grid));
    HlineSpec bottom = {
        .row = narrow_u16(static_cast(u32, box.box_y) + box.box_h - 1U),
        .box_x = box.box_x,
        .box_w = box.box_w,
        .left_glyph = "\xE2\x94\x94",
        .right_glyph = "\xE2\x94\x98",
        .foreground = theme_role_color(theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
    };
    return draw_picker_hline(grid, &bottom);
}

/**
 * return the basename slice following the final slash in path.
 *
 * @param path input file path slice.
 * @return basename slice after the last slash.
 */
[[nodiscard]] static ByteSlice path_base_name(ByteSlice path) {
    u64 base = 0U;
    for (u64 index = 0U; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    return slice_drop(path, base);
}

/**
 * render the top buffer tabline when enabled and workspace columns are positive.
 *
 * @param workspace active workspace supplying open buffers and theme.
 * @param grid destination cell grid.
 * @param frame scratch arena backing the tab item view array.
 * @return success on completion, or an allocation or tabline error.
 */
[[nodiscard]] static ExecStatus render_tabline_view(
    const Workspace* workspace,
    CellGrid* grid,
    Arena* frame
) {
    if (workspace->top_rows == 0U || workspace->cols == 0U) {
        return STATUS_OK;
    }
    u32 total = ws_buffer_count(workspace);
    if (total == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(
        frame, static_cast(u64, total) * static_cast(u64, sizeof(TabItemView)), 8U, &raw
    ));
    TabItemView* items = raw;
    BufferId focused = ws_focused_view_const(workspace)->buffer;
    u32 active_index = 0U;
    u32 count = 0U;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice path = buffer_file_path(slot->buf);
        IconId icon = ICON_FILE_GENERIC;
        ByteSlice name = slice_from_cstr("[No Name]");
        if (path.len > 0U) {
            icon = icon_for_path(path);
            name = path_base_name(path);
        }
        ByteSlice language = slice_empty();
        if (ws_buffer_language(workspace, slot, &language)) {
            IconId by_language = icon_for_language(language);
            if (by_language != ICON_FILE_GENERIC) {
                icon = by_language;
            }
        }
        bool active = buffer_id_eq(id, focused);
        items[count] = (TabItemView){
            .buffer_id = id.raw,
            .name = name,
            .icon = icon,
            .errors = lsp_diags_severity_count(lsp_doc_diags(slot->lsp), LSP_SEV_ERROR),
            .warnings = lsp_diags_severity_count(lsp_doc_diags(slot->lsp), LSP_SEV_WARNING),
            .dirty = ws_buffer_dirty(workspace, id),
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
        .theme = workspace->theme,
        .nerd_icons = workspace->options.ui.icons,
        .width_mode = workspace->options.layout.width_mode,
    };
    return tabline_render(&view, grid, workspace->mouse.hits);
}

/**
 * test whether a file tree entry path matches or contains a buffer real path.
 *
 * @param entry_path filesystem path of the tree entry.
 * @param real resolved real path of an open buffer.
 * @param is_dir true when entry_path refers to a directory.
 * @return true when real equals entry_path or lies inside the directory.
 */
[[nodiscard]] static bool tree_path_covers(ByteSlice entry_path, ByteSlice real, bool is_dir) {
    if (!is_dir) {
        return slice_eq(entry_path, real);
    }
    if (real.len <= entry_path.len) {
        return false;
    }
    return slice_starts_with(real, entry_path) && real.ptr[entry_path.len] == '/';
}

/**
 * compute open, active, modified, and diagnostic overlays for one tree row.
 *
 * @param workspace active workspace to scan.
 * @param path filesystem path of the tree entry.
 * @param is_dir true when path refers to a directory.
 * @return aggregated status flags for the entry.
 */
[[nodiscard]] static TreeRowOverlay tree_row_overlay_for(
    const Workspace* workspace,
    ByteSlice path,
    bool is_dir
) {
    TreeRowOverlay overlay = { 0 };
    BufferId focused = ws_focused_view_const(workspace)->buffer;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice real = byte_buffer_slice(slot->real_path);
        if (real.len == 0U || !tree_path_covers(path, real, is_dir)) {
            continue;
        }
        overlay.open = true;
        overlay.current = overlay.current || buffer_id_eq(id, focused);
        overlay.modified = overlay.modified || ws_buffer_dirty(workspace, id);
        const LspDiagSet* diags = lsp_doc_diags(slot->lsp);
        overlay.error = overlay.error || lsp_diags_severity_count(diags, LSP_SEV_ERROR) > 0U;
        overlay.warning = overlay.warning || lsp_diags_severity_count(diags, LSP_SEV_WARNING) > 0U;
    }
    return overlay;
}

/**
 * render the left file tree sidebar when visible and backed by a root directory.
 *
 * @param workspace active workspace supplying tree state and theme.
 * @param grid destination cell grid.
 * @param frame scratch arena backing row overlays and temporary paths.
 * @return success on completion, or an allocation or tree render error.
 */
[[nodiscard]] static ExecStatus render_tree_sidebar(
    Workspace* workspace,
    CellGrid* grid,
    Arena* frame
) {
    if (workspace->tree_cols == 0U || !ftree_has_root(workspace->tree.model)) {
        return STATUS_OK;
    }
    u32 taken = static_cast(u32, workspace->reserved_rows) + workspace->top_rows;
    if (workspace->rows <= taken) {
        return STATUS_OK;
    }
    u16 height = narrow_u16(static_cast(u32, workspace->rows) - taken);
    tree_reveal_selected(workspace);
    const FileTree* tree = workspace->tree.model;
    u32 list_rows = tree_list_rows(workspace);
    u32 count = ftree_count(tree);
    u32 scroll_top = ftree_scroll(tree);
    u32 overlay_count = 0U;
    TreeRowOverlay* overlays = nullptr;
    if (scroll_top < count && list_rows > 0U) {
        overlay_count = min_u32(list_rows, count - scroll_top);
        void* raw = nullptr;
        u64 bytes = static_cast(u64, overlay_count) * static_cast(u64, sizeof(TreeRowOverlay));
        TRY(arena_alloc(frame, bytes, 8U, &raw));
        overlays = raw;
        for (u32 index = 0U; index < overlay_count; index += 1U) {
            u32 entry_index = scroll_top + index;
            ArenaMark mark = arena_mark(frame);
            ByteSlice path = slice_empty();
            ExecStatus status = ftree_path(tree, entry_index, frame, &path);
            if (status != STATUS_OK) {
                arena_rewind(frame, mark);
                return status;
            }
            const TreeEntry* entry = ftree_entry(tree, entry_index);
            overlays[index] = tree_row_overlay_for(workspace, path, entry->is_dir);
            arena_rewind(frame, mark);
        }
    }
    TreeViewModel model = {
        .tree = tree,
        .overlays = overlays,
        .overlay_count = overlay_count,
        .list_rows = list_rows,
        .x = 0U,
        .y = workspace->top_rows,
        .width = workspace->tree_cols,
        .height = height,
        .theme = workspace->theme,
        .focused = workspace->tree.focused,
        .show_chrome = height >= TREE_MIN_ROWS,
        .nerd_icons = workspace->options.ui.icons,
        .width_mode = workspace->options.layout.width_mode,
    };
    return tree_view_render(&model, grid);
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
    assert(cell_grid_rows(grid) == workspace->rows && cell_grid_cols(grid) == workspace->cols);

    *out_cursor = (RenderCursor){ 0 };
    cell_grid_clear(grid);
    hit_map_clear(workspace->mouse.hits);
    if (workspace->rows == 0U || workspace->cols == 0U) {
        return STATUS_OK;
    }
    TRY(render_tabline_view(workspace, grid, frame));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        TRY(render_view(workspace, id, grid, frame, out_cursor));
    }
    TRY(render_borders(workspace, grid));
    TRY(render_tree_sidebar(workspace, grid, frame));

    if (workspace->tree.focused && workspace->mode != MODE_COMMAND) {
        out_cursor->visible = false;
    }
    if (workspace->mode == MODE_COMMAND) {
        TRY(render_command_bar(workspace, grid, out_cursor));
        return popup_render_prompt(workspace, grid, workspace->mouse.hits);
    }
    if (workspace->mode == MODE_PICKER) {
        return render_picker_overlay(workspace, grid, out_cursor);
    }
    TRY(popup_render(workspace, grid, *out_cursor, workspace->mouse.hits));
    return popup_render_which_key(workspace, grid, frame);
}
