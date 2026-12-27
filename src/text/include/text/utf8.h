/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-27
 */

#pragma once

#include "core/slice.h"

#include <stdint.h>

typedef struct {
    uint32_t codepoint;
    uint8_t raw_byte;
    uint8_t byte_len;
    bool is_raw_byte;
} TextToken;

typedef struct {
    uint8_t pending[4];
    uint8_t pending_len;
} Utf8StreamDecoder;

/**
 * decodes the next UTF-8 codepoint or raw invalid byte starting at offset.
 *
 * @param slice source byte span.
 * @param offset byte index at which decoding begins.
 * @param out_token receives the decoded codepoint or single raw byte.
 * @return true when a token was produced, or false if offset is at or past the end.
 */
[[nodiscard]] bool utf8_decode_next(ByteSlice slice, uint64_t offset, TextToken* out_token);

/**
 * decodes the UTF-8 codepoint or raw invalid byte immediately before offset.
 *
 * @param slice source byte span.
 * @param offset exclusive end byte index at which reverse decoding begins.
 * @param out_token receives the decoded codepoint or single raw byte.
 * @return true when a token was produced, or false if offset is zero or slice is empty.
 */
[[nodiscard]] bool utf8_decode_prev(ByteSlice slice, uint64_t offset, TextToken* out_token);

/**
 * encodes one Unicode scalar value into UTF-8 bytes.
 *
 * @param codepoint scalar value to encode.
 * @param out_bytes destination buffer holding up to 4 encoded bytes.
 * @return encoded byte count in [1, 4], or 0 for surrogates and out-of-range values.
 */
[[nodiscard]] uint8_t utf8_encode(uint32_t codepoint, uint8_t out_bytes[static 4]);

/**
 * formats an invalid raw byte as a 4-byte uppercase hexadecimal escape like <FF>.
 *
 * @param raw_byte byte value to format.
 * @param out_bytes destination buffer receiving the 4 formatted bytes.
 */
void raw_byte_format_hex(uint8_t raw_byte, uint8_t out_bytes[static 4]);

/**
 * initializes a streaming UTF-8 decoder to the empty state.
 *
 * @param decoder decoder state to initialize.
 */
void utf8_stream_init(Utf8StreamDecoder* decoder);

/**
 * clears any buffered incomplete UTF-8 prefix from a streaming decoder.
 *
 * @param decoder decoder state to reset.
 */
void utf8_stream_reset(Utf8StreamDecoder* decoder);

/**
 * emits the next decoded token from buffered bytes and an incoming chunk.
 *
 * @param decoder streaming decoder carrying at most 3 pending bytes.
 * @param chunk remaining unread slice of the current input chunk, advanced as bytes are consumed.
 * @param is_eof true when no further chunks will follow, flushing incomplete prefixes as raw bytes.
 * @param out_token receives the emitted codepoint or raw byte token.
 * @return true when a token was emitted, or false when more input is needed or exhausted.
 */
[[nodiscard]] bool utf8_stream_next(
    Utf8StreamDecoder* decoder,
    ByteSlice* chunk,
    bool is_eof,
    TextToken* out_token
);
