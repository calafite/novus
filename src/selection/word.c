#include "selection/word.h"

#include "selection/scan.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
    uint32_t lo;
    uint32_t hi;
} CpRange;

constexpr CpRange NON_WORD_RANGES[] = {
    { 0x80, 0xA9 },       { 0xAB, 0xB1 },       { 0xB4, 0xB4 },       { 0xB6, 0xB8 },
    { 0xBB, 0xBB },       { 0xBF, 0xBF },       { 0xD7, 0xD7 },       { 0xF7, 0xF7 },
    { 0x2C2, 0x2C5 },     { 0x2D2, 0x2DF },     { 0x2E5, 0x2EB },     { 0x2000, 0x206F },
    { 0x20A0, 0x20CF },   { 0x2190, 0x245F },   { 0x2500, 0x2BFF },   { 0x2E00, 0x2E7F },
    { 0x3001, 0x3004 },   { 0x3008, 0x3020 },   { 0x3030, 0x3030 },   { 0x303D, 0x303F },
    { 0xFE10, 0xFE1F },   { 0xFE30, 0xFE6F },   { 0xFF01, 0xFF0F },   { 0xFF1A, 0xFF20 },
    { 0xFF3B, 0xFF40 },   { 0xFF5B, 0xFF65 },   { 0xFFE0, 0xFFEE },   { 0xFFFD, 0xFFFD },
    { 0x1F000, 0x1FAFF },
};

static bool is_unicode_space(uint32_t cp) {
    if (cp == ' ' || (cp >= 0x09 && cp <= 0x0D)) {
        return true;
    }
    return cp == 0x85 || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

static bool is_ascii_word(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
           cp == '_';
}

static bool is_non_word_cp(uint32_t cp) {
    uint64_t lo = 0;
    uint64_t hi = sizeof(NON_WORD_RANGES) / sizeof(NON_WORD_RANGES[0]);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (cp > NON_WORD_RANGES[mid].hi) {
            lo = mid + 1;
        } else if (cp < NON_WORD_RANGES[mid].lo) {
            hi = mid;
        } else {
            return true;
        }
    }
    return false;
}

WordCat word_category(ScanUnit unit) {
    if (unit.is_raw) {
        return WORD_CAT_OTHER;
    }
    if (scan_unit_is_eol(unit)) {
        return WORD_CAT_EOL;
    }
    uint32_t cp = unit.cp;
    if (is_unicode_space(cp)) {
        return WORD_CAT_SPACE;
    }
    if (cp < 0x80) {
        if (is_ascii_word(cp)) {
            return WORD_CAT_WORD;
        }
        return (cp < 0x20 || cp == 0x7F) ? WORD_CAT_OTHER : WORD_CAT_PUNCT;
    }
    if (cp >= 0x80 && cp <= 0x9F) {
        return WORD_CAT_OTHER;
    }
    return is_non_word_cp(cp) ? WORD_CAT_PUNCT : WORD_CAT_WORD;
}

bool word_cat_is_space(WordCat cat) {
    return cat == WORD_CAT_SPACE || cat == WORD_CAT_EOL;
}

bool word_cat_boundary(WordCat a, WordCat b, bool long_word) {
    if (long_word && ((a == WORD_CAT_WORD && b == WORD_CAT_PUNCT) ||
                      (a == WORD_CAT_PUNCT && b == WORD_CAT_WORD))) {
        return false;
    }
    return a != b;
}

typedef struct {
    Scan* s;
    uint64_t pos;
    bool rev;
} UnitIter;

static bool iter_ahead(UnitIter* it, ScanUnit* out) {
    return it->rev ? scan_unit_before(it->s, it->pos, out) : scan_unit_at(it->s, it->pos, out);
}

static bool iter_behind(UnitIter* it, ScanUnit* out) {
    return it->rev ? scan_unit_at(it->s, it->pos, out) : scan_unit_before(it->s, it->pos, out);
}

static void iter_advance(UnitIter* it, ScanUnit unit) {
    it->pos = it->rev ? unit.start : unit.end;
}

static bool reached_target(WordTarget target, bool long_word, WordCat prev, WordCat next) {
    bool boundary = word_cat_boundary(prev, next, long_word);
    switch (target) {
    case WORD_NEXT_START:
        return boundary && (next == WORD_CAT_EOL || !word_cat_is_space(next));
    case WORD_NEXT_END:
    case WORD_PREV_START:
        return boundary && (!word_cat_is_space(prev) || next == WORD_CAT_EOL);
    }
    return false;
}

static Selection step_to_target(Scan* s, WordTarget target, bool long_word, Selection origin) {
    UnitIter it = { .s = s, .pos = origin.head, .rev = target == WORD_PREV_START };
    uint64_t anchor = origin.anchor;
    ScanUnit unit = { 0 };
    bool have_prev = false;
    WordCat prev = WORD_CAT_OTHER;
    if (iter_behind(&it, &unit)) {
        have_prev = true;
        prev = word_category(unit);
    }
    while (iter_ahead(&it, &unit) && word_category(unit) == WORD_CAT_EOL) {
        have_prev = true;
        prev = WORD_CAT_EOL;
        iter_advance(&it, unit);
    }
    if (have_prev && prev == WORD_CAT_EOL) {
        anchor = it.pos;
    }
    uint64_t head_start = it.pos;
    while (iter_ahead(&it, &unit)) {
        WordCat next = word_category(unit);
        if (!have_prev || reached_target(target, long_word, prev, next)) {
            if (it.pos == head_start) {
                anchor = it.pos;
            } else {
                break;
            }
        }
        prev = next;
        have_prev = true;
        iter_advance(&it, unit);
    }
    return (Selection){ .anchor = anchor, .head = it.pos };
}

Selection word_move(Scan* s, WordTarget target, bool long_word, Selection sel, uint32_t count) {
    bool rev = target == WORD_PREV_START;
    if ((rev && sel.head == 0) || (!rev && sel.head == s->total)) {
        return sel;
    }
    Selection range = { 0 };
    if (rev) {
        range.anchor = sel.head;
        range.head = sel.anchor < sel.head ? scan_prev_boundary(s, sel.head) : sel.head;
    } else if (sel.anchor < sel.head) {
        range.anchor = scan_prev_boundary(s, sel.head);
        range.head = sel.head;
    } else {
        range.anchor = sel.head;
        range.head = scan_next_boundary(s, sel.head);
    }
    for (uint32_t i = 0; i < count; i += 1) {
        Selection next = step_to_target(s, target, long_word, range);
        if (next.anchor == range.anchor && next.head == range.head) {
            break;
        }
        range = next;
    }
    return range;
}
