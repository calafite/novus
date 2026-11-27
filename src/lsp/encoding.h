#pragma once

#include "core/slice.h"

#include <stdint.h>

/*
 * Columns of a language server position. UTF-16 counts code units: an astral scalar is two and
 * a raw <XX> byte one. UTF-8 counts bytes, except that a raw byte is sent to the server as the
 * three-byte U+FFFD and so counts three; text without invalid bytes therefore maps column to
 * byte offset directly.
 */
typedef enum : uint8_t {
    LSP_ENC_UTF16 = 0,
    LSP_ENC_UTF8,
} LspEncoding;

constexpr uint64_t LSP_RAW_BYTE_UTF8_UNITS = 3;

/* Units of line[0, byte); a byte inside a scalar counts only scalars that start before it. */
uint64_t lsp_col_from_byte(ByteSlice line, uint64_t byte, LspEncoding enc);

/* Byte offset of the first scalar boundary at or after col units, clamped to the line length. */
uint64_t lsp_byte_from_col(ByteSlice line, uint64_t col, LspEncoding enc);

bool lsp_encoding_from_name(ByteSlice name, LspEncoding* out);
ByteSlice lsp_encoding_name(LspEncoding enc);
