/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-27
 */

#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

typedef struct {
    u8 prev_break;
    u8 incb_state;
    u8 emoji_state;
    bool has_prev;
    bool prev_raw;
    bool ri_odd;
} GraphemeState;

/**
 * initializes an extended grapheme cluster boundary state machine.
 *
 * @param state segmentation state to initialize.
 */
void grapheme_state_init(GraphemeState* state);

/**
 * advances the grapheme cluster state machine by one decoded token.
 *
 * @param state segmentation state updated in place.
 * @param token next decoded codepoint or invalid raw byte token.
 * @return true when a grapheme cluster break occurs immediately before token.
 */
[[nodiscard]] bool grapheme_step(GraphemeState* state, TextToken token);

/**
 * finds the byte offset of the next grapheme cluster break strictly after offset.
 *
 * @param slice source byte span.
 * @param offset byte index inside slice.
 * @return byte offset of the next break, or slice.len when at or past the end.
 */
[[nodiscard]] u64 grapheme_next_break(ByteSlice slice, u64 offset);

/**
 * finds the byte offset of the previous grapheme cluster break strictly before offset.
 *
 * @param slice source byte span.
 * @param offset byte index in [0, slice.len].
 * @return byte offset of the previous break, or 0 when offset is zero or slice is empty.
 */
[[nodiscard]] u64 grapheme_prev_break(ByteSlice slice, u64 offset);

/**
 * snaps an arbitrary byte offset downward to the enclosing grapheme cluster start.
 *
 * @param slice source byte span.
 * @param offset byte index to snap downward.
 * @return byte offset of the cluster boundary at or before offset, or slice.len when past end.
 */
[[nodiscard]] u64 grapheme_snap_boundary_floor(ByteSlice slice, u64 offset);
