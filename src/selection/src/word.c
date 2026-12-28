/*
 * author: Walter Linhares
 * created: 2026-10-07
 * modified: 2026-12-28
 */
#include "selection/word.h"

#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"

typedef struct {
    u32 lo;
    u32 hi;
} CpRange;

static constexpr CpRange NON_WORD_RANGES[] = {
    { 0x80U, 0xA9U },       { 0xABU, 0xB1U },     { 0xB4U, 0xB4U },     { 0xB6U, 0xB8U },
    { 0xBBU, 0xBBU },       { 0xBFU, 0xBFU },     { 0xD7U, 0xD7U },     { 0xF7U, 0xF7U },
    { 0x2C2U, 0x2C5U },     { 0x2D2U, 0x2DFU },   { 0x2E5U, 0x2EBU },   { 0x2000U, 0x206FU },
    { 0x20A0U, 0x20CFU },   { 0x2190U, 0x245FU }, { 0x2500U, 0x2BFFU }, { 0x2E00U, 0x2E7FU },
    { 0x3001U, 0x3004U },   { 0x3008U, 0x3020U }, { 0x3030U, 0x3030U }, { 0x303DU, 0x303FU },
    { 0xFE10U, 0xFE1FU },   { 0xFE30U, 0xFE6FU }, { 0xFF01U, 0xFF0FU }, { 0xFF1AU, 0xFF20U },
    { 0xFF3BU, 0xFF40U },   { 0xFF5BU, 0xFF65U }, { 0xFFE0U, 0xFFEEU }, { 0xFFFDU, 0xFFFDU },
    { 0x1F000U, 0x1FAFFU },
};

typedef struct {
    Scan* scan;
    u64 position;
    bool reverse;
} UnitIter;

/**
 * test whether a codepoint is classified as Unicode White_Space.
 *
 * @param codepoint decoded Unicode scalar value
 * @return true when codepoint is whitespace
 */
[[nodiscard]] static bool is_unicode_space(u32 codepoint) {
    if (codepoint >= 0x09U && codepoint <= 0x0DU) {
        return true;
    }
    if (codepoint >= 0x2000U && codepoint <= 0x200AU) {
        return true;
    }
    switch (codepoint) {
    case ' ':
    case 0x85U:
    case 0xA0U:
    case 0x1680U:
    case 0x2028U:
    case 0x2029U:
    case 0x202FU:
    case 0x205FU:
    case 0x3000U:
        return true;
    default:
        return false;
    }
}

/**
 * test whether an ASCII codepoint belongs to the word character class.
 *
 * @param codepoint ASCII codepoint value
 * @return true for letters, digits, and underscore
 */
[[nodiscard]] static bool is_ascii_word(u32 codepoint) {
    return (codepoint >= '0' && codepoint <= '9') || (codepoint >= 'A' && codepoint <= 'Z')
           || (codepoint >= 'a' && codepoint <= 'z') || codepoint == '_';
}

/**
 * binary-search whether a non-ASCII codepoint falls inside punctuation ranges.
 *
 * @param codepoint non-ASCII codepoint value
 * @return true when codepoint is treated as punctuation
 */
[[nodiscard]] static bool is_non_word_cp(u32 codepoint) {
    u64 low = 0U;
    u64 high = static_cast(u64, sizeof(NON_WORD_RANGES) / sizeof(NON_WORD_RANGES[0]));
    while (low < high) {
        const u64 mid = low + (high - low) / 2U;
        if (codepoint > NON_WORD_RANGES[mid].hi) {
            low = mid + 1U;
        } else if (codepoint < NON_WORD_RANGES[mid].lo) {
            high = mid;
        } else {
            return true;
        }
    }
    return false;
}

/**
 * classify a grapheme unit for word motion and text object boundaries.
 *
 * @param unit decoded grapheme unit to classify
 * @return word boundary category for unit
 */
[[nodiscard]] WordCat word_category(ScanUnit unit) {
    if (unit.is_raw) {
        return WORD_CAT_OTHER;
    }
    if (scan_is_eol(unit)) {
        return WORD_CAT_EOL;
    }
    const u32 codepoint = unit.cp;
    if (is_unicode_space(codepoint)) {
        return WORD_CAT_SPACE;
    }
    if (codepoint < 0x80U) {
        if (is_ascii_word(codepoint)) {
            return WORD_CAT_WORD;
        }
        if (codepoint < 0x20U || codepoint == 0x7FU) {
            return WORD_CAT_OTHER;
        }
        return WORD_CAT_PUNCT;
    }
    if (codepoint >= 0x80U && codepoint <= 0x9FU) {
        return WORD_CAT_OTHER;
    }
    if (is_non_word_cp(codepoint)) {
        return WORD_CAT_PUNCT;
    }
    return WORD_CAT_WORD;
}

/**
 * report whether a word category represents horizontal whitespace or EOL.
 *
 * @param category category to inspect
 * @return true for WORD_CAT_SPACE or WORD_CAT_EOL
 */
[[nodiscard]] bool word_cat_is_space(WordCat category) {
    return category == WORD_CAT_SPACE || category == WORD_CAT_EOL;
}

/**
 * test whether two adjacent categories form a word boundary.
 *
 * @param left preceding category
 * @param right following category
 * @param long_word true to treat WORD and PUNCT transitions as contiguous
 * @return true when a boundary separates left and right
 */
[[nodiscard]] bool word_cat_boundary(WordCat left, WordCat right, bool long_word) {
    if (long_word) {
        const bool word_to_punct = left == WORD_CAT_WORD && right == WORD_CAT_PUNCT;
        const bool punct_to_word = left == WORD_CAT_PUNCT && right == WORD_CAT_WORD;
        if (word_to_punct || punct_to_word) {
            return false;
        }
    }
    return left != right;
}

/**
 * decode the grapheme unit immediately ahead of the iterator cursor.
 *
 * @param iter unit iterator state
 * @param out_unit non-null output receiving the decoded unit
 * @return true when a unit exists in the iterator direction
 */
[[nodiscard]] static bool iter_ahead(UnitIter* iter, ScanUnit* out_unit) {
    if (iter->reverse) {
        return scan_unit_before(iter->scan, iter->position, out_unit);
    }
    return scan_unit_at(iter->scan, iter->position, out_unit);
}

/**
 * decode the grapheme unit immediately behind the iterator cursor.
 *
 * @param iter unit iterator state
 * @param out_unit non-null output receiving the decoded unit
 * @return true when a unit exists opposite the iterator direction
 */
[[nodiscard]] static bool iter_behind(UnitIter* iter, ScanUnit* out_unit) {
    if (iter->reverse) {
        return scan_unit_at(iter->scan, iter->position, out_unit);
    }
    return scan_unit_before(iter->scan, iter->position, out_unit);
}

/**
 * advance the iterator past a decoded unit in its configured direction.
 *
 * @param iter unit iterator updated in place
 * @param unit unit just consumed
 */
static void iter_advance(UnitIter* iter, ScanUnit unit) {
    if (iter->reverse) {
        iter->position = unit.start;
    } else {
        iter->position = unit.end;
    }
}

/**
 * test whether a category transition satisfies the requested word target.
 *
 * @param target word motion target kind
 * @param long_word true for whitespace-delimited WORD motions
 * @param previous category behind the candidate boundary
 * @param next category ahead of the candidate boundary
 * @return true when the motion stops at this boundary
 */
[[nodiscard]] static bool reached_target(
    WordTarget target,
    bool long_word,
    WordCat previous,
    WordCat next
) {
    const bool boundary = word_cat_boundary(previous, next, long_word);
    switch (target) {
    case WORD_NEXT_START:
        return boundary && (next == WORD_CAT_EOL || !word_cat_is_space(next));
    case WORD_NEXT_END:
    case WORD_PREV_START:
        return boundary && (!word_cat_is_space(previous) || next == WORD_CAT_EOL);
    }
    return false;
}

/**
 * execute one word motion step from origin toward the requested target.
 *
 * @param scan active buffer scanner
 * @param target word motion target kind
 * @param long_word true for WORD motions
 * @param origin starting span for this step
 * @return resulting span after one word step
 */
[[nodiscard]] static Selection step_to_target(
    Scan* scan,
    WordTarget target,
    bool long_word,
    Selection origin
) {
    UnitIter iter = {
        .scan = scan,
        .position = origin.head,
        .reverse = target == WORD_PREV_START,
    };
    u64 anchor = origin.anchor;
    ScanUnit unit = { 0 };
    bool have_prev = false;
    WordCat previous = WORD_CAT_OTHER;
    if (iter_behind(&iter, &unit)) {
        have_prev = true;
        previous = word_category(unit);
    }
    while (iter_ahead(&iter, &unit) && word_category(unit) == WORD_CAT_EOL) {
        have_prev = true;
        previous = WORD_CAT_EOL;
        iter_advance(&iter, unit);
    }
    if (have_prev && previous == WORD_CAT_EOL) {
        anchor = iter.position;
    }
    const u64 head_start = iter.position;
    while (iter_ahead(&iter, &unit)) {
        const WordCat next = word_category(unit);
        if (!have_prev || reached_target(target, long_word, previous, next)) {
            if (iter.position == head_start) {
                anchor = iter.position;
            } else {
                break;
            }
        }
        previous = next;
        have_prev = true;
        iter_advance(&iter, unit);
    }
    return (Selection){ .anchor = anchor, .head = iter.position };
}

/**
 * advance a selection by count word motions over grapheme units.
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
) {
    const bool reverse = target == WORD_PREV_START;
    const bool at_start = reverse && selection.head == 0U;
    const bool at_end = !reverse && selection.head == scan->total;
    if (at_start || at_end) {
        return selection;
    }
    Selection span = { 0 };
    if (reverse) {
        span.anchor = selection.head;
        span.head = selection.head;
        if (selection.anchor < selection.head) {
            span.head = scan_prev_boundary(scan, selection.head);
        }
    } else if (selection.anchor < selection.head) {
        span.anchor = scan_prev_boundary(scan, selection.head);
        span.head = selection.head;
    } else {
        span.anchor = selection.head;
        span.head = scan_next_boundary(scan, selection.head);
    }
    for (u32 step = 0U; step < count; step += 1U) {
        const Selection next = step_to_target(scan, target, long_word, span);
        if (next.anchor == span.anchor && next.head == span.head) {
            break;
        }
        span = next;
    }
    return span;
}
