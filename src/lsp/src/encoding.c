/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "lsp/encoding.h"

#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

static constexpr u32 ASTRAL_MIN = 0x10000;

/**
 * return the number of encoding column units occupied by one decoded token.
 */
static u64 token_units(const TextToken* token, LspEncoding encoding) {
    switch (encoding) {
    case LSP_ENC_UTF16:
        if (!token->is_raw_byte && token->codepoint >= ASTRAL_MIN) {
            return 2U;
        }
        return 1U;
    case LSP_ENC_UTF8:
        if (token->is_raw_byte) {
            return LSP_RAW_BYTE_UTF8_UNITS;
        }
        return token->byte_len;
    }
    return 1U;
}

/**
 * count LSP column units in the prefix line[0, byte).
 */
u64 lsp_col_from_byte(ByteSlice line, u64 byte, LspEncoding encoding) {
    u64 limit = min_u64(byte, line.len);
    u64 offset = 0;
    u64 units = 0;
    while (offset < limit) {
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(line, offset, &token);
        if (!decoded) {
            break;
        }
        units += token_units(&token, encoding);
        offset += token.byte_len;
    }
    return units;
}

/**
 * advance across line until column units are reached or the line ends.
 */
u64 lsp_byte_from_col(ByteSlice line, u64 column, LspEncoding encoding) {
    u64 offset = 0;
    u64 units = 0;
    while (offset < line.len && units < column) {
        TextToken token = { 0 };
        bool decoded = utf8_decode_next(line, offset, &token);
        if (!decoded) {
            break;
        }
        units += token_units(&token, encoding);
        offset += token.byte_len;
    }
    return offset;
}

/**
 * match an LSP position encoding name against supported encodings.
 */
bool lsp_encoding_from_name(ByteSlice name, LspEncoding* out) {
    if (slice_eq(name, SLICE_LIT("utf-8"))) {
        *out = LSP_ENC_UTF8;
        return true;
    }
    if (slice_eq(name, SLICE_LIT("utf-16"))) {
        *out = LSP_ENC_UTF16;
        return true;
    }
    return false;
}

/**
 * return the canonical LSP wire name for an encoding.
 */
ByteSlice lsp_encoding_name(LspEncoding encoding) {
    switch (encoding) {
    case LSP_ENC_UTF16:
        return SLICE_LIT("utf-16");
    case LSP_ENC_UTF8:
        return SLICE_LIT("utf-8");
    }
    return SLICE_LIT("utf-16");
}
