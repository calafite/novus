/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "picker_preview.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "render_internal.h"
#include "session.h"
#include "syntax/lex.h"
#include "term/grid.h"
#include "ui/theme.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u64 PREVIEW_MAX_BYTES = 65536ULL;
static constexpr u32 PREVIEW_SPAN_CAP = 512U;
static constexpr u32 PREVIEW_PRELEX_MAX = 512U;
static constexpr u32 PREVIEW_TAB_WIDTH = 4U;

struct PickerPreviewCache {
    Allocator allocator;
    ByteBuffer* path;
    ByteBuffer* content;
    StateTable* states;
    TokenSpan spans[PREVIEW_SPAN_CAP];
    u32 buf_id;
    u32 buf_gen;
    u64 buf_rev;
    u64 buf_bytes;
    FileStat disk_stat;
    bool has_disk_stat;
    bool buf_dirty;
    bool is_binary;
    bool unreadable;
    bool valid;
    LexerKind lang;
};

typedef struct {
    ByteSlice path;
    const Buffer* open_buf;
    u32 buf_id;
    u32 target_line;
} PreviewTarget;

typedef struct {
    u64 start;
    u64 end;
} LineSpan;

typedef struct {
    u16 row;
    u16 x;
    u16 w;
    u16 gutter_w;
    u32 line_no;
    bool is_target;
    CellStyle bg_style;
    CellStyle gutter_style;
    CellColor base_fg;
    WidthMode width_mode;
} PreviewRowCtx;

/**
 * release all cached preview buffers and syntax state tables.
 *
 * safely ignores a null cache pointer.
 *
 * @param cache preview cache handle to destroy, or null for a no-op.
 */
void picker_preview_destroy(PickerPreviewCache* cache) {
    if (cache == nullptr) {
        return;
    }
    Allocator allocator = cache->allocator;
    syntax_state_table_destroy(cache->states);
    byte_buffer_destroy(cache->content);
    byte_buffer_destroy(cache->path);
    allocator_delete(allocator, PickerPreviewCache, cache);
}

/**
 * invalidate cached preview content so the next draw reloads from buffer or disk.
 *
 * safely ignores a null cache pointer.
 *
 * @param cache preview cache handle to clear, or null for a no-op.
 */
void picker_preview_clear(PickerPreviewCache* cache) {
    if (cache == nullptr) {
        return;
    }
    byte_buffer_clear(cache->path);
    byte_buffer_clear(cache->content);
    syntax_state_table_reset(cache->states);
    cache->buf_id = 0U;
    cache->buf_gen = 0U;
    cache->buf_rev = 0U;
    cache->buf_bytes = 0U;
    cache->disk_stat = (FileStat){ 0 };
    cache->has_disk_stat = false;
    cache->buf_dirty = false;
    cache->is_binary = false;
    cache->unreadable = false;
    cache->valid = false;
    cache->lang = LEXER_PLAIN;
}

/**
 * lazily allocate the picker preview cache on workspace->picker.
 *
 * @param picker active picker state owning the cache slot, must not be null.
 * @param out_cache non-null output receiving the live cache pointer.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus ensure_cache(PickerState* picker, PickerPreviewCache** out_cache) {
    if (picker->preview != nullptr) {
        *out_cache = picker->preview;
        return STATUS_OK;
    }
    PickerPreviewCache* cache = nullptr;
    TRY(allocator_new(picker->allocator, PickerPreviewCache, &cache));
    cache->allocator = picker->allocator;
    ExecStatus status = byte_buffer_create(picker->allocator, 0U, &cache->path);
    if (status == STATUS_OK) {
        status = byte_buffer_create(picker->allocator, 0U, &cache->content);
    }
    if (status == STATUS_OK) {
        status = syntax_state_table_create(picker->allocator, &cache->states);
    }
    if (status != STATUS_OK) {
        picker_preview_destroy(cache);
        return status;
    }
    picker->preview = cache;
    *out_cache = cache;
    return STATUS_OK;
}

/**
 * locate an open workspace buffer whose file path or real path matches path.
 *
 * @param workspace active workspace to search, must not be null.
 * @param path target path slice to match.
 * @param out_id non-null output receiving the matched raw buffer id, or zero.
 * @return matched buffer pointer, or null when not currently open.
 */
[[nodiscard]] static const Buffer* find_open_by_path(
    const Workspace* workspace,
    ByteSlice path,
    u32* out_id
) {
    *out_id = 0U;
    if (path.len == 0U) {
        return nullptr;
    }
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        if (slice_eq(buffer_file_path(slot->buf), path)) {
            *out_id = id.raw;
            return slot->buf;
        }
        if (slice_eq(byte_buffer_slice(slot->real_path), path)) {
            *out_id = id.raw;
            return slot->buf;
        }
    }
    return nullptr;
}

/**
 * resolve the currently selected picker item into a preview target path and optional open buffer.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param out_target non-null output receiving the resolved target.
 * @return true when a selected item has a previewable file path.
 */
[[nodiscard]] static bool resolve_target(const Workspace* workspace, PreviewTarget* out_target) {
    *out_target = (PreviewTarget){ 0 };
    const PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        return false;
    }
    u32 idx = min_u32(picker->selected, count - 1U);
    const PickerMatch* match = picker_match_at(picker, idx);
    const PickerItem* item = picker_item_at(picker, match->item_idx);
    if (picker->kind == PICKER_KEYHELP || picker->kind == PICKER_ACTIONS) {
        return false;
    }
    if (picker->kind == PICKER_GRAMMARS) {
        return false;
    }
    ByteSlice path = picker_item_path(picker, item);
    if (item->buffer_id != 0U && session_buffer_live(workspace->session, item->buffer_id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, (BufferId){ .raw = item->buffer_id });
        ByteSlice buf_path = buffer_file_path(slot->buf);
        if (buf_path.len > 0U) {
            out_target->path = buf_path;
            out_target->open_buf = slot->buf;
            out_target->buf_id = item->buffer_id;
            out_target->target_line = item->line;
            return true;
        }
    }
    if (path.len == 0U) {
        return false;
    }
    out_target->path = path;
    out_target->open_buf = find_open_by_path(workspace, path, &out_target->buf_id);
    out_target->target_line = item->line;
    return true;
}

/**
 * report whether the currently selected picker item resolves to a previewable file path.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @return true when a selected item has a file path or references a buffer with a path.
 */
[[nodiscard]] bool picker_preview_has_target(const Workspace* workspace) {
    assert(workspace != nullptr);
    PreviewTarget target = { 0 };
    return resolve_target(workspace, &target);
}

/**
 * return true when data contains a NUL byte indicating binary content.
 *
 * @param data byte slice to scan.
 * @return true when a zero byte appears inside data.
 */
[[nodiscard]] static bool has_nul_byte(ByteSlice data) {
    u64 offset = 0U;
    return slice_find_byte(data, 0U, &offset);
}

/**
 * return the first line of content without trailing LF or CR.
 *
 * @param content file byte slice to inspect.
 * @return first line slice.
 */
[[nodiscard]] static ByteSlice first_line_of(ByteSlice content) {
    u64 eol = content.len;
    static_cast(void, slice_find_byte(content, '\n', &eol));
    if (eol > 0U && content.ptr[eol - 1U] == '\r') {
        eol -= 1U;
    }
    return slice_take(content, eol);
}

/**
 * compare two file stat snapshots on modification time and byte size.
 *
 * @param left first stat snapshot.
 * @param right second stat snapshot.
 * @return true when mtime seconds, mtime nanoseconds, and size match.
 */
[[nodiscard]] static bool stat_matches_preview(const FileStat* left, const FileStat* right) {
    return left->mtime_sec == right->mtime_sec && left->mtime_nsec == right->mtime_nsec
           && left->size == right->size;
}

/**
 * report whether the cached preview matches target without requiring a reload.
 *
 * @param cache preview cache to inspect, must not be null.
 * @param target resolved target descriptor, must not be null.
 * @return true when cached bytes remain fresh for target.
 */
[[nodiscard]] static bool cache_matches(
    const PickerPreviewCache* cache,
    const PreviewTarget* target
) {
    if (!cache->valid) {
        return false;
    }
    if (!slice_eq(byte_buffer_slice(cache->path), target->path)) {
        return false;
    }
    if (target->open_buf == nullptr) {
        return cache->buf_id == 0U;
    }
    if (cache->buf_id != target->buf_id) {
        return false;
    }
    if (cache->buf_gen != buffer_open_gen(target->open_buf)) {
        return false;
    }
    if (cache->buf_rev != buffer_edit_rev(target->open_buf)) {
        return false;
    }
    if (cache->buf_bytes != buffer_total_bytes(target->open_buf)) {
        return false;
    }
    return cache->buf_dirty == buffer_is_dirty(target->open_buf);
}

/**
 * report whether a cached closed-file preview still matches disk metadata.
 *
 * @param cache preview cache holding prior disk stat metadata.
 * @param frame per-frame scratch arena for stat calls.
 * @param path target filesystem path.
 * @param out_fresh output set true when cached state remains valid.
 * @return success on completion, or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus disk_cache_fresh(
    const PickerPreviewCache* cache,
    Arena* frame,
    ByteSlice path,
    bool* out_fresh
) {
    *out_fresh = false;
    FileStat cur_stat = { 0 };
    ExecStatus stat_st = fs_stat_path(frame, path, &cur_stat);
    if (stat_st == STATUS_ERR_OOM) {
        return stat_st;
    }
    if (stat_st == STATUS_OK) {
        if (cache->has_disk_stat) {
            *out_fresh = stat_matches_preview(&cache->disk_stat, &cur_stat);
        }
        return STATUS_OK;
    }
    if (!cache->has_disk_stat && cache->unreadable) {
        *out_fresh = true;
    }
    return STATUS_OK;
}

/**
 * populate cache from either an open buffer or up to PREVIEW_MAX_BYTES from disk.
 *
 * @param cache preview cache to populate, must not be null.
 * @param frame per-frame scratch arena for filesystem path conversion, must not be null.
 * @param target resolved target file or buffer, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus load_preview(
    PickerPreviewCache* cache,
    Arena* frame,
    const PreviewTarget* target
) {
    if (cache_matches(cache, target)) {
        if (target->open_buf != nullptr) {
            return STATUS_OK;
        }
        bool fresh = false;
        TRY(disk_cache_fresh(cache, frame, target->path, &fresh));
        if (fresh) {
            return STATUS_OK;
        }
    }
    picker_preview_clear(cache);
    TRY(byte_buffer_append(cache->path, target->path));
    if (target->open_buf != nullptr) {
        u64 total = buffer_total_bytes(target->open_buf);
        u64 want = min_u64(total, PREVIEW_MAX_BYTES);
        TRY(byte_buffer_resize(cache->content, want));
        if (want > 0U) {
            ExecStatus read_st =
                buffer_read(target->open_buf, 0U, want, byte_buffer_mutable_data(cache->content));
            if (read_st != STATUS_OK) {
                cache->unreadable = true;
            }
        }
        cache->buf_id = target->buf_id;
        cache->buf_gen = buffer_open_gen(target->open_buf);
        cache->buf_rev = buffer_edit_rev(target->open_buf);
        cache->buf_bytes = total;
        cache->buf_dirty = buffer_is_dirty(target->open_buf);
    } else {
        FileStat loaded_stat = { 0 };
        ExecStatus stat_st = fs_stat_path(frame, target->path, &loaded_stat);
        if (stat_st == STATUS_ERR_OOM) {
            return stat_st;
        }
        ExecStatus read_st = fs_read_prefix(frame, target->path, PREVIEW_MAX_BYTES, cache->content);
        if (read_st == STATUS_ERR_OOM) {
            return read_st;
        }
        if (read_st != STATUS_OK) {
            cache->unreadable = true;
        } else if (stat_st == STATUS_OK) {
            cache->disk_stat = loaded_stat;
            cache->has_disk_stat = true;
        }
    }
    if (!cache->unreadable) {
        ByteSlice data = byte_buffer_slice(cache->content);
        cache->is_binary = has_nul_byte(data);
        if (!cache->is_binary) {
            cache->lang = lexer_detect(target->path, first_line_of(data));
        }
    }
    cache->valid = true;
    return STATUS_OK;
}

/**
 * compute a 1-based target line from either explicit item line or byte offset pos.
 *
 * @param picker active picker state, must not be null.
 * @param content preview file bytes.
 * @return 1-based target line, or zero when no line target applies.
 */
[[nodiscard]] static u32 resolve_target_line(const PickerState* picker, ByteSlice content) {
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        return 0U;
    }
    u32 idx = min_u32(picker->selected, count - 1U);
    const PickerItem* item = picker_item_at(picker, picker_match_at(picker, idx)->item_idx);
    if (item->line > 0U) {
        return item->line;
    }
    if (item->pos == 0U) {
        return 0U;
    }
    u64 limit = min_u64(item->pos, content.len);
    u32 line = 1U;
    for (u64 index = 0U; index < limit; index += 1U) {
        if (content.ptr[index] == '\n') {
            line += 1U;
        }
    }
    return line;
}

/**
 * format an unsigned 32-bit decimal integer into out and return the digit count.
 *
 * @param value integer to format.
 * @param out destination buffer with room for at least 16 bytes.
 * @return number of ASCII digit bytes written.
 */
[[nodiscard]] static u32 fmt_u32(u32 value, u8* out) {
    u8 rev[16];
    u32 count = 0U;
    do {
        rev[count] = narrow_u8('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    for (u32 index = 0U; index < count; index += 1U) {
        out[index] = rev[count - 1U - index];
    }
    return count;
}

/**
 * compute the byte offset of the first grapheme cluster whose tail fits within path_budget.
 *
 * @param path target path slice.
 * @param path_budget maximum display width in terminal cells.
 * @param width_mode active terminal display width mode.
 * @return byte offset into path aligned to a grapheme cluster boundary.
 */
[[nodiscard]] static u64 path_tail_start(ByteSlice path, u32 path_budget, WidthMode width_mode) {
    u64 total_width = 0U;
    u64 offset = 0U;
    while (offset < path.len) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        total_width += render_cluster_width(path, offset, width_mode, &next, &cluster);
        offset = next;
    }
    u64 start = 0U;
    u64 rem_width = total_width;
    while (start < path.len && rem_width > path_budget) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = render_cluster_width(path, start, width_mode, &next, &cluster);
        rem_width -= width;
        start = next;
    }
    return start;
}

/**
 * draw the preview header line with a truncated path and optional target line number.
 *
 * @param workspace active workspace supplying theme and width mode.
 * @param grid destination cell grid.
 * @param rect interior preview pane rectangle.
 * @param path target path slice.
 * @param target_line 1-based line number, or zero to omit.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_header(
    const Workspace* workspace,
    CellGrid* grid,
    PickerPreviewRect rect,
    ByteSlice path,
    u32 target_line
) {
    const Theme* theme = workspace->theme;
    WidthMode width_mode = workspace->options.layout.width_mode;
    CellColor fg = theme_role_color(theme, THEME_ROLE_PICKER_SEL_FG);
    CellColor bg = theme_role_color(theme, THEME_ROLE_PICKER_BG);
    if (color_is_default(fg)) {
        fg = theme_role_color(theme, THEME_ROLE_PICKER_FG);
    }
    CellStyle style = { .foreground = fg, .background = bg, .attrs = CELL_ATTR_BOLD };
    TRY(render_fill_spaces(grid, rect.y, rect.x, rect.w, style));

    u8 suffix[20];
    u32 suffix_len = 0U;
    if (target_line > 0U) {
        suffix[0] = ':';
        suffix_len = 1U + fmt_u32(target_line, suffix + 1U);
    }
    u32 avail = rect.w;
    if (avail > 1U) {
        avail -= 1U;
    }
    u32 path_budget = 0U;
    if (suffix_len < avail) {
        path_budget = avail - suffix_len;
    }
    u64 offset = path_tail_start(path, path_budget, width_mode);
    u16 col = rect.x;
    u32 end_col = static_cast(u32, rect.x) + rect.w;
    while (offset < path.len && col < end_col) {
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = render_cluster_width(path, offset, width_mode, &next, &cluster);
        if (width == 0U) {
            offset = next;
            continue;
        }
        if (static_cast(u32, col) + width > end_col) {
            break;
        }
        CellPutSpec put = {
            .row = rect.y,
            .column = col,
            .cluster = cluster,
            .width = narrow_u8(width),
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        col = narrow_u16(static_cast(u32, col) + width);
        offset = next;
    }
    for (u32 index = 0U; index < suffix_len && col < end_col; index += 1U) {
        CellPutSpec put = {
            .row = rect.y,
            .column = col,
            .cluster = slice_from_parts(&suffix[index], 1U),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        col = narrow_u16(static_cast(u32, col) + 1U);
    }
    return STATUS_OK;
}

/**
 * draw a centered or left-aligned placeholder message inside the preview content area.
 *
 * @param grid destination cell grid.
 * @param rect interior preview pane rectangle.
 * @param message placeholder text to display.
 * @param style cell style applied to placeholder cells.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_placeholder(
    CellGrid* grid,
    PickerPreviewRect rect,
    ByteSlice message,
    CellStyle style
) {
    for (u16 row_off = 1U; row_off < rect.h; row_off += 1U) {
        TRY(render_fill_spaces(
            grid, narrow_u16(static_cast(u32, rect.y) + row_off), rect.x, rect.w, style
        ));
    }
    if (rect.h < 2U) {
        return STATUS_OK;
    }
    u16 row = narrow_u16(rect.y + 1U);
    u64 limit = min_u64(message.len, rect.w);
    for (u64 index = 0U; index < limit; index += 1U) {
        CellPutSpec put = {
            .row = row,
            .column = narrow_u16(rect.x + index),
            .cluster = slice_sub(message, index, index + 1U),
            .width = 1U,
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
    }
    return STATUS_OK;
}

/**
 * count total logical lines in content separated by LF bytes.
 *
 * @param content file content bytes.
 * @return number of lines, always at least one when content is non-empty.
 */
[[nodiscard]] static u32 count_lines(ByteSlice content) {
    if (content.len == 0U) {
        return 0U;
    }
    u32 lines = 1U;
    for (u64 index = 0U; index < content.len; index += 1U) {
        if (content.ptr[index] == '\n') {
            lines += 1U;
        }
    }
    return lines;
}

/**
 * return the byte span of the next line starting at cursor and advance cursor past LF.
 *
 * @param content file content bytes.
 * @param cursor in-out byte offset into content, must not be null.
 * @return byte span excluding trailing LF and CR.
 */
[[nodiscard]] static LineSpan next_line_span(ByteSlice content, u64* cursor) {
    u64 start = *cursor;
    u64 eol = start;
    while (eol < content.len && content.ptr[eol] != '\n') {
        eol += 1U;
    }
    *cursor = eol;
    if (eol < content.len) {
        *cursor = eol + 1U;
    }
    u64 end = eol;
    if (end > start && content.ptr[end - 1U] == '\r') {
        end -= 1U;
    }
    return (LineSpan){ .start = start, .end = end };
}

/**
 * return the foreground color for byte_off according to lexed token spans.
 *
 * @param spans sorted non-overlapping token spans.
 * @param span_count number of valid spans.
 * @param byte_off line-relative byte offset.
 * @param theme active color theme.
 * @param fallback default foreground color when token is plain.
 * @return resolved foreground color.
 */
[[nodiscard]] static CellColor color_for_offset(
    const TokenSpan* spans,
    u32 span_count,
    u32 byte_off,
    const Theme* theme,
    CellColor fallback
) {
    for (u32 index = 0U; index < span_count; index += 1U) {
        if (byte_off < spans[index].start) {
            return fallback;
        }
        if (byte_off < spans[index].end) {
            CellColor tok = theme_token_color(theme, spans[index].kind);
            if (!color_is_default(tok)) {
                return tok;
            }
            return fallback;
        }
    }
    return fallback;
}

/**
 * draw the line number gutter column for one preview content row.
 *
 * @param grid destination cell grid.
 * @param row_ctx row geometry, line number, and styles.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_preview_gutter(CellGrid* grid, const PreviewRowCtx* row_ctx) {
    u8 digits[16];
    u32 len = fmt_u32(row_ctx->line_no, digits);
    u32 num_cols = 0U;
    if (row_ctx->gutter_w > 1U) {
        num_cols = row_ctx->gutter_w - 1U;
    }
    u32 pad = 0U;
    if (num_cols > len) {
        pad = num_cols - len;
    }
    for (u32 index = 0U; index < len && pad + index < num_cols; index += 1U) {
        CellPutSpec put = {
            .row = row_ctx->row,
            .column = narrow_u16(row_ctx->x + pad + index),
            .cluster = slice_from_parts(&digits[index], 1U),
            .width = 1U,
            .style = row_ctx->gutter_style,
        };
        TRY(cell_grid_put(grid, put));
    }
    return STATUS_OK;
}

/**
 * draw one syntax-highlighted preview code line after its gutter column.
 *
 * @param grid destination cell grid.
 * @param row_ctx row geometry, colors, and width mode.
 * @param line line text without trailing LF or CR.
 * @param lex lexed spans covering line.
 * @param theme active color theme.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_preview_text(
    CellGrid* grid,
    const PreviewRowCtx* row_ctx,
    ByteSlice line,
    const LexOut* lex,
    const Theme* theme
) {
    u16 text_x = narrow_u16(static_cast(u32, row_ctx->x) + row_ctx->gutter_w);
    u16 text_w = 0U;
    if (row_ctx->w > row_ctx->gutter_w) {
        text_w = narrow_u16(static_cast(u32, row_ctx->w) - row_ctx->gutter_w);
    }
    u32 col = 0U;
    u64 offset = 0U;
    while (offset < line.len && col < text_w) {
        if (line.ptr[offset] == '\t') {
            u32 advance = PREVIEW_TAB_WIDTH - (col % PREVIEW_TAB_WIDTH);
            col += advance;
            offset += 1U;
            continue;
        }
        u64 next = 0U;
        ByteSlice cluster = slice_empty();
        u32 width = render_cluster_width(line, offset, row_ctx->width_mode, &next, &cluster);
        if (width == 0U) {
            offset = next;
            continue;
        }
        if (col + width > text_w) {
            break;
        }
        CellColor fg =
            color_for_offset(lex->spans, lex->count, narrow_u32(offset), theme, row_ctx->base_fg);
        CellStyle style = {
            .foreground = fg,
            .background = row_ctx->bg_style.background,
            .attrs = 0U,
        };
        CellPutSpec put = {
            .row = row_ctx->row,
            .column = narrow_u16(text_x + col),
            .cluster = cluster,
            .width = narrow_u8(width),
            .style = style,
        };
        TRY(cell_grid_put(grid, put));
        col += width;
        offset = next;
    }
    return STATUS_OK;
}

/**
 * advance lexer state across lines before start_line within a bounded pre-lex window.
 *
 * @param cache preview cache owning lexer language and state table.
 * @param content full preview byte slice.
 * @param start_line zero-based first visible line.
 * @param cursor in-out byte offset aligned to start_line on return.
 * @return resulting LineState entering start_line.
 */
[[nodiscard]] static LineState prelex_to_line(
    PickerPreviewCache* cache,
    ByteSlice content,
    u32 start_line,
    u64* cursor
) {
    syntax_state_table_reset(cache->states);
    LineState state = LINE_STATE_DEFAULT;
    u32 prelex_from = 0U;
    if (start_line > PREVIEW_PRELEX_MAX) {
        prelex_from = start_line - PREVIEW_PRELEX_MAX;
    }
    for (u32 line_idx = 0U; line_idx < start_line; line_idx += 1U) {
        LineSpan span = next_line_span(content, cursor);
        if (cache->lang == LEXER_PLAIN || line_idx < prelex_from) {
            continue;
        }
        ByteSlice line =
            slice_sub(content, span.start, min_u64(span.end, span.start + LEX_LINE_MAX));
        LexOut out = { .spans = cache->spans, .cap = PREVIEW_SPAN_CAP };
        ExecStatus st = lex_line(cache->lang, cache->states, state, line, &out);
        if (st == STATUS_OK) {
            state = out.state;
        }
    }
    return state;
}

/**
 * compute the first visible zero-based line centered around target_line when present.
 *
 * @param total_lines total lines in the preview content.
 * @param content_rows visible content row capacity.
 * @param target_line 1-based target line number, or zero.
 * @return zero-based starting line index.
 */
[[nodiscard]] static u32 compute_start_line(u32 total_lines, u32 content_rows, u32 target_line) {
    u32 start_line = 0U;
    if (target_line > 0U && content_rows > 0U) {
        u32 target_idx = target_line - 1U;
        if (target_idx >= content_rows / 2U) {
            start_line = target_idx - (content_rows / 2U);
        }
    }
    if (total_lines > content_rows && start_line + content_rows > total_lines) {
        start_line = total_lines - content_rows;
    }
    return start_line;
}

typedef struct {
    CellColor bg;
    CellColor cur_bg;
    CellColor base_fg;
    CellColor gutter_fg;
    CellColor gutter_act;
} PreviewPalette;

/**
 * resolve theme role colors used when rendering preview pane rows.
 *
 * @param theme active color theme.
 * @return populated preview palette with fallback defaults applied.
 */
[[nodiscard]] static PreviewPalette resolve_palette(const Theme* theme) {
    CellColor cur_bg = theme_role_color(theme, THEME_ROLE_CURSORLINE_BG);
    if (color_is_default(cur_bg)) {
        cur_bg = theme_role_color(theme, THEME_ROLE_PICKER_SEL_BG);
    }
    CellColor base_fg = theme_role_color(theme, THEME_ROLE_PICKER_FG);
    CellColor gutter_act = theme_role_color(theme, THEME_ROLE_GUTTER_ACTIVE_FG);
    if (color_is_default(gutter_act)) {
        gutter_act = base_fg;
    }
    return (PreviewPalette){
        .bg = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .cur_bg = cur_bg,
        .base_fg = base_fg,
        .gutter_fg = theme_role_color(theme, THEME_ROLE_GUTTER_FG),
        .gutter_act = gutter_act,
    };
}

/**
 * render the visible window of preview lines with line numbers and syntax colors.
 *
 * @param workspace active workspace supplying theme and width mode.
 * @param cache populated preview cache.
 * @param grid destination cell grid.
 * @param rect interior preview pane rectangle.
 * @param target_line 1-based line to center and highlight, or zero.
 * @return success on completion, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_content(
    const Workspace* workspace,
    PickerPreviewCache* cache,
    CellGrid* grid,
    PickerPreviewRect rect,
    u32 target_line
) {
    const Theme* theme = workspace->theme;
    ByteSlice content = byte_buffer_slice(cache->content);
    u32 total_lines = count_lines(content);
    u32 content_rows = 0U;
    if (rect.h > 1U) {
        content_rows = rect.h - 1U;
    }
    u32 start_line = compute_start_line(total_lines, content_rows, target_line);
    u8 digits[16];
    u16 gutter_w = narrow_u16(fmt_u32(max_u32(1U, start_line + content_rows), digits) + 1U);
    if (gutter_w >= rect.w) {
        gutter_w = 0U;
    }
    PreviewPalette pal = resolve_palette(theme);
    u64 cursor = 0U;
    LineState state = prelex_to_line(cache, content, start_line, &cursor);
    for (u32 offset = 0U; offset < content_rows; offset += 1U) {
        u32 line_no = start_line + offset + 1U;
        bool is_target = target_line > 0U && line_no == target_line;
        CellColor row_bg = pal.bg;
        CellColor row_gutter = pal.gutter_fg;
        if (is_target) {
            row_bg = pal.cur_bg;
            row_gutter = pal.gutter_act;
        }
        PreviewRowCtx row_ctx = {
            .row = narrow_u16(rect.y + 1U + offset),
            .x = rect.x,
            .w = rect.w,
            .gutter_w = gutter_w,
            .line_no = line_no,
            .is_target = is_target,
            .bg_style = { .foreground = pal.base_fg, .background = row_bg, .attrs = 0U },
            .gutter_style = { .foreground = row_gutter, .background = row_bg, .attrs = 0U },
            .base_fg = pal.base_fg,
            .width_mode = workspace->options.layout.width_mode,
        };
        TRY(render_fill_spaces(grid, row_ctx.row, rect.x, rect.w, row_ctx.bg_style));
        if (line_no > total_lines) {
            continue;
        }
        LineSpan span = next_line_span(content, &cursor);
        ByteSlice line =
            slice_sub(content, span.start, min_u64(span.end, span.start + LEX_LINE_MAX));
        LexOut out = { .spans = cache->spans, .cap = PREVIEW_SPAN_CAP };
        if (cache->lang != LEXER_PLAIN) {
            ExecStatus st = lex_line(cache->lang, cache->states, state, line, &out);
            if (st == STATUS_OK) {
                state = out.state;
            }
        }
        if (gutter_w > 0U) {
            TRY(draw_preview_gutter(grid, &row_ctx));
        }
        TRY(draw_preview_text(grid, &row_ctx, line, &out, theme));
    }
    return STATUS_OK;
}

/**
 * render the syntax-highlighted preview pane for the selected picker item inside rect.
 *
 * @param workspace active workspace supplying picker state, buffers, and theme.
 * @param grid destination cell grid receiving preview cells.
 * @param frame per-frame scratch arena used for temporary filesystem probes.
 * @param rect interior rectangle allocated to the preview pane.
 * @return success on completion, or a grid or allocation error.
 */
[[nodiscard]] ExecStatus picker_preview_draw(
    Workspace* workspace,
    CellGrid* grid,
    Arena* frame,
    PickerPreviewRect rect
) {
    assert(workspace != nullptr);
    assert(grid != nullptr);
    assert(frame != nullptr);
    if (rect.w == 0U || rect.h == 0U) {
        return STATUS_OK;
    }
    PreviewTarget target = { 0 };
    if (!resolve_target(workspace, &target)) {
        return STATUS_OK;
    }
    PickerPreviewCache* cache = nullptr;
    TRY(ensure_cache(&workspace->picker, &cache));
    TRY(load_preview(cache, frame, &target));

    const Theme* theme = workspace->theme;
    CellStyle msg_style = {
        .foreground = theme_role_color(theme, THEME_ROLE_GUTTER_FG),
        .background = theme_role_color(theme, THEME_ROLE_PICKER_BG),
        .attrs = 0U,
    };
    u32 target_line = target.target_line;
    if (!cache->unreadable && !cache->is_binary) {
        target_line = resolve_target_line(&workspace->picker, byte_buffer_slice(cache->content));
    }
    TRY(draw_header(workspace, grid, rect, target.path, target_line));
    if (cache->unreadable) {
        return draw_placeholder(grid, rect, SLICE_LIT("(unreadable)"), msg_style);
    }
    if (cache->is_binary) {
        return draw_placeholder(grid, rect, SLICE_LIT("(binary file)"), msg_style);
    }
    if (byte_buffer_length(cache->content) == 0U) {
        return draw_placeholder(grid, rect, SLICE_LIT("(empty)"), msg_style);
    }
    return draw_content(workspace, cache, grid, rect, target_line);
}
