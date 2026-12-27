/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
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
#include <stdint.h>

constexpr uint64_t INPUT_BYTES_MAX = 1U << 20;
constexpr uint64_t LINE_BYTES_MAX = 1U << 14;
constexpr uint32_t CODE_TAB_COLUMNS = 4;
constexpr uint32_t LIST_INDENT_MAX = 8;
constexpr uint32_t PREFIX_BYTES_MAX = 32;
constexpr uint32_t HEADING_LEVEL_MAX = 6;
constexpr uint32_t FENCE_MIN = 3;
constexpr uint64_t FENCE_INDENT_MAX = 3;
constexpr uint32_t STAR_RUN_MAX = 3;

typedef struct {
    Arena* arena;
    StateTable* states;
    MarkupOptions options;
    MarkupLine* lines;
    uint32_t count;
    uint64_t bytes;
    bool full;
    bool pending_blank;
    uint8_t* text;
    uint8_t* styles;
    uint64_t run_len;
} Render;

typedef struct {
    ByteSlice first;
    ByteSlice rest;
    uint32_t cols;
} Prefix;

/* true for a space or a tab, the only blank bytes markdown cares about here. */
static bool is_space(uint8_t ch) {
    return ch == ' ' || ch == '\t';
}

/* true when text holds nothing but spaces and tabs, including when it is empty. */
static bool only_space(ByteSlice text) {
    for (uint64_t i = 0; i < text.len; i += 1U) {
        if (!is_space(text.ptr[i])) {
            return false;
        }
    }
    return true;
}

/* true for ascii punctuation, the bytes a backslash may escape. */
static bool is_punct(uint8_t ch) {
    return (ch >= '!' && ch <= '/') || (ch >= ':' && ch <= '@') || (ch >= '[' && ch <= '`')
           || (ch >= '{' && ch <= '~');
}

/*
 * stores one display line in the arena, with the prefix placed before the text.
 *
 * invariants: the style bytes of the prefix are zero and text and styles hold len bytes. a line
 * that would pass the line or byte limit is not stored and marks the render full instead.
 * failure: returns the arena status when the allocation fails.
 */
[[nodiscard]] static ExecStatus emit_line(
    Render* r,
    ByteSlice prefix,
    const uint8_t* text,
    const uint8_t* styles,
    uint64_t len
) {
    uint64_t total = prefix.len + len;
    if (r->count >= r->options.max_lines || r->bytes + total > r->options.max_bytes) {
        r->full = true;
        return STATUS_OK;
    }
    MarkupLine* line = &r->lines[r->count];
    *line = (MarkupLine){ .text = slice_empty(), .styles = slice_empty() };
    if (total > 0) {
        void* mem = nullptr;
        ExecStatus st = arena_alloc(r->arena, total * 2U, 1, &mem);
        if (st != STATUS_OK) {
            return st;
        }
        uint8_t* out_text = mem;
        uint8_t* out_styles = out_text + total;
        for (uint64_t i = 0; i < prefix.len; i += 1U) {
            out_text[i] = prefix.ptr[i];
            out_styles[i] = 0;
        }
        for (uint64_t i = 0; i < len; i += 1U) {
            out_text[prefix.len + i] = text[i];
            out_styles[prefix.len + i] = styles[i];
        }
        line->text = slice_from_parts(out_text, total);
        line->styles = slice_from_parts(out_styles, total);
    }
    r->count += 1U;
    r->bytes += total;
    return STATUS_OK;
}

/*
 * emits the blank line that a gap in the source asked for, once content follows it.
 *
 * a blank line is never emitted before the first line, so leading gaps vanish.
 */
[[nodiscard]] static ExecStatus flush_blank(Render* r) {
    if (!r->pending_blank) {
        return STATUS_OK;
    }
    r->pending_blank = false;
    if (r->count == 0) {
        return STATUS_OK;
    }
    return emit_line(r, slice_empty(), nullptr, nullptr, 0);
}

/* appends one byte and its style to the scratch run. the caller guarantees the run has room. */
static void put_byte(Render* r, uint8_t ch, uint8_t style) {
    r->text[r->run_len] = ch;
    r->styles[r->run_len] = style;
    r->run_len += 1U;
}

/*
 * breaks the scratch run into lines of at most the render width. prose breaks at the last space
 * that fits and falls back to a hard break inside a long word. code always breaks hard. the
 * first line gets the first prefix and the following ones the rest prefix.
 */
[[nodiscard]] static ExecStatus wrap_run(Render* r, const Prefix* prefix, bool soft) {
    uint32_t avail = r->options.width > prefix->cols ? r->options.width - prefix->cols : 1U;
    uint64_t len = r->run_len;
    uint64_t pos = 0;
    bool first = true;
    ExecStatus st = STATUS_OK;
    do {
        uint64_t i = pos;
        uint64_t last_space = len;
        uint32_t cols = 0;
        ByteSlice all = slice_from_parts(r->text, len);
        while (i < len) {
            uint64_t stop = grapheme_next_break(all, i);
            stop = stop > i && stop <= len ? stop : i + 1U;
            uint32_t width = grapheme_width(slice_sub(all, i, stop), WIDTH_MODE_UNICODE);
            if (i > pos && cols + width > avail) {
                break;
            }
            if (soft && r->text[i] == ' ' && i > pos) {
                last_space = i;
            }
            i = stop;
            cols += width;
        }
        uint64_t end = i;
        uint64_t next = i;
        if (i < len) {
            if (soft && r->text[i] == ' ') {
                next = i + 1U;
            } else if (soft && last_space < len) {
                end = last_space;
                next = last_space + 1U;
            }
        }
        uint64_t seg_end = end;
        while (soft && seg_end > pos && r->text[seg_end - 1U] == ' ') {
            seg_end -= 1U;
        }
        ByteSlice lead = first ? prefix->first : prefix->rest;
        st = emit_line(r, lead, r->text + pos, r->styles + pos, seg_end - pos);
        first = false;
        pos = next;
        while (soft && pos < len && r->text[pos] == ' ') {
            pos += 1U;
        }
    } while (st == STATUS_OK && !r->full && pos < len);
    return st;
}

/* true when a run of exactly the given number of stars starts at or after from, skipping escaped
 * bytes. */
static bool has_closer(ByteSlice line, uint64_t from, uint32_t run) {
    uint64_t i = from;
    while (i < line.len) {
        if (line.ptr[i] == '\\') {
            i += 2U;
        } else if (line.ptr[i] == '*') {
            uint64_t k = i;
            while (k < line.len && line.ptr[k] == '*') {
                k += 1U;
            }
            if (k - i == run) {
                return true;
            }
            i = k;
        } else {
            i += 1U;
        }
    }
    return false;
}

typedef struct {
    bool bold;
    bool italic;
} InlineState;

/* combines the base style with the bold and italic state of the open spans. */
static uint8_t inline_style(const InlineState* state, uint8_t base) {
    uint8_t style = base;
    style |= state->bold ? MARKUP_BOLD : 0U;
    style |= state->italic ? MARKUP_ITALIC : 0U;
    return style;
}

/*
 * handles a run of stars at i. toggles bold or italic when it opens a span that has a closer on
 * the line or closes an open one, and otherwise keeps the stars as text. returns the run length.
 */
static uint64_t inline_stars(Render* r, ByteSlice line, uint64_t i, uint8_t base, InlineState* s) {
    uint64_t end = i;
    while (end < line.len && line.ptr[end] == '*') {
        end += 1U;
    }
    uint64_t run = end - i;
    bool star_run = run >= 1U && run <= STAR_RUN_MAX;
    bool opens = end < line.len && !is_space(line.ptr[end]) && star_run
                 && has_closer(line, end, (uint32_t)run);
    bool want_bold = run >= 2U;
    bool want_italic = run == 1U || run == STAR_RUN_MAX;
    bool closes = star_run && (!want_bold || s->bold) && (!want_italic || s->italic);
    if (closes) {
        s->bold = s->bold && !want_bold;
        s->italic = s->italic && !want_italic;
    } else if (opens && !(want_bold && s->bold) && !(want_italic && s->italic)) {
        s->bold = s->bold || want_bold;
        s->italic = s->italic || want_italic;
    } else {
        for (uint64_t k = 0; k < run; k += 1U) {
            put_byte(r, '*', inline_style(s, base));
        }
    }
    return run;
}

/*
 * handles a backtick run at i and returns the number of bytes consumed.
 *
 * a run closed by a run of the same length becomes a code span, with one space trimmed on each
 * side when both exist and tabs shown as spaces. an unmatched run is kept as literal backticks.
 */
static uint64_t inline_code(Render* r, ByteSlice line, uint64_t i, uint8_t base, InlineState* s) {
    uint64_t run = 0;
    while (i + run < line.len && line.ptr[i + run] == '`') {
        run += 1U;
    }
    uint64_t j = i + run;
    while (j < line.len) {
        uint64_t k = j;
        while (k < line.len && line.ptr[k] == '`') {
            k += 1U;
        }
        if (k - j == run) {
            uint64_t from = i + run;
            uint64_t to = j;
            if (to - from >= 2U && line.ptr[from] == ' ' && line.ptr[to - 1U] == ' ') {
                from += 1U;
                to -= 1U;
            }
            for (uint64_t p = from; p < to; p += 1U) {
                uint8_t byte = line.ptr[p] == '\t' ? ' ' : line.ptr[p];
                put_byte(r, byte, inline_style(s, base) | MARKUP_CODE);
            }
            return k - i;
        }
        j = k > j ? k : j + 1U;
    }
    for (uint64_t p = 0; p < run; p += 1U) {
        put_byte(r, '`', inline_style(s, base));
    }
    return run;
}

/*
 * converts the inline markup of one line into the scratch run.
 *
 * the run gets one style byte per text byte. escapes, code spans and emphasis are resolved here.
 */
static void inline_run(Render* r, ByteSlice line, uint8_t base) {
    InlineState state = { 0 };
    uint64_t i = 0;
    r->run_len = 0;
    while (i < line.len) {
        uint8_t ch = line.ptr[i];
        if (ch == '\\' && i + 1U < line.len && is_punct(line.ptr[i + 1U])) {
            put_byte(r, line.ptr[i + 1U], inline_style(&state, base));
            i += 2U;
        } else if (ch == '`') {
            i += inline_code(r, line, i, base, &state);
        } else if (ch == '*') {
            i += inline_stars(r, line, i, base, &state);
        } else {
            put_byte(r, ch == '\t' ? ' ' : ch, inline_style(&state, base));
            i += 1U;
        }
    }
}

typedef struct {
    uint8_t mark;
    uint32_t len;
    bool open;
    LexerKind kind;
    LineState state;
} Fence;

/*
 * returns the length of the fence marker that starts line, or 0 when it is not one.
 *
 * a marker is a run of at least three backticks or tildes. an opening backtick fence may not
 * have a backtick in its info string, so such a line is ordinary text. the marker byte is stored
 * in mark.
 */
static uint32_t fence_run(ByteSlice line, uint8_t* mark) {
    if (line.len == 0 || (line.ptr[0] != '`' && line.ptr[0] != '~')) {
        return 0;
    }
    uint64_t n = 0;
    while (n < line.len && line.ptr[n] == line.ptr[0]) {
        n += 1U;
    }
    *mark = line.ptr[0];
    if (n < FENCE_MIN) {
        return 0;
    }
    if (line.ptr[0] == '`') {
        for (uint64_t k = n; k < line.len; k += 1U) {
            if (line.ptr[k] == '`') {
                return 0;
            }
        }
    }
    return (uint32_t)n;
}

static ByteSlice cut_boundary(ByteSlice text, uint64_t max);

/*
 * maps lexer spans from source bytes onto their rendered bytes.
 *
 * source and rendered offsets advance together, with each source tab covering four rendered
 * spaces. spans are sorted and bounded by source, so every styled byte stays aligned after wrap.
 */
static void apply_code_spans(Render* r, ByteSlice source, const LexOut* output) {
    uint32_t span = 0;
    uint64_t rendered = 0;
    for (uint64_t source_at = 0; source_at < source.len; source_at += 1U) {
        while (span < output->count && source_at >= output->spans[span].end) {
            span += 1U;
        }
        bool styled = span < output->count && source_at >= output->spans[span].start;
        uint8_t style = MARKUP_CODE;
        if (styled) {
            style |=
                (uint8_t)(MARKUP_TOKEN_PRESENT | (output->spans[span].kind << MARKUP_TOKEN_SHIFT));
        }
        uint32_t width = source.ptr[source_at] == '\t' ? CODE_TAB_COLUMNS : 1U;
        for (uint32_t column = 0; column < width; column += 1U) {
            r->styles[rendered] = style;
            rendered += 1U;
        }
    }
}

/*
 * renders one line of fenced code and applies syntax spans when its fence has a known lexer.
 *
 * tabs become spaces before wrapping, while lexing uses the bounded source bytes so expansion
 * cannot strand multiline state. source spans are mapped back onto all rendered bytes. parameters
 * are the render workspace, original line and mutable fence state. returns lexer or arena failures.
 */
[[nodiscard]] static ExecStatus code_line(Render* r, ByteSlice line, Fence* fence) {
    r->run_len = 0;
    for (uint64_t i = 0; i < line.len; i += 1U) {
        if (line.ptr[i] == '\t') {
            for (uint32_t k = 0; k < CODE_TAB_COLUMNS; k += 1U) {
                put_byte(r, ' ', MARKUP_CODE);
            }
        } else {
            put_byte(r, line.ptr[i], MARKUP_CODE);
        }
    }
    if (fence->kind != LEXER_PLAIN) {
        ByteSlice source = cut_boundary(line, LEX_LINE_MAX);
        TokenSpan spans[LEX_SPANS_MAX];
        LexOut output = { .spans = spans, .cap = LEX_SPANS_MAX, .state = LINE_STATE_DEFAULT };
        ExecStatus lex_status = lex_line(fence->kind, r->states, fence->state, source, &output);
        if (lex_status != STATUS_OK) {
            return lex_status;
        }
        fence->state = output.state;
        apply_code_spans(r, source, &output);
    }
    ExecStatus st = flush_blank(r);
    if (st != STATUS_OK || r->full) {
        return st;
    }
    Prefix none = { .first = slice_empty(), .rest = slice_empty(), .cols = 0 };
    if (r->run_len == 0) {
        return emit_line(r, slice_empty(), nullptr, nullptr, 0);
    }
    return wrap_run(r, &none, false);
}

/* returns the length of a heading marker such as the hashes and space at the start of line, or 0.
 */
static uint64_t heading_marker(ByteSlice line) {
    uint64_t n = 0;
    while (n < line.len && line.ptr[n] == '#') {
        n += 1U;
    }
    if (n == 0 || n > HEADING_LEVEL_MAX || (n < line.len && line.ptr[n] != ' ')) {
        return 0;
    }
    return n < line.len ? n + 1U : n;
}

/* returns the length of a list marker such as a dash or a number and dot at the start of line, or
 * 0. ordered tells which kind was found. */
static uint64_t list_marker(ByteSlice line, bool* ordered) {
    *ordered = false;
    if (line.len >= 2U && (line.ptr[0] == '-' || line.ptr[0] == '*' || line.ptr[0] == '+')
        && line.ptr[1] == ' ') {
        return 2U;
    }
    uint64_t n = 0;
    while (n < line.len && n < 9U && line.ptr[n] >= '0' && line.ptr[n] <= '9') {
        n += 1U;
    }
    if (n > 0 && n + 1U < line.len && (line.ptr[n] == '.' || line.ptr[n] == ')')
        && line.ptr[n + 1U] == ' ') {
        *ordered = true;
        return n + 2U;
    }
    return 0;
}

/*
 * renders one line of prose, which may be a heading or a list item.
 *
 * headings drop their marker and closing hashes. list items get a bullet or their number and a
 * hanging indent for wrapped lines. indent is the source indent in bytes, capped for display.
 */
[[nodiscard]] static ExecStatus prose_line(Render* r, ByteSlice line, uint32_t indent) {
    ExecStatus st = flush_blank(r);
    if (st != STATUS_OK || r->full) {
        return st;
    }
    uint8_t first[PREFIX_BYTES_MAX];
    uint8_t rest[PREFIX_BYTES_MAX];
    Prefix prefix = { .first = slice_empty(), .rest = slice_empty(), .cols = 0 };
    uint8_t base = 0;
    uint32_t pad = indent < LIST_INDENT_MAX ? indent : LIST_INDENT_MAX;
    uint64_t heading = heading_marker(line);
    bool ordered = false;
    uint64_t marker = list_marker(line, &ordered);
    if (heading > 0) {
        base = MARKUP_HEADING;
        line = slice_drop(line, heading);
        while (line.len > 0 && (line.ptr[line.len - 1U] == '#' || line.ptr[line.len - 1U] == ' ')) {
            line = slice_take(line, line.len - 1U);
        }
    } else if (marker > 0) {
        uint64_t f = 0;
        for (uint32_t k = 0; k < pad; k += 1U) {
            first[f] = ' ';
            f += 1U;
        }
        uint32_t lead_cols = pad;
        if (ordered) {
            for (uint64_t k = 0; k < marker; k += 1U) {
                first[f] = line.ptr[k];
                f += 1U;
            }
            lead_cols += (uint32_t)marker;
        } else {
            first[f] = 0xE2U;
            first[f + 1U] = 0x80U;
            first[f + 2U] = 0xA2U;
            first[f + 3U] = ' ';
            f += 4U;
            lead_cols += 2U;
        }
        for (uint32_t k = 0; k < lead_cols; k += 1U) {
            rest[k] = ' ';
        }
        prefix.first = slice_from_parts(first, f);
        prefix.rest = slice_from_parts(rest, lead_cols);
        prefix.cols = lead_cols;
        line = slice_drop(line, marker);
    }
    inline_run(r, line, base);
    return wrap_run(r, &prefix, true);
}

/* handles one line of plain text input: no markup, only wrapping and blank line collapsing. */
[[nodiscard]] static ExecStatus literal_line(Render* r, ByteSlice line) {
    uint64_t start = 0;
    while (start < line.len && is_space(line.ptr[start])) {
        start += 1U;
    }
    if (start == line.len) {
        r->pending_blank = true;
        return STATUS_OK;
    }
    ExecStatus st = flush_blank(r);
    if (st != STATUS_OK || r->full) {
        return st;
    }
    r->run_len = 0;
    for (uint64_t i = start; i < line.len; i += 1U) {
        put_byte(r, line.ptr[i] == '\t' ? ' ' : line.ptr[i], 0);
    }
    Prefix none = { .first = slice_empty(), .rest = slice_empty(), .cols = 0 };
    return wrap_run(r, &none, true);
}

/*
 * handles one source line and updates the fence state.
 *
 * a fence closes on a line with at most three columns of indent, a run of the same marker at
 * least as long as the opening one, and only blanks after it. opening tags use the built-in lexer
 * name table; unknown tags remain code without syntax tags. each new fence starts at default lexer
 * state, and an unterminated fence runs to the end of the input.
 */
[[nodiscard]] static ExecStatus render_line(Render* r, ByteSlice line, Fence* fence) {
    if (r->options.literal) {
        return literal_line(r, line);
    }
    uint64_t indent = 0;
    uint64_t indent_cols = 0;
    while (indent < line.len && is_space(line.ptr[indent])) {
        indent_cols += line.ptr[indent] == '\t' ? CODE_TAB_COLUMNS : 1U;
        indent += 1U;
    }
    ByteSlice body = slice_drop(line, indent);
    uint8_t mark = 0;
    uint32_t run = fence_run(body, &mark);
    if (fence->open) {
        bool closes = indent_cols <= FENCE_INDENT_MAX && run >= fence->len && mark == fence->mark
                      && only_space(slice_drop(body, run));
        if (closes) {
            fence->open = false;
            return STATUS_OK;
        }
        return code_line(r, line, fence);
    }
    if (run > 0) {
        uint64_t info_start = indent + run;
        while (info_start < line.len && is_space(line.ptr[info_start])) {
            info_start += 1U;
        }
        while (info_start < line.len
               && (line.ptr[info_start] == '{' || line.ptr[info_start] == '.')) {
            info_start += 1U;
        }
        uint64_t info_end = info_start;
        while (info_end < line.len && !is_space(line.ptr[info_end]) && line.ptr[info_end] != '}'
               && line.ptr[info_end] != ',') {
            info_end += 1U;
        }
        LexerKind kind = LEXER_PLAIN;
        uint64_t name_len = info_end - info_start;
        if (name_len > 0 && name_len <= 16U) {
            uint8_t name[16];
            for (uint64_t index = 0; index < name_len; index += 1U) {
                uint8_t ch = line.ptr[info_start + index];
                name[index] = ch >= 'A' && ch <= 'Z' ? (uint8_t)(ch + ('a' - 'A')) : ch;
            }
            (void)lexer_from_name(slice_from_parts(name, name_len), &kind);
        }
        *fence = (Fence){
            .mark = mark,
            .len = run,
            .open = true,
            .kind = kind == LEXER_MARKDOWN ? LEXER_PLAIN : kind,
            .state = LINE_STATE_DEFAULT,
        };
        return STATUS_OK;
    }
    if (body.len == 0) {
        r->pending_blank = true;
        return STATUS_OK;
    }
    uint64_t trimmed = body.len;
    while (trimmed > 0 && is_space(body.ptr[trimmed - 1U])) {
        trimmed -= 1U;
    }
    return prose_line(r, slice_take(body, trimmed), (uint32_t)indent);
}

/*
 * cuts text to at most max bytes without splitting a multi-byte sequence.
 *
 * when the cut would land inside a sequence the whole sequence is dropped. text that already
 * fits is returned unchanged.
 */
static ByteSlice cut_boundary(ByteSlice text, uint64_t max) {
    if (text.len <= max) {
        return text;
    }
    uint64_t keep = max;
    while (keep > 0 && (text.ptr[keep] & 0xC0U) == 0x80U) {
        keep -= 1U;
    }
    return slice_take(text, keep);
}

/* length in bytes of the longest line of text, capped at the line limit. */
static uint64_t longest_line(ByteSlice text) {
    uint64_t best = 0;
    uint64_t pos = 0;
    while (pos < text.len) {
        uint64_t eol = text.len - pos;
        (void)slice_find_byte(slice_drop(text, pos), '\n', &eol);
        best = eol > best ? eol : best;
        pos += eol + 1U;
    }
    return best > LINE_BYTES_MAX ? LINE_BYTES_MAX : best;
}

/*
 * see the header. the input is cut at the size cap on a code point boundary, trailing blank
 * lines are dropped and the doc stays valid even when the arena runs out part way.
 */
ExecStatus markup_render(Arena* arena, ByteSlice markdown, MarkupOptions options, MarkupDoc* out) {
    assert(arena != nullptr && out != nullptr);
    assert(options.width >= 1U && options.max_lines >= 1U);
    *out = (MarkupDoc){ 0 };
    bool cut = markdown.len > INPUT_BYTES_MAX;
    markdown = cut_boundary(markdown, INPUT_BYTES_MAX);
    StateTable* states = nullptr;
    ExecStatus st = syntax_state_table_create(allocator_heap(), &states);
    if (st != STATUS_OK) {
        return st;
    }
    Render r = { .arena = arena, .states = states, .options = options };
    void* mem = nullptr;
    st = arena_alloc(arena, (uint64_t)options.max_lines * sizeof(MarkupLine), 8, &mem);
    if (st != STATUS_OK) {
        syntax_state_table_destroy(states);
        return st;
    }
    r.lines = mem;
    uint64_t scratch = (longest_line(markdown) * CODE_TAB_COLUMNS) + CODE_TAB_COLUMNS;
    st = arena_alloc(arena, scratch * 2U, 1, &mem);
    if (st != STATUS_OK) {
        syntax_state_table_destroy(states);
        return st;
    }
    r.text = mem;
    r.styles = r.text + scratch;
    Fence fence = { 0 };
    uint64_t pos = 0;
    while (st == STATUS_OK && !r.full && pos < markdown.len) {
        uint64_t eol = markdown.len - pos;
        (void)slice_find_byte(slice_drop(markdown, pos), '\n', &eol);
        ByteSlice line = slice_sub(markdown, pos, pos + eol);
        pos += eol + 1U;
        if (line.len > 0 && line.ptr[line.len - 1U] == '\r') {
            line = slice_take(line, line.len - 1U);
        }
        cut = cut || line.len > LINE_BYTES_MAX;
        line = cut_boundary(line, LINE_BYTES_MAX);
        st = render_line(&r, line, &fence);
    }
    while (r.count > 0 && r.lines[r.count - 1U].text.len == 0) {
        r.count -= 1U;
    }
    out->lines = r.lines;
    out->count = r.count;
    out->truncated = cut || r.full;
    syntax_state_table_destroy(states);
    return st;
}
