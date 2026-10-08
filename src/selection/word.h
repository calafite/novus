#pragma once

#include "selection/scan.h"
#include "selection/selection.h"

#include <stdint.h>

typedef enum : uint8_t {
    WORD_CAT_EOL = 0,
    WORD_CAT_SPACE,
    WORD_CAT_WORD,
    WORD_CAT_PUNCT,
    WORD_CAT_OTHER,
} WordCat;

typedef enum : uint8_t {
    WORD_NEXT_START = 0,
    WORD_NEXT_END,
    WORD_PREV_START,
} WordTarget;

/*
 * No Unicode general-category table is embedded, so non-ASCII classification is approximate:
 * white space follows Unicode White_Space, a fixed set of punctuation, symbol, arrow, box,
 * CJK-punctuation, full-width-punctuation and emoji blocks is PUNCT, every other non-ASCII
 * codepoint (letters, digits, ideographs, kana, ...) is WORD. Invalid bytes and control
 * characters are OTHER.
 */
WordCat word_category(ScanUnit unit);
bool word_cat_is_space(WordCat cat);
bool word_cat_boundary(WordCat a, WordCat b, bool long_word);

/*
 * Helix word_move over grapheme units: starts from the block cursor implied by sel, repeats
 * count times, and returns the traversed span (anchor, head). A selection already at the
 * buffer edge in the motion direction is returned unchanged.
 */
Selection word_move(Scan* s, WordTarget target, bool long_word, Selection sel, uint32_t count);
