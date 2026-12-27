/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"

/**
 * test whether byte is an ASCII decimal digit.
 *
 * @param byte byte value to classify
 * @return true when byte lies in '0' through '9'
 */
[[nodiscard]] static inline bool lex_is_digit(u8 byte) {
    return byte >= '0' && byte <= '9';
}

/**
 * test whether byte is an ASCII letter.
 *
 * @param byte byte value to classify
 * @return true when byte lies in 'a'..'z' or 'A'..'Z'
 */
[[nodiscard]] static inline bool lex_is_alpha(u8 byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
}

/**
 * test whether byte is an ASCII letter or decimal digit.
 *
 * @param byte byte value to classify
 * @return true when byte is alphanumeric in ASCII
 */
[[nodiscard]] static inline bool lex_is_alnum(u8 byte) {
    return lex_is_alpha(byte) || lex_is_digit(byte);
}

/**
 * test whether byte is an ASCII hexadecimal digit.
 *
 * @param byte byte value to classify
 * @return true when byte lies in '0'..'9', 'a'..'f', or 'A'..'F'
 */
[[nodiscard]] static inline bool lex_is_hex_digit(u8 byte) {
    return lex_is_digit(byte) || (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F');
}

/**
 * test whether byte is horizontal or line-local blank whitespace.
 *
 * @param byte byte value to classify
 * @return true for space, tab, CR, form feed, or vertical tab
 */
[[nodiscard]] static inline bool lex_is_blank(u8 byte) {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\f' || byte == '\v';
}

/**
 * compute line length excluding one trailing CR so CRLF files never style the CR.
 *
 * @param line line byte slice bounded by LEX_LINE_MAX
 * @return effective content length in bytes
 */
[[nodiscard]] static inline u32 lex_content_len(ByteSlice line) {
    u32 count = narrow_u32(line.len);
    if (count > 0 && line.ptr[count - 1U] == '\r') {
        return count - 1U;
    }
    return count;
}

/**
 * advance past contiguous blank bytes in line within the requested range.
 *
 * @param line line byte slice
 * @param from inclusive starting byte offset
 * @param end exclusive ending byte offset
 * @return offset of the first non-blank byte, or end when none exists
 */
[[nodiscard]] static inline u32 lex_skip_blanks(ByteSlice line, u32 from, u32 end) {
    u32 index = from;
    while (index < end && lex_is_blank(line.ptr[index])) {
        index += 1U;
    }
    return index;
}

/**
 * intern a state record, degrading overflow to the default line state.
 *
 * @param table non-null state table owning the interned record
 * @param record pointer to the encoded state bytes
 * @param length byte count of record
 * @param out non-null output receiving the interned line state handle
 * @return execution status; STATUS_OK on success or overflow fallback, or STATUS_ERR_OOM
 */
[[nodiscard]] static inline ExecStatus lex_intern_record(
    StateTable* table,
    const u8* record,
    u64 length,
    LineState* out
) {
    ExecStatus status = state_table_intern(table, slice_from_parts(record, length), out);
    if (status == STATUS_ERR_OVERFLOW) {
        *out = LINE_STATE_DEFAULT;
        return STATUS_OK;
    }
    return status;
}
