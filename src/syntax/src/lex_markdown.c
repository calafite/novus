/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-28
 */
#include "lex_markdown.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "lex_util.h"
#include "lexer_strategy.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 MD_HEADER_LEN = 5;
static constexpr u32 MD_INNER_MAX = STATE_RECORD_MAX - MD_HEADER_LEN;
static constexpr u32 MD_FENCE_MIN = 3;
static constexpr u32 MD_LANG_MAX = 16;
static constexpr u32 MD_HEADING_MAX = 6;
static constexpr u32 MD_SCAN_MAX = 2048;

typedef enum : u8 {
    MD_MODE_TEXT = 0,
    MD_MODE_FENCE,
    MD_MODE_COMMENT,
} MdMode;

static constexpr u8 MD_MODE_LAST = MD_MODE_COMMENT;

typedef struct {
    MdMode mode;
    u8 fence_char;
    u8 fence_len;
    LexerKind language;
    u8 inner_len;
    u8 inner[MD_INNER_MAX];
} MdState;

typedef struct {
    StateTable* table;
    ByteSlice line;
    u32 count;
    LexOut* out;
    MdState state;
} MdScanner;

/**
 * decode the incoming markdown state record into a structured MdState.
 *
 * @param table non-null state table owning the record
 * @param incoming line state handle to decode
 * @return decoded markdown state, defaulting to plain text on invalid records
 */
[[nodiscard]] static MdState decode_state(const StateTable* table, LineState incoming) {
    MdState state = { .mode = MD_MODE_TEXT, .language = LEXER_PLAIN };
    ByteSlice record = state_table_get(table, incoming);
    if (record.len < MD_HEADER_LEN || record.ptr[0] > MD_MODE_LAST) {
        return state;
    }
    if (record.ptr[0] == MD_MODE_COMMENT) {
        state.mode = MD_MODE_COMMENT;
        return state;
    }
    bool valid = (record.ptr[2] == '`' || record.ptr[2] == '~') && record.ptr[3] >= MD_FENCE_MIN
                 && record.ptr[4] <= LEXER_KIND_LAST && record.ptr[4] != LEXER_MARKDOWN;
    if (!valid) {
        return state;
    }
    state.mode = MD_MODE_FENCE;
    state.fence_char = record.ptr[2];
    state.fence_len = record.ptr[3];
    state.language = static_cast(LexerKind, record.ptr[4]);
    state.inner_len = narrow_u8(record.len - MD_HEADER_LEN);
    core_memcpy(state.inner, record.ptr + MD_HEADER_LEN, state.inner_len);
    return state;
}

/**
 * intern the outgoing markdown line state into table.
 *
 * @param table non-null state table
 * @param state markdown state to encode
 * @param out non-null output receiving the interned line state handle
 * @return execution status from state interning
 */
[[nodiscard]] static ExecStatus intern_state(
    StateTable* table,
    const MdState* state,
    LineState* out
) {
    *out = LINE_STATE_DEFAULT;
    if (state->mode == MD_MODE_TEXT) {
        return STATUS_OK;
    }
    u8 record[STATE_RECORD_MAX] = { 0 };
    u64 length = MD_HEADER_LEN;
    record[0] = state->mode;
    if (state->mode == MD_MODE_FENCE) {
        record[2] = state->fence_char;
        record[3] = state->fence_len;
        record[4] = state->language;
        core_memcpy(record + length, state->inner, state->inner_len);
        length += state->inner_len;
    }
    return lex_intern_record(table, record, length, out);
}

/**
 * dispatch one fenced code block line through the lexer strategy table.
 *
 * @param kind embedded language selector
 * @param table non-null state table
 * @param incoming embedded lexer state at the start of the line
 * @param line line byte slice without terminating LF
 * @param out non-null output receiving spans and outgoing embedded state
 * @return execution status from the embedded lexer strategy
 */
[[nodiscard]] static ExecStatus lex_embedded(
    LexerKind kind,
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    out->state = LINE_STATE_DEFAULT;
    if (kind == LEXER_PLAIN || kind == LEXER_MARKDOWN) {
        return STATUS_OK;
    }
    const LexerStrategy* strategy = lexer_strategy_for(kind);
    if (strategy == nullptr || strategy->lex_line == nullptr) {
        return STATUS_OK;
    }
    return strategy->lex_line((LexerLineSpec){
        .kind = kind,
        .table = table,
        .incoming = incoming,
        .line = line,
        .out = out,
    });
}

/**
 * count consecutive occurrences of target byte starting at from.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param from inclusive starting byte offset
 * @param target byte value to match
 * @return length of the contiguous run
 */
[[nodiscard]] static u32 run_length(ByteSlice line, u32 count, u32 from, u8 target) {
    u32 cursor = from;
    while (cursor < count && line.ptr[cursor] == target) {
        cursor += 1U;
    }
    return cursor - from;
}

/**
 * test whether only blank bytes remain in line from the given offset to count.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param from inclusive starting byte offset
 * @return true when no non-blank bytes remain
 */
[[nodiscard]] static bool only_blanks_from(ByteSlice line, u32 count, u32 from) {
    return lex_skip_blanks(line, from, count) >= count;
}

/**
 * resolve a fenced code block info string to its embedded lexer kind.
 *
 * @param line line byte slice
 * @param from inclusive offset after the opening fence run
 * @param count content length excluding trailing CR
 * @return resolved lexer kind, or LEXER_PLAIN for unknown or nested markdown fences
 */
[[nodiscard]] static LexerKind language_from_info(ByteSlice line, u32 from, u32 count) {
    u32 cursor = lex_skip_blanks(line, from, count);
    while (cursor < count) {
        const u8 byte = line.ptr[cursor];
        if (byte != '{' && byte != '.') {
            break;
        }
        cursor += 1U;
    }
    u8 name[MD_LANG_MAX];
    u32 length = 0;
    while (cursor < count) {
        const u8 byte = line.ptr[cursor];
        if (lex_is_blank(byte) || byte == '}') {
            break;
        }
        if (byte == ',') {
            break;
        }
        if (length == MD_LANG_MAX) {
            return LEXER_PLAIN;
        }
        u8 lower = byte;
        if (byte >= 'A' && byte <= 'Z') {
            lower = narrow_u8(static_cast(u32, byte) + 32U);
        }
        name[length] = lower;
        length += 1U;
        cursor += 1U;
    }
    LexerKind kind = LEXER_PLAIN;
    if (!lexer_from_name(slice_from_parts(name, length), &kind) || kind == LEXER_MARKDOWN) {
        return LEXER_PLAIN;
    }
    return kind;
}

/**
 * test whether line consists of one or more target bytes followed only by blanks.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param from inclusive starting byte offset
 * @param target byte value required for the run
 * @return true when the rest of the line matches
 */
[[nodiscard]] static bool has_all_of(ByteSlice line, u32 count, u32 from, u8 target) {
    u32 cursor = from;
    while (cursor < count && line.ptr[cursor] == target) {
        cursor += 1U;
    }
    return cursor > from && only_blanks_from(line, count, cursor);
}

/**
 * test whether the line from offset onward forms a markdown thematic break.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param from inclusive offset of the first non-blank byte
 * @return true when three or more matching delimiter bytes appear with only blanks
 */
[[nodiscard]] static bool is_thematic_break(ByteSlice line, u32 count, u32 from) {
    u8 marker = line.ptr[from];
    switch (marker) {
    case '-':
    case '*':
    case '_':
        break;
    default:
        return false;
    }
    u32 seen = 0;
    for (u32 cursor = from; cursor < count; cursor += 1U) {
        if (line.ptr[cursor] == marker) {
            seen += 1U;
        } else if (!lex_is_blank(line.ptr[cursor])) {
            return false;
        }
    }
    return seen >= 3U;
}

/**
 * lex one line inside an open fenced code block or close the fence when matched.
 *
 * @param scanner mutable markdown scanner state
 * @return execution status from embedded lexing or state interning
 */
[[nodiscard]] static ExecStatus lex_fence_line(MdScanner* scanner) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 start = lex_skip_blanks(line, 0, count);
    u32 run = run_length(line, count, start, scanner->state.fence_char);
    if (run >= scanner->state.fence_len && only_blanks_from(line, count, start + run)) {
        lex_out_push(scanner->out, start, start + run, TOKEN_OPERATOR);
        scanner->state.mode = MD_MODE_TEXT;
        return STATUS_OK;
    }
    if (scanner->state.language == LEXER_PLAIN) {
        if (start < count) {
            lex_out_push(scanner->out, start, count, TOKEN_CODE);
        }
        return STATUS_OK;
    }
    LineState inner = LINE_STATE_DEFAULT;
    TRY(lex_intern_record(scanner->table, scanner->state.inner, scanner->state.inner_len, &inner));
    TRY(lex_embedded(scanner->state.language, scanner->table, inner, line, scanner->out));
    ByteSlice next = state_table_get(scanner->table, scanner->out->state);
    if (next.len > MD_INNER_MAX) {
        scanner->state.inner_len = 0;
    } else {
        scanner->state.inner_len = narrow_u8(next.len);
        core_memcpy(scanner->state.inner, next.ptr, next.len);
    }
    return STATUS_OK;
}

/**
 * attempt to open a fenced code block at offset.
 *
 * @param scanner mutable markdown scanner state
 * @param offset offset of the first backtick or tilde
 * @return true when a valid opening fence was consumed
 */
[[nodiscard]] static bool open_fence(MdScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u8 fence = line.ptr[offset];
    u32 run = run_length(line, count, offset, fence);
    if (run < MD_FENCE_MIN) {
        return false;
    }
    u32 info = offset + run;
    if (fence == '`') {
        for (u32 cursor = info; cursor < count; cursor += 1U) {
            if (line.ptr[cursor] == '`') {
                return false;
            }
        }
    }
    lex_out_push(scanner->out, offset, info, TOKEN_OPERATOR);
    u32 info_start = lex_skip_blanks(line, info, count);
    if (info_start < count) {
        lex_out_push(scanner->out, info_start, count, TOKEN_CONSTANT);
    }
    scanner->state.mode = MD_MODE_FENCE;
    scanner->state.fence_char = fence;
    scanner->state.fence_len = narrow_u8(min_u32(run, UINT8_MAX));
    scanner->state.language = language_from_info(line, info, count);
    scanner->state.inner_len = 0;
    return true;
}

typedef struct {
    u8 open;
    u8 close;
} DelimPair;

/**
 * find the matching closing delimiter respecting backslash escapes and nesting.
 *
 * @param line line byte slice
 * @param limit exclusive upper bound for the search
 * @param from inclusive starting offset inside the delimited range
 * @param pair opening and closing delimiter bytes
 * @return offset of the matching close delimiter, or limit when not found
 */
[[nodiscard]] static u32 find_close(ByteSlice line, u32 limit, u32 from, DelimPair pair) {
    u32 depth = 1;
    u32 cursor = from;
    while (cursor < limit) {
        u8 byte = line.ptr[cursor];
        if (byte == '\\') {
            cursor += 2U;
            continue;
        }
        if (byte == pair.open) {
            depth += 1U;
        } else if (byte == pair.close) {
            depth -= 1U;
            if (depth == 0) {
                return cursor;
            }
        }
        cursor += 1U;
    }
    return limit;
}

/**
 * lex an inline markdown link, image, reference link, or link definition.
 *
 * @param scanner mutable markdown scanner state
 * @param start offset of the leading bracket or exclamation mark
 * @param open offset of the opening square bracket
 * @param at_line_start true when the construct starts the line content
 * @return offset immediately after the link, or zero when not a link
 */
[[nodiscard]] static u32 lex_link(MdScanner* scanner, u32 start, u32 open, bool at_line_start) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 limit = min_u32(count, start + MD_SCAN_MAX);
    DelimPair bracket_pair = { .open = '[', .close = ']' };
    u32 close = find_close(line, limit, open + 1U, bracket_pair);
    if (close >= limit) {
        return 0;
    }
    u32 after = close + 1U;
    if (after >= count) {
        return 0;
    }
    u8 opener = line.ptr[after];
    if (opener == '(' || opener == '[') {
        u8 closer = ']';
        if (opener == '(') {
            closer = ')';
        }
        u32 reach = min_u32(count, after + MD_SCAN_MAX);
        DelimPair dest_pair = { .open = opener, .close = closer };
        u32 end = find_close(line, reach, after + 1U, dest_pair);
        if (end >= reach) {
            return 0;
        }
        lex_out_push(scanner->out, start, after, TOKEN_LINK);
        lex_out_push(scanner->out, after, end + 1U, TOKEN_STRING);
        return end + 1U;
    }
    if (at_line_start && opener == ':') {
        lex_out_push(scanner->out, start, after, TOKEN_LINK);
        u32 destination = lex_skip_blanks(line, after + 1U, count);
        if (destination < count) {
            lex_out_push(scanner->out, destination, count, TOKEN_STRING);
        }
        return count;
    }
    return 0;
}

/**
 * lex an angle-bracketed markdown autolink starting at offset.
 *
 * @param scanner mutable markdown scanner state
 * @param offset offset of the opening '<'
 * @return offset immediately after '>', or zero when not an autolink
 */
[[nodiscard]] static u32 lex_autolink(MdScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 cursor = offset + 1U;
    bool has_scheme = false;
    bool has_at = false;
    while (cursor < count) {
        const u8 byte = line.ptr[cursor];
        if (lex_is_blank(byte) || byte == '<') {
            break;
        }
        if (byte == '>') {
            break;
        }
        has_scheme = has_scheme || (byte == ':' && cursor > offset + 1U);
        has_at = has_at || byte == '@';
        cursor += 1U;
    }
    if (cursor >= count || line.ptr[cursor] != '>') {
        return 0;
    }
    if (cursor == offset + 1U) {
        return 0;
    }
    if (!has_scheme && !has_at) {
        return 0;
    }
    lex_out_push(scanner->out, offset, cursor + 1U, TOKEN_LINK);
    return cursor + 1U;
}

/**
 * lex an inline backtick code span starting at offset.
 *
 * @param scanner mutable markdown scanner state
 * @param offset offset of the opening backtick run
 * @return offset immediately after the closed span or after the opening run
 */
[[nodiscard]] static u32 lex_code_span(MdScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 open_len = run_length(line, count, offset, '`');
    u32 limit = min_u32(count, offset + MD_SCAN_MAX);
    u32 cursor = offset + open_len;
    while (cursor < limit) {
        if (line.ptr[cursor] != '`') {
            cursor += 1U;
            continue;
        }
        u32 close_len = run_length(line, count, cursor, '`');
        if (close_len == open_len) {
            lex_out_push(scanner->out, offset, cursor + open_len, TOKEN_CODE);
            return cursor + open_len;
        }
        cursor += close_len;
    }
    return offset + open_len;
}

/**
 * lex an emphasis or strong span delimited by '*' or '_'.
 *
 * @param scanner mutable markdown scanner state
 * @param offset offset of the opening delimiter run
 * @return offset immediately after the matched span or after the opening run
 */
[[nodiscard]] static u32 lex_emphasis(MdScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u8 marker = line.ptr[offset];
    u32 open_len = run_length(line, count, offset, marker);
    u32 content = offset + open_len;
    bool intraword = marker == '_' && offset > 0 && lex_is_alnum(line.ptr[offset - 1U]);
    if (open_len > 3U || content >= count) {
        return offset + open_len;
    }
    if (lex_is_blank(line.ptr[content]) || intraword) {
        return offset + open_len;
    }
    u32 limit = min_u32(count, offset + MD_SCAN_MAX);
    u32 cursor = content;
    while (cursor < limit) {
        if (line.ptr[cursor] == '\\') {
            cursor += 2U;
            continue;
        }
        if (line.ptr[cursor] != marker) {
            cursor += 1U;
            continue;
        }
        u32 close_len = run_length(line, count, cursor, marker);
        bool word_after = marker == '_' && cursor + close_len < count
                          && lex_is_alnum(line.ptr[cursor + close_len]);
        bool can_close = close_len == open_len && cursor > content;
        const bool clear_close = can_close && !word_after;
        if (clear_close && !lex_is_blank(line.ptr[cursor - 1U])) {
            TokenKind kind = TOKEN_STRONG;
            if (open_len == 1U) {
                kind = TOKEN_EMPHASIS;
            }
            lex_out_push(scanner->out, offset, cursor + open_len, kind);
            return cursor + open_len;
        }
        cursor += close_len;
    }
    return offset + open_len;
}

/**
 * lex an HTML comment body starting at from and emit its span from start.
 *
 * @param scanner mutable markdown scanner state
 * @param start inclusive span start offset
 * @param from inclusive search start offset inside the comment body
 * @return offset immediately after the closing "-->", or line end when unclosed
 */
[[nodiscard]] static u32 lex_html_comment(MdScanner* scanner, u32 start, u32 from) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    for (u32 cursor = from; cursor + 2U < count; cursor += 1U) {
        const bool dashes = line.ptr[cursor] == '-' && line.ptr[cursor + 1U] == '-';
        if (dashes && line.ptr[cursor + 2U] == '>') {
            lex_out_push(scanner->out, start, cursor + 3U, TOKEN_COMMENT);
            scanner->state.mode = MD_MODE_TEXT;
            return cursor + 3U;
        }
    }
    if (start < count) {
        lex_out_push(scanner->out, start, count, TOKEN_COMMENT);
    }
    scanner->state.mode = MD_MODE_COMMENT;
    return count;
}

/**
 * test whether line begins an HTML comment opener "<!--" at offset.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset offset of a '<' byte
 * @return true when "<!--" matches at offset
 */
[[nodiscard]] static bool starts_html_comment(ByteSlice line, u32 count, u32 offset) {
    return offset + 3U < count && line.ptr[offset + 1U] == '!' && line.ptr[offset + 2U] == '-'
           && line.ptr[offset + 3U] == '-';
}

/**
 * scan inline markdown constructs from offset to the end of the line.
 *
 * @param scanner mutable markdown scanner state
 * @param from inclusive starting byte offset
 * @param at_line_start true when offset starts the line content
 */
static void lex_inline(MdScanner* scanner, u32 from, bool at_line_start) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 cursor = from;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        u32 next = 0;
        switch (byte) {
        case '\\':
            next = cursor + 2U;
            break;
        case '`':
            next = lex_code_span(scanner, cursor);
            break;
        case '*':
        case '_':
            next = lex_emphasis(scanner, cursor);
            break;
        case '[':
            next = lex_link(scanner, cursor, cursor, at_line_start && cursor == from);
            break;
        case '!':
            if (cursor + 1U < count && line.ptr[cursor + 1U] == '[') {
                next = lex_link(scanner, cursor, cursor + 1U, false);
            }
            break;
        case '<':
            if (starts_html_comment(line, count, cursor)) {
                next = lex_html_comment(scanner, cursor, cursor + 4U);
            } else {
                next = lex_autolink(scanner, cursor);
            }
            break;
        default:
            break;
        }
        if (next > cursor) {
            cursor = next;
        } else {
            cursor += 1U;
        }
    }
}

/**
 * test whether offset is at line end or points at a blank separator byte.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset byte offset to check
 * @return true at end of line or when the byte is blank
 */
[[nodiscard]] static bool ends_marker_gap(ByteSlice line, u32 count, u32 offset) {
    if (offset == count) {
        return true;
    }
    return lex_is_blank(line.ptr[offset]);
}

/**
 * test whether byte is a markdown bullet list marker.
 *
 * @param byte byte value to classify
 * @return true for '-', '*', or '+'
 */
[[nodiscard]] static bool is_bullet_byte(u8 byte) {
    return byte == '-' || byte == '*' || byte == '+';
}

/**
 * detect a bullet or numbered list marker starting at offset.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset offset of the candidate marker
 * @return exclusive end offset of the marker, or offset when absent
 */
[[nodiscard]] static u32 list_marker_end(ByteSlice line, u32 count, u32 offset) {
    u8 byte = line.ptr[offset];
    if (is_bullet_byte(byte) && ends_marker_gap(line, count, offset + 1U)) {
        return offset + 1U;
    }
    u32 cursor = offset;
    while (cursor < count && cursor - offset < 9U) {
        if (!lex_is_digit(line.ptr[cursor])) {
            break;
        }
        cursor += 1U;
    }
    if (cursor > offset && cursor < count) {
        const u8 punct = line.ptr[cursor];
        const bool is_delim = punct == '.' || punct == ')';
        if (is_delim && ends_marker_gap(line, count, cursor + 1U)) {
            return cursor + 1U;
        }
    }
    return offset;
}

/**
 * lex one markdown line outside any open fence or multi-line HTML comment.
 *
 * @param scanner mutable markdown scanner state
 */
static void lex_text_line(MdScanner* scanner) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 offset = lex_skip_blanks(line, 0, count);
    if (offset >= count) {
        return;
    }
    u8 byte = line.ptr[offset];
    if (byte == '#') {
        u32 run = run_length(line, count, offset, '#');
        if (run <= MD_HEADING_MAX && ends_marker_gap(line, count, offset + run)) {
            lex_out_push(scanner->out, offset, count, TOKEN_HEADING);
            return;
        }
    }
    const bool is_fence = byte == '`' || byte == '~';
    if (is_fence && open_fence(scanner, offset)) {
        return;
    }
    if (is_thematic_break(line, count, offset)) {
        lex_out_push(scanner->out, offset, count, TOKEN_OPERATOR);
        return;
    }
    if (byte == '=' && has_all_of(line, count, offset, '=')) {
        lex_out_push(scanner->out, offset, count, TOKEN_HEADING);
        return;
    }
    while (offset < count && line.ptr[offset] == '>') {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        offset = lex_skip_blanks(line, offset + 1U, count);
    }
    u32 marker = offset;
    if (offset < count) {
        marker = list_marker_end(line, count, offset);
    }
    if (marker > offset) {
        lex_out_push(scanner->out, offset, marker, TOKEN_OPERATOR);
        offset = lex_skip_blanks(line, marker, count);
    }
    lex_inline(scanner, offset, marker == offset);
}

/**
 * lex one line of markdown with single-level fenced code embedding and HTML comments.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_markdown_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    MdScanner scanner = {
        .table = table,
        .line = line,
        .count = lex_content_len(line),
        .out = out,
        .state = decode_state(table, incoming),
    };
    switch (scanner.state.mode) {
    case MD_MODE_TEXT:
        lex_text_line(&scanner);
        break;
    case MD_MODE_FENCE:
        TRY(lex_fence_line(&scanner));
        break;
    case MD_MODE_COMMENT: {
        u32 end = lex_html_comment(&scanner, 0, 0);
        if (scanner.state.mode == MD_MODE_TEXT) {
            lex_inline(&scanner, end, false);
        }
        break;
    }
    }
    return intern_state(table, &scanner.state, &out->state);
}
