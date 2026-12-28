/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-28
 */
#include "lex_toml.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_util.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 TOML_RECORD_LEN = 11;
static constexpr u32 TOML_DEPTH_MAX = 64;
static constexpr u32 TOML_QUOTE_RUN_MAX = 5;

typedef enum : u8 {
    TOML_MODE_NORMAL = 0,
    TOML_MODE_ML_BASIC,
    TOML_MODE_ML_LITERAL,
} TomlMode;

static constexpr u8 TOML_MODE_LAST = TOML_MODE_ML_LITERAL;

typedef struct {
    ByteSlice line;
    u32 count;
    LexOut* out;
    TomlMode mode;
    u32 depth;
    u64 bits;
    bool key_context;
    bool stmt_start;
} TomlScanner;

/**
 * test whether the innermost open container on the TOML nesting stack is an inline table.
 *
 * @param scanner TOML scanner state to inspect
 * @return true when depth is positive and the top stack bit is set
 */
[[nodiscard]] static bool top_is_table(const TomlScanner* scanner) {
    return scanner->depth > 0 && ((scanner->bits >> (scanner->depth - 1U)) & 1U) != 0;
}

/**
 * push a container kind bit onto the TOML nesting stack when below TOML_DEPTH_MAX.
 *
 * @param scanner mutable TOML scanner state
 * @param is_table true for an inline table, false for an array
 */
static void stack_push(TomlScanner* scanner, bool is_table) {
    if (scanner->depth >= TOML_DEPTH_MAX) {
        return;
    }
    u64 bit = static_cast(u64, 1) << scanner->depth;
    if (is_table) {
        scanner->bits |= bit;
    } else {
        scanner->bits &= ~bit;
    }
    scanner->depth += 1U;
}

/**
 * pop one open container from the TOML nesting stack when non-empty.
 *
 * @param scanner mutable TOML scanner state
 */
static void stack_pop(TomlScanner* scanner) {
    if (scanner->depth > 0) {
        scanner->depth -= 1U;
    }
}

/**
 * decode the incoming TOML line state record into scanner.
 *
 * @param table non-null state table owning the record
 * @param incoming line state handle to decode
 * @param scanner mutable TOML scanner state receiving mode and nesting bits
 */
static void decode_state(const StateTable* table, LineState incoming, TomlScanner* scanner) {
    ByteSlice record = state_table_get(table, incoming);
    if (record.len != TOML_RECORD_LEN) {
        return;
    }
    if (record.ptr[0] > TOML_MODE_LAST || record.ptr[2] > TOML_DEPTH_MAX) {
        return;
    }
    scanner->mode = static_cast(TomlMode, record.ptr[0]);
    scanner->depth = record.ptr[2];
    for (u32 byte_index = 0; byte_index < 8U; byte_index += 1U) {
        scanner->bits |= static_cast(u64, record.ptr[3U + byte_index]) << (8U * byte_index);
    }
    if (scanner->depth < TOML_DEPTH_MAX) {
        scanner->bits &= (static_cast(u64, 1) << scanner->depth) - 1U;
    }
}

/**
 * intern the outgoing TOML line state into table.
 *
 * @param table non-null state table
 * @param scanner TOML scanner state to encode
 * @param out non-null output receiving the interned line state handle
 * @return execution status from state interning
 */
[[nodiscard]] static ExecStatus intern_state(
    StateTable* table,
    const TomlScanner* scanner,
    LineState* out
) {
    *out = LINE_STATE_DEFAULT;
    if (scanner->mode == TOML_MODE_NORMAL && scanner->depth == 0) {
        return STATUS_OK;
    }
    u8 record[TOML_RECORD_LEN] = { 0 };
    record[0] = scanner->mode;
    record[2] = narrow_u8(scanner->depth);
    for (u32 byte_index = 0; byte_index < 8U; byte_index += 1U) {
        record[3U + byte_index] =
            narrow_u8(static_cast(u32, (scanner->bits >> (8U * byte_index)) & 0xFFU));
    }
    return lex_intern_record(table, record, TOML_RECORD_LEN, out);
}

/**
 * test whether byte is valid in a TOML bare key.
 *
 * @param byte byte value to classify
 * @return true for ASCII alphanumeric bytes, underscore, or hyphen
 */
[[nodiscard]] static bool is_bare_key_char(u8 byte) {
    return lex_is_alnum(byte) || byte == '_' || byte == '-';
}

/**
 * test whether byte can appear inside a TOML bare value token.
 *
 * @param byte byte value to classify
 * @return true for characters allowed in booleans, numbers, or datetimes
 */
[[nodiscard]] static bool is_value_char(u8 byte) {
    return lex_is_alnum(byte) || byte == '_' || byte == '+' || byte == '-' || byte == '.'
           || byte == ':';
}

/**
 * scan a single-line basic double-quoted TOML string from after its opening quote.
 *
 * @param scanner TOML scanner state
 * @param from inclusive offset after the opening quote
 * @return offset immediately after the closing quote, or line end when unclosed
 */
[[nodiscard]] static u32 scan_basic(const TomlScanner* scanner, u32 from) {
    u32 cursor = from;
    while (cursor < scanner->count) {
        if (scanner->line.ptr[cursor] == '\\') {
            cursor += 2U;
            continue;
        }
        if (scanner->line.ptr[cursor] == '"') {
            return cursor + 1U;
        }
        cursor += 1U;
    }
    return scanner->count;
}

/**
 * scan a single-line literal single-quoted TOML string from after its opening quote.
 *
 * @param scanner TOML scanner state
 * @param from inclusive offset after the opening quote
 * @return offset immediately after the closing quote, or line end when unclosed
 */
[[nodiscard]] static u32 scan_literal(const TomlScanner* scanner, u32 from) {
    for (u32 cursor = from; cursor < scanner->count; cursor += 1U) {
        if (scanner->line.ptr[cursor] == '\'') {
            return cursor + 1U;
        }
    }
    return scanner->count;
}

/**
 * scan a single-line basic or literal quoted TOML string starting at offset.
 *
 * @param scanner TOML scanner state
 * @param offset offset of the opening quote
 * @return offset immediately after the closing quote, or line end when unclosed
 */
[[nodiscard]] static u32 scan_quoted(const TomlScanner* scanner, u32 offset) {
    if (scanner->line.ptr[offset] == '"') {
        return scan_basic(scanner, offset + 1U);
    }
    return scan_literal(scanner, offset + 1U);
}

/**
 * test whether three consecutive quote bytes match at offset.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset starting byte offset
 * @param quote delimiter quote byte
 * @return true when three matching quotes fit starting at offset
 */
[[nodiscard]] static bool is_triple_quote(ByteSlice line, u32 count, u32 offset, u8 quote) {
    if (offset + 2U >= count || line.ptr[offset] != quote) {
        return false;
    }
    return line.ptr[offset + 1U] == quote && line.ptr[offset + 2U] == quote;
}

/**
 * locate the closing delimiter of a TOML multiline string starting at from.
 *
 * @param scanner TOML scanner state
 * @param from inclusive offset inside the multiline string body
 * @param quote delimiter quote character, either double or single quote
 * @param end non-null output receiving the exclusive end offset
 * @return true when a closing delimiter run was found on this line
 */
[[nodiscard]] static bool find_multiline_end(
    const TomlScanner* scanner,
    u32 from,
    u8 quote,
    u32* end
) {
    u32 cursor = from;
    while (cursor < scanner->count) {
        u8 byte = scanner->line.ptr[cursor];
        if (byte == '\\' && quote == '"') {
            cursor += 2U;
            continue;
        }
        if (is_triple_quote(scanner->line, scanner->count, cursor, quote)) {
            u32 run = 3;
            while (run < TOML_QUOTE_RUN_MAX && cursor + run < scanner->count) {
                if (scanner->line.ptr[cursor + run] != quote) {
                    break;
                }
                run += 1U;
            }
            *end = cursor + run;
            return true;
        }
        cursor += 1U;
    }
    *end = scanner->count;
    return false;
}

/**
 * emit a TOML multiline string span and update scanner->mode based on closure.
 *
 * @param scanner mutable TOML scanner state
 * @param start inclusive span start offset
 * @param from inclusive search start offset inside the string body
 * @param quote delimiter quote character
 * @return offset immediately after the emitted string span
 */
[[nodiscard]] static u32 lex_multiline(TomlScanner* scanner, u32 start, u32 from, u8 quote) {
    u32 end = scanner->count;
    bool closed = find_multiline_end(scanner, from, quote, &end);
    if (start < end) {
        lex_out_push(scanner->out, start, end, TOKEN_STRING);
    }
    if (closed) {
        scanner->mode = TOML_MODE_NORMAL;
    } else if (quote == '"') {
        scanner->mode = TOML_MODE_ML_BASIC;
    } else {
        scanner->mode = TOML_MODE_ML_LITERAL;
    }
    return end;
}

/**
 * test whether the ten bytes starting at offset match YYYY-MM-DD.
 *
 * @param line line byte slice with at least ten bytes remaining from offset
 * @param offset starting byte offset
 * @return true when the prefix matches a decimal date pattern
 */
[[nodiscard]] static bool is_date_prefix(ByteSlice line, u32 offset) {
    for (u32 step = 0; step < 10U; step += 1U) {
        u8 byte = line.ptr[offset + step];
        bool dash = step == 4U || step == 7U;
        if (dash) {
            if (byte != '-') {
                return false;
            }
        } else if (!lex_is_digit(byte)) {
            return false;
        }
    }
    return true;
}

/**
 * test whether cursor follows a YYYY-MM-DD prefix with a space and time digit.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset starting byte offset of the date token
 * @param cursor offset immediately after the date token
 * @return true when a space-separated time component follows
 */
[[nodiscard]] static bool has_time_tail(ByteSlice line, u32 count, u32 offset, u32 cursor) {
    if (cursor - offset != 10U || cursor + 1U >= count) {
        return false;
    }
    if (!is_date_prefix(line, offset)) {
        return false;
    }
    return line.ptr[cursor] == ' ' && lex_is_digit(line.ptr[cursor + 1U]);
}

/**
 * test whether a bare TOML value represents a number, inf, or nan.
 *
 * @param lead first byte of the value token
 * @param word full byte slice of the value token
 * @return true when the value should be styled as TOKEN_NUMBER
 */
[[nodiscard]] static bool is_numeric_bare(u8 lead, ByteSlice word) {
    if (lex_is_digit(lead) || lead == '+') {
        return true;
    }
    if (lead == '-') {
        return true;
    }
    return slice_eq(word, SLICE_LIT("inf")) || slice_eq(word, SLICE_LIT("nan"));
}

/**
 * lex a bare TOML value such as a boolean, number, inf, nan, or datetime.
 *
 * @param scanner mutable TOML scanner state
 * @param offset starting byte offset of the value
 * @return offset immediately after the bare value
 */
[[nodiscard]] static u32 lex_bare_value(TomlScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 cursor = offset;
    while (cursor < count && is_value_char(line.ptr[cursor])) {
        cursor += 1U;
    }
    if (cursor == offset) {
        return offset + 1U;
    }
    if (has_time_tail(line, count, offset, cursor)) {
        cursor += 1U;
        while (cursor < count && is_value_char(line.ptr[cursor])) {
            cursor += 1U;
        }
    }
    ByteSlice word = slice_sub(line, offset, cursor);
    u8 lead = line.ptr[offset];
    if (slice_eq(word, SLICE_LIT("true")) || slice_eq(word, SLICE_LIT("false"))) {
        lex_out_push(scanner->out, offset, cursor, TOKEN_CONSTANT);
    } else if (is_numeric_bare(lead, word)) {
        lex_out_push(scanner->out, offset, cursor, TOKEN_NUMBER);
    }
    return cursor;
}

/**
 * lex a TOML table or array-of-tables header starting at offset.
 *
 * @param scanner mutable TOML scanner state
 * @param offset offset of the opening bracket
 * @return offset immediately after the closing bracket, comment start, or line end
 */
[[nodiscard]] static u32 lex_header(TomlScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 open_len = 1U;
    if (offset + 1U < count && line.ptr[offset + 1U] == '[') {
        open_len = 2U;
    }
    lex_out_push(scanner->out, offset, offset + open_len, TOKEN_OPERATOR);
    u32 cursor = offset + open_len;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        if (byte == ']') {
            u32 close_len = 1U;
            if (open_len == 2U && cursor + 1U < count) {
                if (line.ptr[cursor + 1U] == ']') {
                    close_len = 2U;
                }
            }
            lex_out_push(scanner->out, cursor, cursor + close_len, TOKEN_OPERATOR);
            return cursor + close_len;
        }
        if (byte == '#') {
            return cursor;
        }
        if (byte == '"' || byte == '\'') {
            u32 end = scan_quoted(scanner, cursor);
            lex_out_push(scanner->out, cursor, end, TOKEN_TYPE);
            cursor = end;
        } else if (is_bare_key_char(byte)) {
            u32 end = cursor;
            while (end < count && is_bare_key_char(line.ptr[end])) {
                end += 1U;
            }
            lex_out_push(scanner->out, cursor, end, TOKEN_TYPE);
            cursor = end;
        } else {
            cursor += 1U;
        }
    }
    return count;
}

/**
 * lex a token while in TOML key context.
 *
 * @param scanner mutable TOML scanner state
 * @param offset current byte offset
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_key_token(TomlScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u8 byte = line.ptr[offset];
    if (byte == '"' || byte == '\'') {
        u32 end = scan_quoted(scanner, offset);
        lex_out_push(scanner->out, offset, end, TOKEN_PROPERTY);
        return end;
    }
    if (is_bare_key_char(byte)) {
        u32 end = offset;
        while (end < scanner->count && is_bare_key_char(line.ptr[end])) {
            end += 1U;
        }
        lex_out_push(scanner->out, offset, end, TOKEN_PROPERTY);
        return end;
    }
    if (byte == '=') {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        scanner->key_context = false;
    } else if (byte == ',') {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
    } else if (byte == '}') {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        stack_pop(scanner);
        scanner->key_context = false;
    }
    return offset + 1U;
}

/**
 * lex a quoted TOML value string, dispatching triple-quoted multiline forms.
 *
 * @param scanner mutable TOML scanner state
 * @param offset offset of the opening quote
 * @return offset immediately after the string token
 */
[[nodiscard]] static u32 lex_quoted_value(TomlScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u8 quote = line.ptr[offset];
    if (is_triple_quote(line, scanner->count, offset, quote)) {
        return lex_multiline(scanner, offset, offset + 3U, quote);
    }
    u32 end = scan_quoted(scanner, offset);
    lex_out_push(scanner->out, offset, end, TOKEN_STRING);
    return end;
}

/**
 * lex a token while in TOML value context.
 *
 * @param scanner mutable TOML scanner state
 * @param offset current byte offset
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_value_token(TomlScanner* scanner, u32 offset) {
    u8 byte = scanner->line.ptr[offset];
    switch (byte) {
    case '"':
    case '\'':
        return lex_quoted_value(scanner, offset);
    case '[':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        stack_push(scanner, false);
        return offset + 1U;
    case '{':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        stack_push(scanner, true);
        scanner->key_context = true;
        return offset + 1U;
    case ']':
    case '}':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        stack_pop(scanner);
        return offset + 1U;
    case ',':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        scanner->key_context = top_is_table(scanner);
        return offset + 1U;
    case '=':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        return offset + 1U;
    default:
        return lex_bare_value(scanner, offset);
    }
}

/**
 * lex one TOML token at offset, handling blanks, comments, and table headers.
 *
 * @param scanner mutable TOML scanner state
 * @param offset current byte offset
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_token(TomlScanner* scanner, u32 offset) {
    u8 byte = scanner->line.ptr[offset];
    if (lex_is_blank(byte)) {
        return offset + 1U;
    }
    if (byte == '#') {
        lex_out_push(scanner->out, offset, scanner->count, TOKEN_COMMENT);
        return scanner->count;
    }
    if (scanner->stmt_start) {
        scanner->stmt_start = false;
        if (byte == '[') {
            scanner->key_context = false;
            return lex_header(scanner, offset);
        }
    }
    if (scanner->key_context) {
        return lex_key_token(scanner, offset);
    }
    return lex_value_token(scanner, offset);
}

/**
 * lex one line of TOML tracking multiline strings and open array or inline table nesting.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_toml_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    TomlScanner scanner = { .line = line, .count = lex_content_len(line), .out = out };
    decode_state(table, incoming, &scanner);
    u32 offset = 0;
    scanner.stmt_start = scanner.depth == 0 && scanner.mode == TOML_MODE_NORMAL;
    scanner.key_context = scanner.depth == 0 || top_is_table(&scanner);
    if (scanner.mode != TOML_MODE_NORMAL) {
        u8 quote = '\'';
        if (scanner.mode == TOML_MODE_ML_BASIC) {
            quote = '"';
        }
        offset = lex_multiline(&scanner, 0, 0, quote);
        scanner.key_context = false;
    }
    while (offset < scanner.count) {
        offset = lex_token(&scanner, offset);
    }
    return intern_state(table, &scanner, &out->state);
}
