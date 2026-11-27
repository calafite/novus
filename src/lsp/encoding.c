#include "lsp/encoding.h"

#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <stdint.h>

constexpr uint32_t ASTRAL_MIN = 0x10000;

static uint64_t token_units(const TextToken* tok, LspEncoding enc) {
    switch (enc) {
    case LSP_ENC_UTF16:
        return !tok->is_raw_byte && tok->codepoint >= ASTRAL_MIN ? 2U : 1U;
    case LSP_ENC_UTF8:
        return tok->is_raw_byte ? LSP_RAW_BYTE_UTF8_UNITS : tok->byte_len;
    }
    return 1U;
}

uint64_t lsp_col_from_byte(ByteSlice line, uint64_t byte, LspEncoding enc) {
    uint64_t limit = min_u64(byte, line.len);
    uint64_t off = 0;
    uint64_t units = 0;
    while (off < limit) {
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(line, off, &tok);
        if (!decoded) {
            break;
        }
        units += token_units(&tok, enc);
        off += tok.byte_len;
    }
    return units;
}

uint64_t lsp_byte_from_col(ByteSlice line, uint64_t col, LspEncoding enc) {
    uint64_t off = 0;
    uint64_t units = 0;
    while (off < line.len && units < col) {
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(line, off, &tok);
        if (!decoded) {
            break;
        }
        units += token_units(&tok, enc);
        off += tok.byte_len;
    }
    return off;
}

bool lsp_encoding_from_name(ByteSlice name, LspEncoding* out) {
    if (slice_eq(name, slice_from_cstr("utf-8"))) {
        *out = LSP_ENC_UTF8;
        return true;
    }
    if (slice_eq(name, slice_from_cstr("utf-16"))) {
        *out = LSP_ENC_UTF16;
        return true;
    }
    return false;
}

ByteSlice lsp_encoding_name(LspEncoding enc) {
    switch (enc) {
    case LSP_ENC_UTF16:
        return slice_from_cstr("utf-16");
    case LSP_ENC_UTF8:
        return slice_from_cstr("utf-8");
    }
    return slice_from_cstr("utf-16");
}
