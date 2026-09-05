#pragma once

#include <stdint.h>

typedef enum : uint8_t {
    GBP_OTHER = 0,
    GBP_CR,
    GBP_LF,
    GBP_CONTROL,
    GBP_EXTEND,
    GBP_ZWJ,
    GBP_REGIONAL_INDICATOR,
    GBP_PREPEND,
    GBP_SPACING_MARK,
    GBP_L,
    GBP_V,
    GBP_T,
    GBP_LV,
    GBP_LVT,
} GraphemeBreakProp;

typedef enum : uint8_t {
    INCB_NONE = 0,
    INCB_CONSONANT,
    INCB_EXTEND,
    INCB_LINKER,
} IncbProp;

typedef struct {
    GraphemeBreakProp gbp;
    IncbProp incb;
    uint8_t base_width;
    bool is_extended_pictographic;
    bool has_emoji_presentation;
} UcdProps;

UcdProps ucd_lookup(uint32_t codepoint);
