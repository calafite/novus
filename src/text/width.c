#include "text/width.h"

#include "text/ucd_tables.h"
#include "text/utf8.h"

#include <assert.h>

constexpr uint32_t CP_ZWJ = 0x200DU;
constexpr uint32_t CP_VS15 = 0xFE0EU;
constexpr uint32_t CP_VS16 = 0xFE0FU;

uint8_t codepoint_width(uint32_t codepoint) {
    return ucd_lookup(codepoint).base_width;
}

bool token_is_control(TextToken tok) {
    if (tok.is_raw_byte) {
        return false;
    }
    return tok.codepoint <= 0x1FU || (tok.codepoint >= 0x7FU && tok.codepoint <= 0x9FU);
}

uint32_t grapheme_width(ByteSlice cluster, WidthMode mode) {
    assert(cluster.ptr != nullptr || cluster.len == 0);
    if (cluster.len == 0) {
        return 0;
    }
    TextToken tok = { 0 };
    if (!utf8_decode_next(cluster, 0, &tok)) {
        return 0;
    }
    if (tok.is_raw_byte) {
        return 4;
    }
    UcdProps first_props = ucd_lookup(tok.codepoint);
    if (mode == WIDTH_MODE_LEGACY) {
        return first_props.base_width;
    }
    bool has_zwj = false;
    bool has_vs15 = false;
    bool has_vs16 = false;
    bool has_ext_pict = first_props.is_extended_pictographic;
    uint32_t ri_count = first_props.gbp == GBP_REGIONAL_INDICATOR ? 1U : 0U;
    uint32_t max_w = first_props.base_width;
    uint64_t pos = tok.byte_len;
    while (pos < cluster.len && utf8_decode_next(cluster, pos, &tok)) {
        if (!tok.is_raw_byte) {
            if (tok.codepoint == CP_ZWJ) {
                has_zwj = true;
            } else if (tok.codepoint == CP_VS15) {
                has_vs15 = true;
            } else if (tok.codepoint == CP_VS16) {
                has_vs16 = true;
            }
            UcdProps p = ucd_lookup(tok.codepoint);
            if (p.gbp == GBP_REGIONAL_INDICATOR) {
                ri_count += 1U;
            }
            if (p.is_extended_pictographic) {
                has_ext_pict = true;
            }
            if ((uint32_t)p.base_width > max_w) {
                max_w = p.base_width;
            }
        }
        pos += tok.byte_len;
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
    if (has_vs15 && (has_ext_pict || first_props.has_emoji_presentation)) {
        return 1U;
    }
    return max_w;
}
