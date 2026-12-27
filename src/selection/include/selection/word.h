/*
 * author: Walter Linhares
 * created: 2026-10-07
 * modified: 2026-12-27
 */
#pragma once

#include "selection/scan.h"
#include "selection/selection.h"

typedef enum : u8 {
    WORD_CAT_EOL = 0,
    WORD_CAT_SPACE,
    WORD_CAT_WORD,
    WORD_CAT_PUNCT,
    WORD_CAT_OTHER,
} WordCat;

typedef enum : u8 {
    WORD_NEXT_START = 0,
    WORD_NEXT_END,
    WORD_PREV_START,
} WordTarget;

/**
 * classify a grapheme unit for word motion and text object boundaries.
 *
 * white space follows Unicode White_Space, a fixed set of punctuation, symbol, arrow, box, CJK
 * punctuation, full-width punctuation, and emoji ranges classifies as WORD_CAT_PUNCT, invalid
 * bytes and control characters classify as WORD_CAT_OTHER, and other non-ASCII characters are
 * WORD_CAT_WORD.
 *
 * @param unit decoded grapheme unit to classify
 * @return word boundary category for unit
 */
[[nodiscard]] WordCat word_category(ScanUnit unit);

/**
 * report whether a word category represents horizontal whitespace or EOL.
 *
 * @param category category to inspect
 * @return true for WORD_CAT_SPACE or WORD_CAT_EOL
 */
[[nodiscard]] bool word_cat_is_space(WordCat category);

/**
 * test whether two adjacent categories form a word boundary.
 *
 * @param left preceding category
 * @param right following category
 * @param long_word true to treat WORD and PUNCT transitions as contiguous
 * @return true when a boundary separates left and right
 */
[[nodiscard]] bool word_cat_boundary(WordCat left, WordCat right, bool long_word);

/**
 * advance a selection by count word motions over grapheme units.
 *
 * starts from the block cursor implied by selection and returns the traversed span. selections
 * already at the buffer edge in the motion direction are returned unchanged.
 *
 * @param scan non-null scanner state over the target buffer
 * @param target word motion target kind
 * @param long_word true for whitespace-delimited WORD motions
 * @param selection starting selection range
 * @param count number of word steps to perform
 * @return traversed selection span
 */
[[nodiscard]] Selection word_move(
    Scan* scan,
    WordTarget target,
    bool long_word,
    Selection selection,
    u32 count
);
