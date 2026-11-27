#include "lsp/jsonw.h"

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <stdint.h>

constexpr uint32_t ESCAPE_CAP = 8;

[[nodiscard]] ExecStatus jsonw_raw(PageList* out, ByteSlice text) {
    return page_list_append(out, text);
}

[[nodiscard]] ExecStatus jsonw_u64(PageList* out, uint64_t value) {
    uint8_t rev[20];
    uint32_t n = 0;
    do {
        rev[n] = u8_from_u64('0' + value % 10U);
        n += 1U;
        value /= 10U;
    } while (value > 0);
    uint8_t digits[20];
    for (uint32_t i = 0; i < n; i += 1U) {
        digits[i] = rev[n - 1U - i];
    }
    return page_list_append(out, slice_from_parts(digits, n));
}

static uint32_t escape_control(uint8_t ch, uint8_t out[ESCAPE_CAP]) {
    static const uint8_t HEX[] = "0123456789abcdef";
    switch (ch) {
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
    out[4] = HEX[ch >> 4];
    out[5] = HEX[ch & 0xFU];
    return 6;
}

[[nodiscard]] ExecStatus jsonw_string(PageList* out, ByteSlice text) {
    ExecStatus st = page_list_append(out, slice_from_cstr("\""));
    uint64_t run_start = 0;
    uint64_t off = 0;
    while (st == STATUS_OK && off < text.len) {
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(text, off, &tok);
        if (!decoded) {
            break;
        }
        bool special = tok.is_raw_byte || tok.codepoint < 0x20U || tok.codepoint == '"'
            || tok.codepoint == '\\';
        if (!special) {
            off += tok.byte_len;
            continue;
        }
        st = page_list_append(out, slice_sub(text, run_start, off));
        uint8_t esc[ESCAPE_CAP];
        uint32_t len = 0;
        if (st == STATUS_OK) {
            if (tok.is_raw_byte) {
                static const uint8_t REPLACEMENT[] = "\\ufffd";
                st = page_list_append(out, slice_from_parts(REPLACEMENT, 6));
            } else {
                len = escape_control(u8_from_u32(tok.codepoint), esc);
                st = page_list_append(out, slice_from_parts(esc, len));
            }
        }
        off += tok.byte_len;
        run_start = off;
    }
    if (st == STATUS_OK) {
        st = page_list_append(out, slice_sub(text, run_start, text.len));
    }
    if (st == STATUS_OK) {
        st = page_list_append(out, slice_from_cstr("\""));
    }
    return st;
}
