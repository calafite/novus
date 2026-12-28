/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "jsonw.h"

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

static constexpr u32 ESCAPE_CAP = 8;

/**
 * append raw bytes directly to the page list without escaping.
 */
[[nodiscard]] ExecStatus jsonw_raw(PageList* out, ByteSlice text) {
    return page_list_append(out, text);
}

/**
 * format an unsigned 64-bit integer in decimal and append it to the page list.
 */
[[nodiscard]] ExecStatus jsonw_u64(PageList* out, u64 value) {
    u8 reversed[20];
    u32 count = 0;
    do {
        reversed[count] = narrow_u8('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0);
    u8 digits[20];
    for (u32 index = 0; index < count; index += 1U) {
        digits[index] = reversed[count - 1U - index];
    }
    return page_list_append(out, slice_from_parts(digits, count));
}

/**
 * encode one control or JSON-special byte into out and return the byte count written.
 */
static u32 escape_control(u8 byte, u8 out[ESCAPE_CAP]) {
    static const u8 HEX[] = "0123456789abcdef";
    switch (byte) {
    case '\n':
        out[0] = '\\';
        out[1] = 'n';
        return 2;
    case '\r':
        out[0] = '\\';
        out[1] = 'r';
        return 2;
    case '\t':
        out[0] = '\\';
        out[1] = 't';
        return 2;
    case '"':
        out[0] = '\\';
        out[1] = '"';
        return 2;
    case '\\':
        out[0] = '\\';
        out[1] = '\\';
        return 2;
    default:
        break;
    }
    out[0] = '\\';
    out[1] = 'u';
    out[2] = '0';
    out[3] = '0';
    out[4] = HEX[byte >> 4];
    out[5] = HEX[byte & 0xFU];
    return 6;
}

/**
 * return true when a decoded token must be escaped inside a JSON string literal.
 */
static bool needs_escape(const TextToken* token) {
    if (token->is_raw_byte) {
        return true;
    }
    if (token->codepoint < 0x20U) {
        return true;
    }
    if (token->codepoint == '"') {
        return true;
    }
    return token->codepoint == '\\';
}

/**
 * stream text as a JSON string literal, replacing raw invalid UTF-8 bytes with U+FFFD.
 */
[[nodiscard]] ExecStatus jsonw_string(PageList* out, ByteSlice text) {
    ExecStatus status = page_list_append(out, SLICE_LIT("\""));
    u64 run_start = 0;
    u64 offset = 0;
    while (status == STATUS_OK && offset < text.len) {
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(text, offset, &token);
        if (!decoded) {
            break;
        }
        if (!needs_escape(&token)) {
            offset += token.byte_len;
            continue;
        }
        status = page_list_append(out, slice_sub(text, run_start, offset));
        if (status == STATUS_OK) {
            if (token.is_raw_byte) {
                static const u8 REPLACEMENT[] = "\\ufffd";
                status = page_list_append(out, slice_from_parts(REPLACEMENT, 6));
            } else {
                u8 escaped[ESCAPE_CAP];
                u32 length = escape_control(narrow_u8(token.codepoint), escaped);
                status = page_list_append(out, slice_from_parts(escaped, length));
            }
        }
        offset += token.byte_len;
        run_start = offset;
    }
    if (status == STATUS_OK) {
        status = page_list_append(out, slice_sub(text, run_start, text.len));
    }
    if (status == STATUS_OK) {
        status = page_list_append(out, SLICE_LIT("\""));
    }
    return status;
}
