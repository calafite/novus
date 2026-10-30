#include "text/grapheme.h"

#include "text/ucd_tables.h"
#include "text/utf8.h"

#include <assert.h>

constexpr uint8_t INCB_STATE_NONE = 0;
constexpr uint8_t INCB_STATE_CONSONANT = 1;
constexpr uint8_t INCB_STATE_LINKER = 2;

constexpr uint8_t EMOJI_STATE_NONE = 0;
constexpr uint8_t EMOJI_STATE_EXT_PICT = 1;
constexpr uint8_t EMOJI_STATE_ZWJ = 2;

static bool is_ctl_cr_lf(GraphemeBreakProp gbp) {
    return gbp == GBP_CONTROL || gbp == GBP_CR || gbp == GBP_LF;
}

static bool is_ascii_printable(uint8_t b) {
    return b >= 0x20U && b <= 0x7EU;
}

static bool is_ascii_break_after_printable(uint8_t b) {
    return is_ascii_printable(b) || b == '\n' || b == '\r' || b == '\t';
}

static bool is_ascii_non_prepend_prev(uint8_t b) {
    return b < 0x80U && b != '\r';
}

static uint64_t find_safe_anchor(ByteSlice slice, uint64_t limit) {
    assert(limit <= slice.len);
    uint64_t i = limit;
    while (i > 0) {
        uint8_t b = slice.ptr[i - 1];
        if (b == 0x0AU) {
            return i;
        }
        if (i >= 2 && is_ascii_printable(b) && is_ascii_printable(slice.ptr[i - 2])) {
            return i - 1;
        }
        i -= 1;
    }
    return 0;
}

void grapheme_state_init(GraphemeState* state) {
    assert(state != nullptr);
    *state = (GraphemeState){ 0 };
}

bool grapheme_step(GraphemeState* state, TextToken tok) {
    assert(state != nullptr);
    if (tok.is_raw_byte) {
        *state = (GraphemeState){
            .has_prev = true,
            .prev_raw = true,
        };
        return true;
    }
    UcdProps props = ucd_lookup(tok.codepoint);
    bool is_break = false;
    if (!state->has_prev || state->prev_raw) {
        is_break = true;
    } else {
        GraphemeBreakProp prev = state->prev_gbp;
        GraphemeBreakProp curr = props.gbp;
        if (prev == GBP_CR && curr == GBP_LF) {
            is_break = false;
        } else if (is_ctl_cr_lf(prev) || is_ctl_cr_lf(curr)) {
            is_break = true;
        } else if (
            prev == GBP_L
            && (curr == GBP_L || curr == GBP_V || curr == GBP_LV || curr == GBP_LVT)
        ) {
            is_break = false;
        } else if ((prev == GBP_LV || prev == GBP_V) && (curr == GBP_V || curr == GBP_T)) {
            is_break = false;
        } else if ((prev == GBP_LVT || prev == GBP_T) && curr == GBP_T) {
            is_break = false;
        } else if (curr == GBP_EXTEND || curr == GBP_ZWJ || curr == GBP_SPACING_MARK) {
            is_break = false;
        } else if (prev == GBP_PREPEND) {
            is_break = false;
        } else if (state->incb_state == INCB_STATE_LINKER && props.incb == INCB_CONSONANT) {
            is_break = false;
        } else if (state->emoji_state == EMOJI_STATE_ZWJ && props.is_extended_pictographic) {
            is_break = false;
        } else if (prev == GBP_REGIONAL_INDICATOR && curr == GBP_REGIONAL_INDICATOR) {
            is_break = !state->ri_odd;
        } else {
            is_break = true;
        }
    }

    state->has_prev = true;
    state->prev_raw = false;
    state->prev_gbp = props.gbp;

    if (is_break) {
        state->incb_state = props.incb == INCB_CONSONANT ? INCB_STATE_CONSONANT : INCB_STATE_NONE;
        state->emoji_state = props.is_extended_pictographic
            ? EMOJI_STATE_EXT_PICT
            : EMOJI_STATE_NONE;
        state->ri_odd = props.gbp == GBP_REGIONAL_INDICATOR;
    } else {
        if (props.incb == INCB_CONSONANT) {
            state->incb_state = INCB_STATE_CONSONANT;
        } else if (props.incb == INCB_LINKER) {
            if (state->incb_state != INCB_STATE_NONE) {
                state->incb_state = INCB_STATE_LINKER;
            }
        } else if (props.incb != INCB_EXTEND) {
            state->incb_state = INCB_STATE_NONE;
        }

        if (props.is_extended_pictographic) {
            state->emoji_state = EMOJI_STATE_EXT_PICT;
        } else if (props.gbp == GBP_EXTEND) {
            if (state->emoji_state != EMOJI_STATE_EXT_PICT) {
                state->emoji_state = EMOJI_STATE_NONE;
            }
        } else if (props.gbp == GBP_ZWJ) {
            state->emoji_state = state->emoji_state == EMOJI_STATE_EXT_PICT
                ? EMOJI_STATE_ZWJ
                : EMOJI_STATE_NONE;
        } else {
            state->emoji_state = EMOJI_STATE_NONE;
        }

        if (props.gbp == GBP_REGIONAL_INDICATOR) {
            state->ri_odd = !state->ri_odd;
        } else {
            state->ri_odd = false;
        }
    }

    return is_break;
}

uint64_t grapheme_next_break(ByteSlice slice, uint64_t offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset >= slice.len) {
        return slice.len;
    }
    if (is_ascii_printable(slice.ptr[offset])) {
        if (
            offset + 1ULL >= slice.len
            || is_ascii_break_after_printable(slice.ptr[offset + 1ULL])
        ) {
            return offset + 1ULL;
        }
    }
    uint64_t anchor = find_safe_anchor(slice, offset);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    uint64_t pos = anchor;
    TextToken tok = { 0 };
    while (pos < slice.len && utf8_decode_next(slice, pos, &tok)) {
        if (grapheme_step(&state, tok) && pos > offset) {
            return pos;
        }
        pos += tok.byte_len;
    }
    return slice.len;
}

uint64_t grapheme_prev_break(ByteSlice slice, uint64_t offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset == 0 || slice.len == 0) {
        return 0;
    }
    assert(offset <= slice.len);
    if (is_ascii_printable(slice.ptr[offset - 1ULL])) {
        if (offset == 1ULL || is_ascii_non_prepend_prev(slice.ptr[offset - 2ULL])) {
            return offset - 1ULL;
        }
    }
    uint64_t anchor = find_safe_anchor(slice, offset - 1);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    uint64_t pos = anchor;
    uint64_t last_break = anchor;
    TextToken tok = { 0 };
    while (pos < offset && utf8_decode_next(slice, pos, &tok)) {
        if (grapheme_step(&state, tok)) {
            last_break = pos;
        }
        pos += tok.byte_len;
    }
    return last_break;
}

uint64_t grapheme_snap_boundary_floor(ByteSlice slice, uint64_t offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset == 0 || slice.len == 0) {
        return 0;
    }
    if (offset >= slice.len) {
        return slice.len;
    }
    if (
        is_ascii_printable(slice.ptr[offset])
        && is_ascii_non_prepend_prev(slice.ptr[offset - 1ULL])
    ) {
        return offset;
    }
    uint64_t anchor = find_safe_anchor(slice, offset);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    uint64_t pos = anchor;
    uint64_t last_break = anchor;
    TextToken tok = { 0 };
    while (pos <= offset && utf8_decode_next(slice, pos, &tok)) {
        if (grapheme_step(&state, tok)) {
            last_break = pos;
        }
        if (pos + tok.byte_len > offset) {
            break;
        }
        pos += tok.byte_len;
    }
    return last_break;
}
