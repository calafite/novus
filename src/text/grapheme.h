#pragma once

#include "core/slice.h"
#include "text/ucd_tables.h"
#include "text/utf8.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    GraphemeBreakProp prev_gbp;
    uint8_t incb_state;
    uint8_t emoji_state;
    bool has_prev;
    bool prev_raw;
    bool ri_odd;
} GraphemeState;

void grapheme_state_init(GraphemeState* state);
bool grapheme_step(GraphemeState* state, TextToken tok);
size_t grapheme_next_break(ByteSlice slice, size_t offset);
size_t grapheme_prev_break(ByteSlice slice, size_t offset);
size_t grapheme_snap_boundary_floor(ByteSlice slice, size_t offset);
