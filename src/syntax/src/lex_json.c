/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-28
 */
#include "lex_json.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_util.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u8 JSON_MODE_BLOCK = 1;
static constexpr u32 JSON_RECORD_LEN = 2;

typedef struct {
    ByteSlice line;
    u32 count;
    LexOut* out;
    bool in_block;
} JsonScanner;

/**
 * scan a block comment starting at from and emit its token span from start.
 *
 * @param scanner mutable JSON scanner state
 * @param start inclusive span start offset
 * @param from inclusive search start offset inside the comment body
 * @return offset immediately after the closing delimiter, or line end when unclosed
 */
[[nodiscard]] static u32 lex_block_comment(JsonScanner* scanner, u32 start, u32 from) {
    for (u32 cursor = from; cursor + 1U < scanner->count; cursor += 1U) {
        if (scanner->line.ptr[cursor] == '*' && scanner->line.ptr[cursor + 1U] == '/') {
            lex_out_push(scanner->out, start, cursor + 2U, TOKEN_COMMENT);
            scanner->in_block = false;
            return cursor + 2U;
        }
    }
    if (start < scanner->count) {
        lex_out_push(scanner->out, start, scanner->count, TOKEN_COMMENT);
    }
    scanner->in_block = true;
    return scanner->count;
}

/**
 * scan a double-quoted JSON string and style it as a property when followed by a colon.
 *
 * @param scanner mutable JSON scanner state
 * @param start offset of the opening double quote
 * @return offset immediately after the string token
 */
[[nodiscard]] static u32 lex_string(JsonScanner* scanner, u32 start) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 cursor = start + 1U;
    bool closed = false;
    while (cursor < count) {
        if (line.ptr[cursor] == '\\') {
            cursor += 2U;
            continue;
        }
        if (line.ptr[cursor] == '"') {
            closed = true;
            cursor += 1U;
            break;
        }
        cursor += 1U;
    }
    u32 end = min_u32(cursor, count);
    bool is_key = false;
    if (closed) {
        u32 after = lex_skip_blanks(line, end, count);
        is_key = after < count && line.ptr[after] == ':';
    }
    TokenKind kind = TOKEN_STRING;
    if (is_key) {
        kind = TOKEN_PROPERTY;
    }
    lex_out_push(scanner->out, start, end, kind);
    return end;
}

/**
 * test whether byte can continue a JSON numeric literal after its leading byte.
 *
 * @param byte byte value to classify
 * @return true for ASCII digits, decimal point, exponent marker, or sign
 */
[[nodiscard]] static bool is_number_byte(u8 byte) {
    if (lex_is_digit(byte)) {
        return true;
    }
    switch (byte) {
    case '.':
    case 'e':
    case 'E':
    case '+':
    case '-':
        return true;
    default:
        return false;
    }
}

/**
 * scan a JSON numeric literal starting at start.
 *
 * @param scanner mutable JSON scanner state
 * @param start offset of the first numeric byte
 * @return offset immediately after the number token
 */
[[nodiscard]] static u32 lex_number(JsonScanner* scanner, u32 start) {
    u32 cursor = start + 1U;
    while (cursor < scanner->count) {
        if (!is_number_byte(scanner->line.ptr[cursor])) {
            break;
        }
        cursor += 1U;
    }
    lex_out_push(scanner->out, start, cursor, TOKEN_NUMBER);
    return cursor;
}

/**
 * test whether word is a JSON constant keyword.
 *
 * @param word candidate alphabetic word slice
 * @return true for true, false, or null
 */
[[nodiscard]] static bool is_literal_word(ByteSlice word) {
    if (slice_eq(word, SLICE_LIT("true"))) {
        return true;
    }
    if (slice_eq(word, SLICE_LIT("false"))) {
        return true;
    }
    return slice_eq(word, SLICE_LIT("null"));
}

/**
 * scan an alphabetic JSON word and emit constant styling for true, false, and null.
 *
 * @param scanner mutable JSON scanner state
 * @param start offset of the first letter
 * @return offset immediately after the word
 */
[[nodiscard]] static u32 lex_word(JsonScanner* scanner, u32 start) {
    u32 cursor = start;
    while (cursor < scanner->count && lex_is_alpha(scanner->line.ptr[cursor])) {
        cursor += 1U;
    }
    ByteSlice word = slice_sub(scanner->line, start, cursor);
    if (is_literal_word(word)) {
        lex_out_push(scanner->out, start, cursor, TOKEN_CONSTANT);
    }
    return cursor;
}

/**
 * lex one JSON token beginning at offset and return the next scan offset.
 *
 * @param scanner mutable JSON scanner state
 * @param offset current byte offset strictly less than scanner->count
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_token(JsonScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u8 byte = line.ptr[offset];
    u8 next = 0;
    if (offset + 1U < scanner->count) {
        next = line.ptr[offset + 1U];
    }
    if (byte == '"') {
        return lex_string(scanner, offset);
    }
    if (byte == '/' && next == '/') {
        lex_out_push(scanner->out, offset, scanner->count, TOKEN_COMMENT);
        return scanner->count;
    }
    if (byte == '/' && next == '*') {
        return lex_block_comment(scanner, offset, offset + 2U);
    }
    switch (byte) {
    case '{':
    case '}':
    case '[':
    case ']':
    case ',':
    case ':':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        return offset + 1U;
    default:
        break;
    }
    const bool neg_digit = byte == '-' && lex_is_digit(next);
    if (lex_is_digit(byte) || neg_digit) {
        return lex_number(scanner, offset);
    }
    if (lex_is_alpha(byte)) {
        return lex_word(scanner, offset);
    }
    return offset + 1U;
}

/**
 * lex one line of JSON or JSONC using state records tracking open block comments.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_json_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    ByteSlice record = state_table_get(table, incoming);
    JsonScanner scanner = {
        .line = line,
        .count = lex_content_len(line),
        .out = out,
        .in_block = record.len == JSON_RECORD_LEN && record.ptr[0] == JSON_MODE_BLOCK,
    };
    u32 offset = 0;
    if (scanner.in_block) {
        offset = lex_block_comment(&scanner, 0, 0);
    }
    while (offset < scanner.count) {
        offset = lex_token(&scanner, offset);
    }
    out->state = LINE_STATE_DEFAULT;
    if (!scanner.in_block) {
        return STATUS_OK;
    }
    const u8 next_record[JSON_RECORD_LEN] = { JSON_MODE_BLOCK, 0 };
    return lex_intern_record(table, next_record, JSON_RECORD_LEN, &out->state);
}
