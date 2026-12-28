/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-28
 */

#include "text/grapheme.h"

#include "text/utf8.h"
#include "ucd_tables.h"

#include <assert.h>

static_assert(sizeof(GraphemeBreakProp) == sizeof(u8));

static constexpr u8 INCB_STATE_NONE = 0;
static constexpr u8 INCB_STATE_CONSONANT = 1;
static constexpr u8 INCB_STATE_LINKER = 2;

static constexpr u8 EMOJI_STATE_NONE = 0;
static constexpr u8 EMOJI_STATE_EXT_PICT = 1;
static constexpr u8 EMOJI_STATE_ZWJ = 2;

/**
 * tests whether a grapheme break property belongs to Control, CR, or LF.
 *
 * @param prop grapheme break property to test.
 * @return true for GBP_CONTROL, GBP_CR, or GBP_LF.
 */
static bool is_control_or_newline(GraphemeBreakProp prop) {
    return prop == GBP_CONTROL || prop == GBP_CR || prop == GBP_LF;
}

/**
 * tests whether a byte is a printable ASCII character.
 *
 * @param byte byte value to classify.
 * @return true when byte lies in [0x20, 0x7E].
 */
static bool is_ascii_printable(u8 byte) {
    return byte >= 0x20U && byte <= 0x7EU;
}

/**
 * tests whether an ASCII byte always forces a grapheme break after printable ASCII.
 *
 * @param byte byte following a printable ASCII byte.
 * @return true for printable ASCII, newline, carriage return, or tab.
 */
static bool is_ascii_break_after_printable(u8 byte) {
    return is_ascii_printable(byte) || byte == '\n' || byte == '\r' || byte == '\t';
}

/**
 * tests whether a preceding ASCII byte cannot be a Prepend or CR carrier.
 *
 * @param byte byte immediately preceding a candidate printable ASCII byte.
 * @return true when byte is ASCII and not carriage return.
 */
static bool is_ascii_non_prepend_prev(u8 byte) {
    return byte < 0x80U && byte != '\r';
}

/**
 * scans backward to locate a safe resynchronization boundary for grapheme segmentation.
 *
 * @param slice source byte span.
 * @param limit maximum byte offset to consider as an anchor.
 * @return byte offset guaranteed to start a fresh grapheme cluster state.
 */
static u64 find_safe_anchor(ByteSlice slice, u64 limit) {
    assert(limit <= slice.len);
    u64 cursor = limit;
    while (cursor > 0) {
        u8 byte = slice.ptr[cursor - 1];
        if (byte == 0x0AU) {
            return cursor;
        }
        if (cursor >= 2 && is_ascii_printable(byte)) {
            if (is_ascii_printable(slice.ptr[cursor - 2])) {
                return cursor - 1;
            }
        }
        cursor -= 1;
    }
    return 0;
}

/**
 * initializes an extended grapheme cluster boundary state machine.
 *
 * @param state segmentation state to initialize.
 */
void grapheme_state_init(GraphemeState* state) {
    assert(state != nullptr);
    *state = (GraphemeState){ 0 };
}

/**
 * tests whether a grapheme break property continues a Hangul leading jamo without breaking.
 *
 * @param prop grapheme break property following GBP_L.
 * @return true for GBP_L, GBP_V, GBP_LV, or GBP_LVT.
 */
static bool is_hangul_after_l(GraphemeBreakProp prop) {
    if (prop == GBP_L || prop == GBP_V) {
        return true;
    }
    return prop == GBP_LV || prop == GBP_LVT;
}

/**
 * evaluates the UAX #29 grapheme cluster break rules between state and props.
 *
 * @param state current segmentation state prior to the token.
 * @param props unicode properties of the incoming codepoint.
 * @return true when a cluster break precedes the incoming codepoint.
 */
static bool should_break_before(const GraphemeState* state, UcdProps props) {
    if (!state->has_prev || state->prev_raw) {
        return true;
    }
    GraphemeBreakProp previous = static_cast(GraphemeBreakProp, state->prev_break);
    GraphemeBreakProp current = props.gbp;
    if (previous == GBP_CR && current == GBP_LF) {
        return false;
    }
    if (is_control_or_newline(previous) || is_control_or_newline(current)) {
        return true;
    }
    if (previous == GBP_L && is_hangul_after_l(current)) {
        return false;
    }
    bool is_lv_or_v = previous == GBP_LV || previous == GBP_V;
    bool is_v_or_t = current == GBP_V || current == GBP_T;
    if (is_lv_or_v && is_v_or_t) {
        return false;
    }
    bool is_lvt_or_t = previous == GBP_LVT || previous == GBP_T;
    if (is_lvt_or_t && current == GBP_T) {
        return false;
    }
    bool is_extending = current == GBP_EXTEND || current == GBP_ZWJ;
    bool is_attached = current == GBP_SPACING_MARK || previous == GBP_PREPEND;
    if (is_extending || is_attached) {
        return false;
    }
    if (state->incb_state == INCB_STATE_LINKER && props.incb == INCB_CONSONANT) {
        return false;
    }
    if (state->emoji_state == EMOJI_STATE_ZWJ && props.is_extended_pictographic) {
        return false;
    }
    if (previous == GBP_REGIONAL_INDICATOR && current == GBP_REGIONAL_INDICATOR) {
        return !state->ri_odd;
    }
    return true;
}

/**
 * updates the Indic conjunct break state when extending an existing cluster.
 *
 * @param state segmentation state updated in place.
 * @param props unicode properties of the incoming codepoint.
 */
static void update_incb_state(GraphemeState* state, UcdProps props) {
    if (props.incb == INCB_CONSONANT) {
        state->incb_state = INCB_STATE_CONSONANT;
    } else if (props.incb == INCB_LINKER) {
        if (state->incb_state != INCB_STATE_NONE) {
            state->incb_state = INCB_STATE_LINKER;
        }
    } else if (props.incb != INCB_EXTEND) {
        state->incb_state = INCB_STATE_NONE;
    }
}

/**
 * updates the extended pictographic ZWJ sequence state when extending an existing cluster.
 *
 * @param state segmentation state updated in place.
 * @param props unicode properties of the incoming codepoint.
 */
static void update_emoji_state(GraphemeState* state, UcdProps props) {
    if (props.is_extended_pictographic) {
        state->emoji_state = EMOJI_STATE_EXT_PICT;
    } else if (props.gbp == GBP_EXTEND) {
        if (state->emoji_state != EMOJI_STATE_EXT_PICT) {
            state->emoji_state = EMOJI_STATE_NONE;
        }
    } else if (props.gbp == GBP_ZWJ) {
        if (state->emoji_state == EMOJI_STATE_EXT_PICT) {
            state->emoji_state = EMOJI_STATE_ZWJ;
        } else {
            state->emoji_state = EMOJI_STATE_NONE;
        }
    } else {
        state->emoji_state = EMOJI_STATE_NONE;
    }
}

/**
 * advances the grapheme cluster state machine by one decoded token.
 *
 * @param state segmentation state updated in place.
 * @param token next decoded codepoint or invalid raw byte token.
 * @return true when a grapheme cluster break occurs immediately before token.
 */
[[nodiscard]] bool grapheme_step(GraphemeState* state, TextToken token) {
    assert(state != nullptr);
    if (token.is_raw_byte) {
        *state = (GraphemeState){
            .has_prev = true,
            .prev_raw = true,
        };
        return true;
    }
    UcdProps props = ucd_lookup(token.codepoint);
    bool is_break = should_break_before(state, props);
    state->has_prev = true;
    state->prev_raw = false;
    state->prev_break = static_cast(u8, props.gbp);
    if (is_break) {
        state->incb_state = INCB_STATE_NONE;
        if (props.incb == INCB_CONSONANT) {
            state->incb_state = INCB_STATE_CONSONANT;
        }
        state->emoji_state = EMOJI_STATE_NONE;
        if (props.is_extended_pictographic) {
            state->emoji_state = EMOJI_STATE_EXT_PICT;
        }
        state->ri_odd = props.gbp == GBP_REGIONAL_INDICATOR;
        return true;
    }
    update_incb_state(state, props);
    update_emoji_state(state, props);
    if (props.gbp == GBP_REGIONAL_INDICATOR) {
        state->ri_odd = !state->ri_odd;
    } else {
        state->ri_odd = false;
    }
    return false;
}

/**
 * finds the byte offset of the next grapheme cluster break strictly after offset.
 *
 * @param slice source byte span.
 * @param offset byte index inside slice.
 * @return byte offset of the next break, or slice.len when at or past the end.
 */
[[nodiscard]] u64 grapheme_next_break(ByteSlice slice, u64 offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset >= slice.len) {
        return slice.len;
    }
    if (is_ascii_printable(slice.ptr[offset])) {
        if (offset + 1ULL >= slice.len) {
            return offset + 1ULL;
        }
        if (is_ascii_break_after_printable(slice.ptr[offset + 1ULL])) {
            return offset + 1ULL;
        }
    }
    u64 anchor = find_safe_anchor(slice, offset);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    u64 cursor = anchor;
    TextToken token = { 0 };
    while (cursor < slice.len && utf8_decode_next(slice, cursor, &token)) {
        if (grapheme_step(&state, token) && cursor > offset) {
            return cursor;
        }
        cursor += token.byte_len;
    }
    return slice.len;
}

/**
 * finds the byte offset of the previous grapheme cluster break strictly before offset.
 *
 * @param slice source byte span.
 * @param offset byte index in [0, slice.len].
 * @return byte offset of the previous break, or 0 when offset is zero or slice is empty.
 */
[[nodiscard]] u64 grapheme_prev_break(ByteSlice slice, u64 offset) {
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
    u64 anchor = find_safe_anchor(slice, offset - 1);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    u64 cursor = anchor;
    u64 last_break = anchor;
    TextToken token = { 0 };
    while (cursor < offset && utf8_decode_next(slice, cursor, &token)) {
        if (grapheme_step(&state, token)) {
            last_break = cursor;
        }
        cursor += token.byte_len;
    }
    return last_break;
}

/**
 * snaps an arbitrary byte offset downward to the enclosing grapheme cluster start.
 *
 * @param slice source byte span.
 * @param offset byte index to snap downward.
 * @return byte offset of the cluster boundary at or before offset, or slice.len when past end.
 */
[[nodiscard]] u64 grapheme_snap_floor(ByteSlice slice, u64 offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset == 0 || slice.len == 0) {
        return 0;
    }
    if (offset >= slice.len) {
        return slice.len;
    }
    if (is_ascii_printable(slice.ptr[offset])) {
        if (is_ascii_non_prepend_prev(slice.ptr[offset - 1ULL])) {
            return offset;
        }
    }
    u64 anchor = find_safe_anchor(slice, offset);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    u64 cursor = anchor;
    u64 last_break = anchor;
    TextToken token = { 0 };
    while (cursor <= offset && utf8_decode_next(slice, cursor, &token)) {
        if (grapheme_step(&state, token)) {
            last_break = cursor;
        }
        if (cursor + token.byte_len > offset) {
            break;
        }
        cursor += token.byte_len;
    }
    return last_break;
}
