/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-28
 */

#include "text/width.h"

#include "text/utf8.h"
#include "ucd_tables.h"

#include <assert.h>

static constexpr u32 CP_ZWJ = 0x200DU;
static constexpr u32 CP_VS15 = 0xFE0EU;
static constexpr u32 CP_VS16 = 0xFE0FU;

/**
 * returns the base terminal column width of a single Unicode codepoint.
 *
 * @param codepoint scalar value to measure.
 * @return base column width in {0, 1, 2}.
 */
[[nodiscard]] u8 codepoint_width(u32 codepoint) {
    return ucd_lookup(codepoint).base_width;
}

/**
 * tests whether a decoded token represents a C0 or C1 control codepoint.
 *
 * @param token decoded text token to inspect.
 * @return true for valid codepoints in [0x00, 0x1F] or [0x7F, 0x9F], false for raw bytes.
 */
[[nodiscard]] bool token_is_control(TextToken token) {
    if (token.is_raw_byte) {
        return false;
    }
    return token.codepoint <= 0x1FU || (token.codepoint >= 0x7FU && token.codepoint <= 0x9FU);
}

/**
 * computes the rendered terminal column width of one grapheme cluster.
 *
 * @param cluster byte span containing a single grapheme cluster or raw byte.
 * @param mode width calculation mode selecting Unicode emoji rules or legacy base width.
 * @return display column width, returning 0 for empty input and 4 for invalid raw bytes.
 */
[[nodiscard]] u32 grapheme_width(ByteSlice cluster, WidthMode mode) {
    assert(cluster.ptr != nullptr || cluster.len == 0);
    if (cluster.len == 0) {
        return 0;
    }
    TextToken token = { 0 };
    if (!utf8_decode_next(cluster, 0, &token)) {
        return 0;
    }
    if (token.is_raw_byte) {
        return 4;
    }
    UcdProps first_props = ucd_lookup(token.codepoint);
    if (mode == WIDTH_MODE_LEGACY) {
        return first_props.base_width;
    }
    bool has_zwj = false;
    bool has_vs15 = false;
    bool has_vs16 = false;
    bool has_ext_pict = first_props.is_extended_pictographic;
    u32 ri_count = 0U;
    if (first_props.gbp == GBP_REGIONAL_INDICATOR) {
        ri_count = 1U;
    }
    u32 max_width = first_props.base_width;
    u64 cursor = token.byte_len;
    while (cursor < cluster.len && utf8_decode_next(cluster, cursor, &token)) {
        if (!token.is_raw_byte) {
            if (token.codepoint == CP_ZWJ) {
                has_zwj = true;
            } else if (token.codepoint == CP_VS15) {
                has_vs15 = true;
            } else if (token.codepoint == CP_VS16) {
                has_vs16 = true;
            }
            UcdProps props = ucd_lookup(token.codepoint);
            if (props.gbp == GBP_REGIONAL_INDICATOR) {
                ri_count += 1U;
            }
            if (props.is_extended_pictographic) {
                has_ext_pict = true;
            }
            if (static_cast(u32, props.base_width) > max_width) {
                max_width = props.base_width;
            }
        }
        cursor += token.byte_len;
    }
    if (ri_count >= 2U) {
        return 2U;
    }
    if (has_zwj && has_ext_pict) {
        return 2U;
    }
    if (has_vs16 && has_ext_pict) {
        return 2U;
    }
    bool emoji_like = has_ext_pict || first_props.has_emoji_presentation;
    if (has_vs15 && emoji_like) {
        return 1U;
    }
    return max_width;
}
