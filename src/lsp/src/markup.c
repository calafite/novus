/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-28
 */
#include "lsp/markup.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "text/grapheme.h"
#include "text/width.h"

#include <assert.h>

static constexpr u64 INPUT_BYTES_MAX = 1U << 20;
static constexpr u64 LINE_BYTES_MAX = 1U << 14;
static constexpr u32 CODE_TAB_COLUMNS = 4;
static constexpr u32 LIST_INDENT_MAX = 8;
static constexpr u32 PREFIX_BYTES_MAX = 32;
static constexpr u32 HEADING_LEVEL_MAX = 6;
static constexpr u32 FENCE_MIN = 3;
static constexpr u64 FENCE_INDENT_MAX = 3;
static constexpr u32 STAR_RUN_MAX = 3;
static constexpr u64 LANG_NAME_MAX = 16;

typedef struct {
    Arena* arena;
    StateTable* states;
    MarkupOptions options;
    MarkupLine* lines;
    u32 count;
    u64 bytes;
    bool full;
    bool pending_blank;
    u8* text;
    u8* styles;
    u64 run_len;
} Render;

typedef struct {
    ByteSlice first;
    ByteSlice rest;
    u32 cols;
} Prefix;

typedef struct {
    bool bold;
    bool italic;
} InlineState;

typedef struct {
    u8 mark;
    u32 len;
    bool open;
    LexerKind kind;
    LineState state;
} Fence;

typedef struct {
    u8 base;
    u64 offset;
    InlineState* state;
} InlineCursor;

/**
 * return true for a space or horizontal tab byte.
 */
static bool is_space(u8 byte) {
    return byte == ' ' || byte == '\t';
}

/**
 * return true when text contains only spaces and tabs, including when empty.
 */
static bool only_space(ByteSlice text) {
    for (u64 index = 0; index < text.len; index += 1U) {
        if (!is_space(text.ptr[index])) {
            return false;
        }
    }
    return true;
}

/**
 * return true for ASCII punctuation bytes eligible for backslash escaping.
 */
static bool is_punct(u8 byte) {
    if (byte >= '!' && byte <= '/') {
        return true;
    }
    if (byte >= ':' && byte <= '@') {
        return true;
    }
    if (byte >= '[' && byte <= '`') {
        return true;
    }
    return byte >= '{' && byte <= '~';
}

/**
 * store one display line in the render arena with prefix prepended using style zero.
 */
[[nodiscard]] static ExecStatus emit_line(Render* render, ByteSlice prefix, ByteSlice segment) {
    u64 total = prefix.len + segment.len;
    if (render->count >= render->options.max_lines) {
        render->full = true;
        return STATUS_OK;
    }
    if (render->bytes + total > render->options.max_bytes) {
        render->full = true;
        return STATUS_OK;
    }
    MarkupLine* line = &render->lines[render->count];
    *line = (MarkupLine){ .text = slice_empty(), .styles = slice_empty() };
    if (total > 0) {
        void* memory = nullptr;
        ExecStatus status = arena_alloc(render->arena, total * 2U, 1, &memory);
        if (status != STATUS_OK) {
            return status;
        }
        u8* out_text = memory;
        u8* out_styles = out_text + total;
        for (u64 index = 0; index < prefix.len; index += 1U) {
            out_text[index] = prefix.ptr[index];
            out_styles[index] = 0;
        }
        u64 offset = static_cast(u64, segment.ptr - render->text);
        for (u64 index = 0; index < segment.len; index += 1U) {
            out_text[prefix.len + index] = render->text[offset + index];
            out_styles[prefix.len + index] = render->styles[offset + index];
        }
        line->text = slice_from_parts(out_text, total);
        line->styles = slice_from_parts(out_styles, total);
    }
    render->count += 1U;
    render->bytes += total;
    return STATUS_OK;
}

/**
 * emit a deferred blank line once non-blank content follows it.
 */
[[nodiscard]] static ExecStatus flush_blank(Render* render) {
    if (!render->pending_blank) {
        return STATUS_OK;
    }
    render->pending_blank = false;
    if (render->count == 0) {
        return STATUS_OK;
    }
    return emit_line(render, slice_empty(), slice_from_parts(render->text, 0));
}

/**
 * append one byte and its style to the scratch run buffer.
 */
static void put_byte(Render* render, u8 byte, u8 style) {
    render->text[render->run_len] = byte;
    render->styles[render->run_len] = style;
    render->run_len += 1U;
}

/**
 * measure how many bytes fit on one wrapped line starting at start.
 */
static u64 measure_wrap(const Render* render, u64 start, u32 avail, bool soft, u64* last_space) {
    ByteSlice all = slice_from_parts(render->text, render->run_len);
    u64 index = start;
    u32 columns = 0;
    *last_space = render->run_len;
    while (index < render->run_len) {
        u64 stop = grapheme_next_break(all, index);
        if (stop <= index || stop > render->run_len) {
            stop = index + 1U;
        }
        u32 width = grapheme_width(slice_sub(all, index, stop), WIDTH_MODE_UNICODE);
        if (index > start && columns + width > avail) {
            break;
        }
        if (soft && render->text[index] == ' ') {
            if (index > start) {
                *last_space = index;
            }
        }
        index = stop;
        columns += width;
    }
    return index;
}

/**
 * wrap the scratch run into display lines honoring prefix widths and break mode.
 */
[[nodiscard]] static ExecStatus wrap_run(Render* render, const Prefix* prefix, bool soft) {
    u32 avail = 1U;
    if (render->options.width > prefix->cols) {
        avail = render->options.width - prefix->cols;
    }
    u64 length = render->run_len;
    u64 offset = 0;
    bool first = true;
    ExecStatus status = STATUS_OK;
    bool more = true;
    while (status == STATUS_OK && more) {
        u64 last_space = length;
        u64 index = measure_wrap(render, offset, avail, soft, &last_space);
        u64 end = index;
        u64 next = index;
        if (index < length && soft) {
            if (render->text[index] == ' ') {
                next = index + 1U;
            } else if (last_space < length) {
                end = last_space;
                next = last_space + 1U;
            }
        }
        u64 seg_end = end;
        while (soft && seg_end > offset) {
            if (render->text[seg_end - 1U] != ' ') {
                break;
            }
            seg_end -= 1U;
        }
        ByteSlice lead = prefix->rest;
        if (first) {
            lead = prefix->first;
        }
        ByteSlice segment = slice_from_parts(render->text + offset, seg_end - offset);
        status = emit_line(render, lead, segment);
        first = false;
        offset = next;
        while (soft && offset < length) {
            if (render->text[offset] != ' ') {
                break;
            }
            offset += 1U;
        }
        if (render->full || offset >= length) {
            more = false;
        }
    }
    return status;
}

/**
 * return true when an unescaped run of exactly run asterisks occurs at or after from.
 */
static bool has_closer(ByteSlice line, u64 from, u32 run) {
    u64 index = from;
    while (index < line.len) {
        if (line.ptr[index] == '\\') {
            index += 2U;
        } else if (line.ptr[index] == '*') {
            u64 stop = index;
            while (stop < line.len && line.ptr[stop] == '*') {
                stop += 1U;
            }
            if (stop - index == run) {
                return true;
            }
            index = stop;
        } else {
            index += 1U;
        }
    }
    return false;
}

/**
 * combine base style bits with active bold and italic flags.
 */
static u8 inline_style(const InlineState* state, u8 base) {
    u8 style = base;
    if (state->bold) {
        style |= MARKUP_BOLD;
    }
    if (state->italic) {
        style |= MARKUP_ITALIC;
    }
    return style;
}

/**
 * handle an emphasis star run at cursor and return bytes consumed.
 */
static u64 inline_stars(Render* render, ByteSlice line, InlineCursor cursor) {
    u64 end = cursor.offset;
    while (end < line.len && line.ptr[end] == '*') {
        end += 1U;
    }
    u64 run = end - cursor.offset;
    bool star_run = run >= 1U && run <= STAR_RUN_MAX;
    bool opens = false;
    if (star_run && end < line.len) {
        if (!is_space(line.ptr[end])) {
            opens = has_closer(line, end, narrow_u32(run));
        }
    }
    bool want_bold = run >= 2U;
    bool want_italic = run == 1U || run == STAR_RUN_MAX;
    bool can_close_bold = !want_bold || cursor.state->bold;
    bool can_close_italic = !want_italic || cursor.state->italic;
    bool can_close = star_run && can_close_bold;
    bool closes = can_close && can_close_italic;
    bool already_bold = want_bold && cursor.state->bold;
    bool already_italic = want_italic && cursor.state->italic;
    bool blocked = already_bold || already_italic;
    if (closes) {
        cursor.state->bold = cursor.state->bold && !want_bold;
        cursor.state->italic = cursor.state->italic && !want_italic;
    } else if (opens && !blocked) {
        cursor.state->bold = cursor.state->bold || want_bold;
        cursor.state->italic = cursor.state->italic || want_italic;
    } else {
        for (u64 index = 0; index < run; index += 1U) {
            put_byte(render, '*', inline_style(cursor.state, cursor.base));
        }
    }
    return run;
}

/**
 * emit an inline code span payload between from and to with optional space trimming.
 */
static void emit_code_span(Render* render, ByteSlice line, u64 from, u64 to, u8 style) {
    if (to - from >= 2U && line.ptr[from] == ' ') {
        if (line.ptr[to - 1U] == ' ') {
            from += 1U;
            to -= 1U;
        }
    }
    for (u64 index = from; index < to; index += 1U) {
        u8 byte = line.ptr[index];
        if (byte == '\t') {
            byte = ' ';
        }
        put_byte(render, byte, style | MARKUP_CODE);
    }
}

/**
 * handle an inline backtick run at cursor and return bytes consumed.
 */
static u64 inline_code(Render* render, ByteSlice line, InlineCursor cursor) {
    u64 run = 0;
    while (cursor.offset + run < line.len && line.ptr[cursor.offset + run] == '`') {
        run += 1U;
    }
    u64 scan = cursor.offset + run;
    while (scan < line.len) {
        u64 stop = scan;
        while (stop < line.len && line.ptr[stop] == '`') {
            stop += 1U;
        }
        if (stop - scan == run) {
            u8 style = inline_style(cursor.state, cursor.base);
            emit_code_span(render, line, cursor.offset + run, scan, style);
            return stop - cursor.offset;
        }
        if (stop > scan) {
            scan = stop;
        } else {
            scan += 1U;
        }
    }
    for (u64 index = 0; index < run; index += 1U) {
        put_byte(render, '`', inline_style(cursor.state, cursor.base));
    }
    return run;
}

/**
 * resolve inline escapes, code spans, and emphasis for one prose line into scratch buffers.
 */
static void inline_run(Render* render, ByteSlice line, u8 base) {
    InlineState state = { 0 };
    u64 index = 0;
    render->run_len = 0;
    while (index < line.len) {
        u8 byte = line.ptr[index];
        InlineCursor cursor = { .base = base, .offset = index, .state = &state };
        if (byte == '\\' && index + 1U < line.len) {
            if (is_punct(line.ptr[index + 1U])) {
                put_byte(render, line.ptr[index + 1U], inline_style(&state, base));
                index += 2U;
                continue;
            }
        }
        if (byte == '`') {
            index += inline_code(render, line, cursor);
        } else if (byte == '*') {
            index += inline_stars(render, line, cursor);
        } else {
            if (byte == '\t') {
                byte = ' ';
            }
            put_byte(render, byte, inline_style(&state, base));
            index += 1U;
        }
    }
}

/**
 * return the opening or closing fence marker run length, or zero if not a fence.
 */
static u32 fence_run(ByteSlice line, u8* mark) {
    if (line.len == 0) {
        return 0;
    }
    if (line.ptr[0] != '`' && line.ptr[0] != '~') {
        return 0;
    }
    u64 count = 0;
    while (count < line.len && line.ptr[count] == line.ptr[0]) {
        count += 1U;
    }
    *mark = line.ptr[0];
    if (count < FENCE_MIN) {
        return 0;
    }
    if (line.ptr[0] == '`') {
        for (u64 index = count; index < line.len; index += 1U) {
            if (line.ptr[index] == '`') {
                return 0;
            }
        }
    }
    return narrow_u32(count);
}

/**
 * cut text to at most max bytes without splitting a multi-byte UTF-8 sequence.
 */
static ByteSlice cut_boundary(ByteSlice text, u64 max) {
    if (text.len <= max) {
        return text;
    }
    u64 keep = max;
    while (keep > 0 && (text.ptr[keep] & 0xC0U) == 0x80U) {
        keep -= 1U;
    }
    return slice_take(text, keep);
}

/**
 * map lexer token spans from source byte offsets onto tab-expanded rendered bytes.
 */
static void apply_code_spans(Render* render, ByteSlice source, const LexOut* output) {
    u32 span = 0;
    u64 rendered = 0;
    for (u64 source_at = 0; source_at < source.len; source_at += 1U) {
        while (span < output->count && source_at >= output->spans[span].end) {
            span += 1U;
        }
        bool styled = span < output->count && source_at >= output->spans[span].start;
        u8 style = MARKUP_CODE;
        if (styled) {
            u32 packed = static_cast(u32, output->spans[span].kind) << MARKUP_TOKEN_SHIFT;
            style |= narrow_u8(MARKUP_TOKEN_PRESENT | packed);
        }
        u32 width = 1U;
        if (source.ptr[source_at] == '\t') {
            width = CODE_TAB_COLUMNS;
        }
        for (u32 column = 0; column < width; column += 1U) {
            render->styles[rendered] = style;
            rendered += 1U;
        }
    }
}

/**
 * render one fenced code line and apply built-in syntax highlighting when available.
 */
[[nodiscard]] static ExecStatus code_line(Render* render, ByteSlice line, Fence* fence) {
    render->run_len = 0;
    for (u64 index = 0; index < line.len; index += 1U) {
        if (line.ptr[index] == '\t') {
            for (u32 column = 0; column < CODE_TAB_COLUMNS; column += 1U) {
                put_byte(render, ' ', MARKUP_CODE);
            }
        } else {
            put_byte(render, line.ptr[index], MARKUP_CODE);
        }
    }
    if (fence->kind != LEXER_PLAIN) {
        ByteSlice source = cut_boundary(line, LEX_LINE_MAX);
        TokenSpan spans[LEX_SPANS_MAX];
        LexOut output = { .spans = spans, .cap = LEX_SPANS_MAX, .state = LINE_STATE_DEFAULT };
        ExecStatus lex_status =
            lex_line(fence->kind, render->states, fence->state, source, &output);
        if (lex_status != STATUS_OK) {
            return lex_status;
        }
        fence->state = output.state;
        apply_code_spans(render, source, &output);
    }
    ExecStatus status = flush_blank(render);
    if (status != STATUS_OK || render->full) {
        return status;
    }
    Prefix none = { .first = slice_empty(), .rest = slice_empty(), .cols = 0 };
    if (render->run_len == 0) {
        return emit_line(render, slice_empty(), slice_from_parts(render->text, 0));
    }
    return wrap_run(render, &none, false);
}

/**
 * return the byte length of a leading ATX heading marker, or zero when absent.
 */
static u64 heading_marker(ByteSlice line) {
    u64 count = 0;
    while (count < line.len && line.ptr[count] == '#') {
        count += 1U;
    }
    if (count == 0 || count > HEADING_LEVEL_MAX) {
        return 0;
    }
    if (count < line.len && line.ptr[count] != ' ') {
        return 0;
    }
    if (count < line.len) {
        return count + 1U;
    }
    return count;
}

/**
 * return the byte length of a leading bullet or ordered list marker, or zero.
 */
static u64 list_marker(ByteSlice line, bool* ordered) {
    *ordered = false;
    if (line.len >= 2U && line.ptr[1] == ' ') {
        u8 first = line.ptr[0];
        if (first == '-' || first == '*') {
            return 2U;
        }
        if (first == '+') {
            return 2U;
        }
    }
    u64 count = 0;
    while (count < line.len && count < 9U) {
        if (line.ptr[count] < '0' || line.ptr[count] > '9') {
            break;
        }
        count += 1U;
    }
    if (count == 0 || count + 1U >= line.len) {
        return 0;
    }
    u8 mark = line.ptr[count];
    if (mark != '.' && mark != ')') {
        return 0;
    }
    if (line.ptr[count + 1U] != ' ') {
        return 0;
    }
    *ordered = true;
    return count + 2U;
}

typedef struct {
    u64 marker;
    bool ordered;
    u32 pad;
    u8* first;
    u8* rest;
} ListSpec;

/**
 * build first-line and continuation prefixes for a bullet or ordered list item.
 */
static void build_list_prefix(ByteSlice line, const ListSpec* spec, Prefix* out) {
    u64 length = 0;
    for (u32 column = 0; column < spec->pad; column += 1U) {
        spec->first[length] = ' ';
        length += 1U;
    }
    u32 lead_cols = spec->pad;
    if (spec->ordered) {
        for (u64 index = 0; index < spec->marker; index += 1U) {
            spec->first[length] = line.ptr[index];
            length += 1U;
        }
        lead_cols += narrow_u32(spec->marker);
    } else {
        spec->first[length] = 0xE2U;
        spec->first[length + 1U] = 0x80U;
        spec->first[length + 2U] = 0xA2U;
        spec->first[length + 3U] = ' ';
        length += 4U;
        lead_cols += 2U;
    }
    for (u32 column = 0; column < lead_cols; column += 1U) {
        spec->rest[column] = ' ';
    }
    out->first = slice_from_parts(spec->first, length);
    out->rest = slice_from_parts(spec->rest, lead_cols);
    out->cols = lead_cols;
}

/**
 * render one prose line, stripping heading markers or formatting list prefixes.
 */
[[nodiscard]] static ExecStatus prose_line(Render* render, ByteSlice line, u32 indent) {
    ExecStatus status = flush_blank(render);
    if (status != STATUS_OK || render->full) {
        return status;
    }
    u8 first[PREFIX_BYTES_MAX];
    u8 rest[PREFIX_BYTES_MAX];
    Prefix prefix = { .first = slice_empty(), .rest = slice_empty(), .cols = 0 };
    u8 base = 0;
    u32 pad = min_u32(indent, LIST_INDENT_MAX);
    u64 heading = heading_marker(line);
    bool ordered = false;
    u64 marker = list_marker(line, &ordered);
    if (heading > 0) {
        base = MARKUP_HEADING;
        line = slice_drop(line, heading);
        while (line.len > 0) {
            u8 tail = line.ptr[line.len - 1U];
            if (tail != '#' && tail != ' ') {
                break;
            }
            line = slice_take(line, line.len - 1U);
        }
    } else if (marker > 0) {
        ListSpec spec = {
            .marker = marker,
            .ordered = ordered,
            .pad = pad,
            .first = first,
            .rest = rest,
        };
        build_list_prefix(line, &spec, &prefix);
        line = slice_drop(line, marker);
    }
    inline_run(render, line, base);
    return wrap_run(render, &prefix, true);
}

/**
 * wrap one line of literal plain text without interpreting markdown syntax.
 */
[[nodiscard]] static ExecStatus literal_line(Render* render, ByteSlice line) {
    u64 start = 0;
    while (start < line.len && is_space(line.ptr[start])) {
        start += 1U;
    }
    if (start == line.len) {
        render->pending_blank = true;
        return STATUS_OK;
    }
    ExecStatus status = flush_blank(render);
    if (status != STATUS_OK || render->full) {
        return status;
    }
    render->run_len = 0;
    for (u64 index = start; index < line.len; index += 1U) {
        u8 byte = line.ptr[index];
        if (byte == '\t') {
            byte = ' ';
        }
        put_byte(render, byte, 0);
    }
    Prefix none = { .first = slice_empty(), .rest = slice_empty(), .cols = 0 };
    return wrap_run(render, &none, true);
}

/**
 * parse the info string after an opening fence and initialize fence state.
 */
static void open_fence(ByteSlice line, u64 info_start, u8 mark, u32 run, Fence* fence) {
    while (info_start < line.len && is_space(line.ptr[info_start])) {
        info_start += 1U;
    }
    while (info_start < line.len) {
        u8 byte = line.ptr[info_start];
        if (byte != '{' && byte != '.') {
            break;
        }
        info_start += 1U;
    }
    u64 info_end = info_start;
    while (info_end < line.len && !is_space(line.ptr[info_end])) {
        u8 byte = line.ptr[info_end];
        if (byte == '}' || byte == ',') {
            break;
        }
        info_end += 1U;
    }
    LexerKind kind = LEXER_PLAIN;
    u64 name_len = info_end - info_start;
    if (name_len > 0 && name_len <= LANG_NAME_MAX) {
        u8 name[LANG_NAME_MAX];
        for (u64 index = 0; index < name_len; index += 1U) {
            u8 byte = line.ptr[info_start + index];
            if (byte >= 'A' && byte <= 'Z') {
                byte = narrow_u8(static_cast(u32, byte) + ('a' - 'A'));
            }
            name[index] = byte;
        }
        static_cast(void, lexer_from_name(slice_from_parts(name, name_len), &kind));
    }
    if (kind == LEXER_MARKDOWN) {
        kind = LEXER_PLAIN;
    }
    *fence = (Fence){
        .mark = mark,
        .len = run,
        .open = true,
        .kind = kind,
        .state = LINE_STATE_DEFAULT,
    };
}

/**
 * return true when a line closes the currently open code fence.
 */
static bool fence_closes(const Fence* fence, u64 indent_cols, u32 run, u8 mark, ByteSlice rest) {
    if (indent_cols > FENCE_INDENT_MAX || run < fence->len) {
        return false;
    }
    if (mark != fence->mark) {
        return false;
    }
    return only_space(rest);
}

/**
 * dispatch one source line to literal, fenced code, fence transition, or prose rendering.
 */
[[nodiscard]] static ExecStatus render_line(Render* render, ByteSlice line, Fence* fence) {
    if (render->options.literal) {
        return literal_line(render, line);
    }
    u64 indent = 0;
    u64 indent_cols = 0;
    while (indent < line.len && is_space(line.ptr[indent])) {
        if (line.ptr[indent] == '\t') {
            indent_cols += CODE_TAB_COLUMNS;
        } else {
            indent_cols += 1U;
        }
        indent += 1U;
    }
    ByteSlice body = slice_drop(line, indent);
    u8 mark = 0;
    u32 run = fence_run(body, &mark);
    if (fence->open) {
        if (fence_closes(fence, indent_cols, run, mark, slice_drop(body, run))) {
            fence->open = false;
            return STATUS_OK;
        }
        return code_line(render, line, fence);
    }
    if (run > 0) {
        open_fence(line, indent + run, mark, run, fence);
        return STATUS_OK;
    }
    if (body.len == 0) {
        render->pending_blank = true;
        return STATUS_OK;
    }
    u64 trimmed = body.len;
    while (trimmed > 0 && is_space(body.ptr[trimmed - 1U])) {
        trimmed -= 1U;
    }
    return prose_line(render, slice_take(body, trimmed), narrow_u32(indent));
}

/**
 * return the byte length of the longest line in text, capped at LINE_BYTES_MAX.
 */
static u64 longest_line(ByteSlice text) {
    u64 best = 0;
    u64 offset = 0;
    while (offset < text.len) {
        u64 eol = text.len - offset;
        static_cast(void, slice_find_byte(slice_drop(text, offset), '\n', &eol));
        if (eol > best) {
            best = eol;
        }
        offset += eol + 1U;
    }
    if (best > LINE_BYTES_MAX) {
        return LINE_BYTES_MAX;
    }
    return best;
}

/**
 * render markdown into bounded, styled, wrapped display lines allocated from arena.
 */
ExecStatus markup_render(
    Allocator allocator,
    Arena* arena,
    ByteSlice markdown,
    MarkupOptions options,
    MarkupDoc* out
) {
    assert(allocator_is_valid(allocator));
    assert(arena != nullptr && out != nullptr);
    assert(options.width >= 1U && options.max_lines >= 1U);
    *out = (MarkupDoc){ 0 };
    bool cut = markdown.len > INPUT_BYTES_MAX;
    markdown = cut_boundary(markdown, INPUT_BYTES_MAX);
    StateTable* states = nullptr;
    ExecStatus status = syntax_state_table_create(allocator, &states);
    if (status != STATUS_OK) {
        return status;
    }
    Render render = { .arena = arena, .states = states, .options = options };
    void* memory = nullptr;
    status =
        arena_alloc(arena, static_cast(u64, options.max_lines) * sizeof(MarkupLine), 8, &memory);
    if (status != STATUS_OK) {
        syntax_state_table_destroy(states);
        return status;
    }
    render.lines = memory;
    u64 scratch = (longest_line(markdown) * CODE_TAB_COLUMNS) + CODE_TAB_COLUMNS;
    status = arena_alloc(arena, scratch * 2U, 1, &memory);
    if (status != STATUS_OK) {
        syntax_state_table_destroy(states);
        return status;
    }
    render.text = memory;
    render.styles = render.text + scratch;
    Fence fence = { 0 };
    u64 offset = 0;
    while (status == STATUS_OK && offset < markdown.len) {
        if (render.full) {
            break;
        }
        u64 eol = markdown.len - offset;
        static_cast(void, slice_find_byte(slice_drop(markdown, offset), '\n', &eol));
        ByteSlice line = slice_sub(markdown, offset, offset + eol);
        offset += eol + 1U;
        if (line.len > 0 && line.ptr[line.len - 1U] == '\r') {
            line = slice_take(line, line.len - 1U);
        }
        cut = cut || line.len > LINE_BYTES_MAX;
        line = cut_boundary(line, LINE_BYTES_MAX);
        status = render_line(&render, line, &fence);
    }
    while (render.count > 0 && render.lines[render.count - 1U].text.len == 0) {
        render.count -= 1U;
    }
    out->lines = render.lines;
    out->count = render.count;
    out->truncated = cut || render.full;
    syntax_state_table_destroy(states);
    return status;
}
