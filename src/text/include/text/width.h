/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-27
 */

#pragma once

#include "core/slice.h"
#include "text/utf8.h"

#include <stdint.h>

typedef enum : uint8_t {
    WIDTH_MODE_UNICODE = 0,
    WIDTH_MODE_LEGACY = 1,
} WidthMode;

/**
 * returns the base terminal column width of a single Unicode codepoint.
 *
 * @param codepoint scalar value to measure.
 * @return base column width in {0, 1, 2}.
 */
[[nodiscard]] uint8_t codepoint_width(uint32_t codepoint);

/**
 * tests whether a decoded token represents a C0 or C1 control codepoint.
 *
 * @param token decoded text token to inspect.
 * @return true for valid codepoints in [0x00, 0x1F] or [0x7F, 0x9F], false for raw bytes.
 */
[[nodiscard]] bool token_is_control(TextToken token);

/**
 * computes the rendered terminal column width of one grapheme cluster.
 *
 * @param cluster byte span containing a single grapheme cluster or raw byte.
 * @param mode width calculation mode selecting Unicode emoji rules or legacy base width.
 * @return display column width, returning 0 for empty input and 4 for invalid raw bytes.
 */
[[nodiscard]] uint32_t grapheme_width(ByteSlice cluster, WidthMode mode);
