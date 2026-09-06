#pragma once

#include "core/slice.h"

#include <stddef.h>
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

bool utf8_decode_next(ByteSlice slice, size_t offset, TextToken* out);
bool utf8_decode_prev(ByteSlice slice, size_t offset, TextToken* out);
size_t utf8_encode(uint32_t codepoint, uint8_t out[static 4]);
void raw_byte_format_hex(uint8_t raw_byte, uint8_t out[static 4]);

void utf8_stream_init(Utf8StreamDecoder* dec);
void utf8_stream_reset(Utf8StreamDecoder* dec);
bool utf8_stream_next(
    Utf8StreamDecoder* dec,
    ByteSlice* chunk,
    bool is_eof,
    TextToken* out
);
