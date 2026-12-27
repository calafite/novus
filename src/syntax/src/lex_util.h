/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"

#include <stdint.h>

static inline bool lex_is_digit(uint8_t c) {
    return c >= '0' && c <= '9';
}

static inline bool lex_is_alpha(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static inline bool lex_is_alnum(uint8_t c) {
    return lex_is_alpha(c) || lex_is_digit(c);
}

static inline bool lex_is_hex_digit(uint8_t c) {
    return lex_is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static inline bool lex_is_blank(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

/* The line length without one trailing CR, so CRLF files never style the CR. */
static inline uint32_t lex_content_len(ByteSlice line) {
    uint32_t n = u32_from_u64(line.len);
    if (n > 0 && line.ptr[n - 1U] == '\r') {
        return n - 1U;
    }
    return n;
}

static inline uint32_t lex_skip_blanks(ByteSlice line, uint32_t from, uint32_t end) {
    uint32_t i = from;
    while (i < end && lex_is_blank(line.ptr[i])) {
        i += 1U;
    }
    return i;
}

/* An outgoing record that does not intern (too long, table full) degrades to the default. */
[[nodiscard]] static inline ExecStatus lex_intern_record(
    StateTable* table,
    const uint8_t* record,
    uint64_t len,
    LineState* out
) {
    ExecStatus status = state_table_intern(table, slice_from_parts(record, len), out);
    if (status == STATUS_ERR_OVERFLOW) {
        *out = LINE_STATE_DEFAULT;
        return STATUS_OK;
    }
    return status;
}
