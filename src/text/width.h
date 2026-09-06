#pragma once

#include "core/slice.h"
#include "text/utf8.h"

#include <stdint.h>

typedef enum : uint8_t {
    WIDTH_MODE_UNICODE = 0,
    WIDTH_MODE_LEGACY = 1,
} WidthMode;

uint8_t codepoint_width(uint32_t codepoint);
bool token_is_control(TextToken tok);
uint32_t grapheme_width(ByteSlice cluster, WidthMode mode);
