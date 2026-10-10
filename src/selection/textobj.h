#pragma once

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"

#include <stdint.h>

typedef enum : uint8_t {
    TEXTOBJ_WORD = 0,
    TEXTOBJ_LONG_WORD,
    TEXTOBJ_PARAGRAPH,
    TEXTOBJ_PAIR,
} TextObjKind;

typedef struct {
    TextObjKind kind;
    bool around;
    uint32_t count;
    uint8_t open;
    uint8_t close;
} TextObjSpec;

/*
 * Bracket and quote searches look at most this many bytes away from the cursor in each
 * direction; a pair whose delimiter lies further away is not found.
 */
constexpr uint64_t TEXTOBJ_SCAN_LIMIT = 1ULL << 20;

/*
 * Maps the key typed after `mi` / `ma` to a text object: w, W, p, any of ( ) b, [ ], { } B,
 * < >, and the quotes " ' `. Fills kind, open and close; the caller sets around and count.
 */
bool textobj_spec_from_char(uint32_t ch, TextObjSpec* out);

/* Pair delimiters named by an ASCII bracket or quote key; false for anything else. */
bool textobj_pair_for_char(uint32_t ch, uint8_t* open, uint8_t* close);

/*
 * Finds the level-th (1 = nearest) pair surrounding the cursor cell starting at cursor, using
 * plain nesting counts with no syntax awareness. A bracket under the cursor counts as the
 * innermost pair it delimits. For quotes (open == close) the level-th previous and next quote
 * are used, and a cursor on a quote is ambiguous and finds nothing. Delimiters are single
 * ASCII bytes, so scanning never needs to decode text.
 */
bool textobj_find_pair(
    Scan* s,
    uint8_t open,
    uint8_t close,
    uint64_t cursor,
    uint32_t level,
    uint64_t* out_open,
    uint64_t* out_close
);

/*
 * mi<x> / ma<x>: replaces each selection with the object around its cursor (forward). Selections
 * with no object there are left unchanged. count is the nesting level for pairs and the number
 * of words or paragraphs otherwise. An empty bracket pair selected "inside" is zero-width.
 */
[[nodiscard]] ExecStatus textobj_select(const Buffer* buf, SelectionSet* set, TextObjSpec spec);

/*
 * mm: moves each cursor to the bracket matching the ( ) [ ] { } < > under it; cursors not on a
 * bracket are left unchanged.
 */
[[nodiscard]] ExecStatus textobj_match_bracket(const Buffer* buf, SelectionSet* set, bool extend);
