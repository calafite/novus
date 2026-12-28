/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

typedef enum : u8 {
    LSP_ENC_UTF16 = 0,
    LSP_ENC_UTF8,
} LspEncoding;

constexpr u64 LSP_RAW_BYTE_UTF8_UNITS = 3;

/**
 * convert a byte offset on a line into LSP column units.
 *
 * utf-16 counts code units (astral scalars as two, raw bytes as one); utf-8 counts bytes
 * with raw bytes expanded to three units for U+FFFD. a byte inside a scalar counts only
 * scalars that start before it.
 */
u64 lsp_col_from_byte(ByteSlice line, u64 byte, LspEncoding encoding);

/**
 * convert LSP column units on a line into a scalar-aligned byte offset.
 *
 * returns the first scalar boundary at or after column units, clamped to line length.
 */
u64 lsp_byte_from_col(ByteSlice line, u64 column, LspEncoding encoding);

/**
 * parse an LSP position encoding name into its enum value.
 *
 * returns false without modifying output when name is unsupported.
 */
bool lsp_encoding_from_name(ByteSlice name, LspEncoding* out);

/**
 * return the protocol name string for an encoding value.
 */
ByteSlice lsp_encoding_name(LspEncoding encoding);
