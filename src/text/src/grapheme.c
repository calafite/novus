/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-27
 */

#include "text/grapheme.h"

#include "text/utf8.h"
#include "ucd_tables.h"

#include <assert.h>

static_assert(sizeof(GraphemeBreakProp) == sizeof(uint8_t));

constexpr uint8_t INCB_STATE_NONE = 0;
constexpr uint8_t INCB_STATE_CONSONANT = 1;
constexpr uint8_t INCB_STATE_LINKER = 2;

constexpr uint8_t EMOJI_STATE_NONE = 0;
constexpr uint8_t EMOJI_STATE_EXT_PICT = 1;
constexpr uint8_t EMOJI_STATE_ZWJ = 2;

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
static bool is_ascii_printable(uint8_t byte) {
    return byte >= 0x20U && byte <= 0x7EU;
}

/**
 * tests whether an ASCII byte always forces a grapheme break after printable ASCII.
 *
 * @param byte byte following a printable ASCII byte.
 * @return true for printable ASCII, newline, carriage return, or tab.
 */
static bool is_ascii_break_after_printable(uint8_t byte) {
    return is_ascii_printable(byte) || byte == '\n' || byte == '\r' || byte == '\t';
}

/**
 * tests whether a preceding ASCII byte cannot be a Prepend or CR carrier.
 *
 * @param byte byte immediately preceding a candidate printable ASCII byte.
 * @return true when byte is ASCII and not carriage return.
 */
static bool is_ascii_non_prepend_prev(uint8_t byte) {
    return byte < 0x80U && byte != '\r';
}

/**
 * scans backward to locate a safe resynchronization boundary for grapheme segmentation.
 *
 * @param slice source byte span.
 * @param limit maximum byte offset to consider as an anchor.
 * @return byte offset guaranteed to start a fresh grapheme cluster state.
 */
static uint64_t find_safe_anchor(ByteSlice slice, uint64_t limit) {
    assert(limit <= slice.len);
    uint64_t cursor = limit;
    while (cursor > 0) {
        uint8_t byte = slice.ptr[cursor - 1];
        if (byte == 0x0AU) {
            return cursor;
        }
        if (cursor >= 2 && is_ascii_printable(byte) && is_ascii_printable(slice.ptr[cursor - 2])) {
            return cursor - 1;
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
    bool is_break = false;
    if (!state->has_prev || state->prev_raw) {
        is_break = true;
    } else {
        GraphemeBreakProp previous = (GraphemeBreakProp)state->prev_break;
        GraphemeBreakProp current = props.gbp;
        if (previous == GBP_CR && current == GBP_LF) {
            is_break = false;
        } else if (is_control_or_newline(previous) || is_control_or_newline(current)) {
            is_break = true;
        } else if (previous == GBP_L
                   && (current == GBP_L || current == GBP_V || current == GBP_LV
                       || current == GBP_LVT)) {
            is_break = false;
        } else if ((previous == GBP_LV || previous == GBP_V)
                   && (current == GBP_V || current == GBP_T)) {
            is_break = false;
        } else if ((previous == GBP_LVT || previous == GBP_T) && current == GBP_T) {
            is_break = false;
        } else if (current == GBP_EXTEND || current == GBP_ZWJ || current == GBP_SPACING_MARK) {
            is_break = false;
        } else if (previous == GBP_PREPEND) {
            is_break = false;
        } else if (state->incb_state == INCB_STATE_LINKER && props.incb == INCB_CONSONANT) {
            is_break = false;
        } else if (state->emoji_state == EMOJI_STATE_ZWJ && props.is_extended_pictographic) {
            is_break = false;
        } else if (previous == GBP_REGIONAL_INDICATOR && current == GBP_REGIONAL_INDICATOR) {
            is_break = !state->ri_odd;
        } else {
            is_break = true;
        }
    }

    state->has_prev = true;
    state->prev_raw = false;
    state->prev_break = (uint8_t)props.gbp;

    if (is_break) {
        state->incb_state = props.incb == INCB_CONSONANT ? INCB_STATE_CONSONANT : INCB_STATE_NONE;
        state->emoji_state =
            props.is_extended_pictographic ? EMOJI_STATE_EXT_PICT : EMOJI_STATE_NONE;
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
            state->emoji_state =
                state->emoji_state == EMOJI_STATE_EXT_PICT ? EMOJI_STATE_ZWJ : EMOJI_STATE_NONE;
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

/**
 * finds the byte offset of the next grapheme cluster break strictly after offset.
 *
 * @param slice source byte span.
 * @param offset byte index inside slice.
 * @return byte offset of the next break, or slice.len when at or past the end.
 */
[[nodiscard]] uint64_t grapheme_next_break(ByteSlice slice, uint64_t offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset >= slice.len) {
        return slice.len;
    }
    if (is_ascii_printable(slice.ptr[offset])) {
        if (offset + 1ULL >= slice.len
            || is_ascii_break_after_printable(slice.ptr[offset + 1ULL])) {
            return offset + 1ULL;
        }
    }
    uint64_t anchor = find_safe_anchor(slice, offset);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    uint64_t cursor = anchor;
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
[[nodiscard]] uint64_t grapheme_prev_break(ByteSlice slice, uint64_t offset) {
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
    uint64_t cursor = anchor;
    uint64_t last_break = anchor;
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
[[nodiscard]] uint64_t grapheme_snap_boundary_floor(ByteSlice slice, uint64_t offset) {
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset == 0 || slice.len == 0) {
        return 0;
    }
    if (offset >= slice.len) {
        return slice.len;
    }
    if (is_ascii_printable(slice.ptr[offset])
        && is_ascii_non_prepend_prev(slice.ptr[offset - 1ULL])) {
        return offset;
    }
    uint64_t anchor = find_safe_anchor(slice, offset);
    GraphemeState state = { 0 };
    grapheme_state_init(&state);
    uint64_t cursor = anchor;
    uint64_t last_break = anchor;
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
