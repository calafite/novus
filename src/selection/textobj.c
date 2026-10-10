#include "selection/textobj.h"

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/word.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
    uint8_t open;
    uint8_t close;
} PairChars;

constexpr PairChars BRACKET_PAIRS[] = {
    { '(', ')' },
    { '[', ']' },
    { '{', '}' },
    { '<', '>' },
};

bool textobj_pair_for_char(uint32_t ch, uint8_t* open, uint8_t* close) {
    if (ch == 'b') {
        ch = '(';
    } else if (ch == 'B') {
        ch = '{';
    }
    for (uint64_t i = 0; i < sizeof(BRACKET_PAIRS) / sizeof(BRACKET_PAIRS[0]); i += 1) {
        if (ch == BRACKET_PAIRS[i].open || ch == BRACKET_PAIRS[i].close) {
            *open = BRACKET_PAIRS[i].open;
            *close = BRACKET_PAIRS[i].close;
            return true;
        }
    }
    if (ch == '"' || ch == '\'' || ch == '`') {
        *open = u8_from_u32(ch);
        *close = u8_from_u32(ch);
        return true;
    }
    return false;
}

bool textobj_spec_from_char(uint32_t ch, TextObjSpec* out) {
    out->open = 0;
    out->close = 0;
    if (ch == 'w' || ch == 'W' || ch == 'p') {
        out->kind = ch == 'w' ? TEXTOBJ_WORD : (ch == 'W' ? TEXTOBJ_LONG_WORD : TEXTOBJ_PARAGRAPH);
        return true;
    }
    out->kind = TEXTOBJ_PAIR;
    return textobj_pair_for_char(ch, &out->open, &out->close);
}

static bool find_open(Scan* s, PairChars pair, uint64_t pos, uint32_t level, uint64_t* out) {
    uint8_t byte = 0;
    if (!scan_byte(s, pos, &byte)) {
        return false;
    }
    uint64_t i = byte == pair.open ? pos + 1 : pos;
    uint64_t floor = pos > TEXTOBJ_SCAN_LIMIT ? pos - TEXTOBJ_SCAN_LIMIT : 0;
    uint64_t depth = 0;
    uint32_t left = level;
    while (i > floor) {
        i -= 1;
        if (!scan_byte(s, i, &byte)) {
            return false;
        }
        if (byte == pair.close) {
            depth += 1;
        } else if (byte == pair.open) {
            if (depth == 0) {
                left -= 1;
                if (left == 0) {
                    *out = i;
                    return true;
                }
            } else {
                depth -= 1;
            }
        }
    }
    return false;
}

static bool find_close(Scan* s, PairChars pair, uint64_t pos, uint32_t level, uint64_t* out) {
    uint8_t byte = 0;
    if (!scan_byte(s, pos, &byte)) {
        return false;
    }
    uint64_t i = byte == pair.close ? pos : pos + 1;
    uint64_t ceiling = min_u64(s->total, pos + TEXTOBJ_SCAN_LIMIT);
    uint64_t depth = 0;
    uint32_t left = level;
    for (; i < ceiling; i += 1) {
        if (!scan_byte(s, i, &byte)) {
            return false;
        }
        if (byte == pair.open) {
            depth += 1;
        } else if (byte == pair.close) {
            if (depth == 0) {
                left -= 1;
                if (left == 0) {
                    *out = i;
                    return true;
                }
            } else {
                depth -= 1;
            }
        }
    }
    return false;
}

static bool find_quote_prev(Scan* s, uint8_t quote, uint64_t pos, uint32_t level, uint64_t* out) {
    uint64_t floor = pos > TEXTOBJ_SCAN_LIMIT ? pos - TEXTOBJ_SCAN_LIMIT : 0;
    uint64_t i = pos;
    uint32_t left = level;
    uint8_t byte = 0;
    while (i > floor) {
        i -= 1;
        if (!scan_byte(s, i, &byte)) {
            return false;
        }
        if (byte == quote) {
            left -= 1;
            if (left == 0) {
                *out = i;
                return true;
            }
        }
    }
    return false;
}

static bool find_quote_next(Scan* s, uint8_t quote, uint64_t pos, uint32_t level, uint64_t* out) {
    uint64_t ceiling = min_u64(s->total, pos + TEXTOBJ_SCAN_LIMIT);
    uint32_t left = level;
    uint8_t byte = 0;
    for (uint64_t i = pos + 1; i < ceiling; i += 1) {
        if (!scan_byte(s, i, &byte)) {
            return false;
        }
        if (byte == quote) {
            left -= 1;
            if (left == 0) {
                *out = i;
                return true;
            }
        }
    }
    return false;
}

bool textobj_find_pair(
    Scan* s,
    uint8_t open,
    uint8_t close,
    uint64_t cursor,
    uint32_t level,
    uint64_t* out_open,
    uint64_t* out_close
) {
    assert(level >= 1);
    uint8_t byte = 0;
    if (!scan_byte(s, cursor, &byte)) {
        return false;
    }
    if (open == close) {
        return byte != open && find_quote_prev(s, open, cursor, level, out_open) &&
               find_quote_next(s, close, cursor, level, out_close);
    }
    PairChars pair = { .open = open, .close = close };
    return find_open(s, pair, cursor, level, out_open) &&
           find_close(s, pair, cursor, level, out_close);
}

static WordCat object_class(ScanUnit unit, bool long_word) {
    WordCat cat = word_category(unit);
    if (long_word && (cat == WORD_CAT_PUNCT || cat == WORD_CAT_OTHER)) {
        return WORD_CAT_WORD;
    }
    return cat;
}

static uint64_t run_end(Scan* s, uint64_t pos, WordCat cls, bool long_word) {
    uint64_t p = pos;
    ScanUnit unit = { 0 };
    while (scan_unit_at(s, p, &unit) && object_class(unit, long_word) == cls) {
        p = unit.end;
        if (cls == WORD_CAT_EOL) {
            break;
        }
    }
    return p;
}

static uint64_t run_start(Scan* s, uint64_t pos, WordCat cls, bool long_word) {
    uint64_t p = pos;
    ScanUnit unit = { 0 };
    while (cls != WORD_CAT_EOL && scan_unit_before(s, p, &unit) &&
           object_class(unit, long_word) == cls) {
        p = unit.start;
    }
    return p;
}

static bool word_object(Scan* s, TextObjSpec spec, uint64_t cursor, Selection* out) {
    bool long_word = spec.kind == TEXTOBJ_LONG_WORD;
    ScanUnit unit = { 0 };
    if (!scan_unit_at(s, cursor, &unit)) {
        return false;
    }
    WordCat cls = object_class(unit, long_word);
    uint64_t start = run_start(s, cursor, cls, long_word);
    uint64_t end = run_end(s, cursor, cls, long_word);
    if (!spec.around) {
        for (uint32_t i = 1; i < spec.count && scan_unit_at(s, end, &unit); i += 1) {
            end = run_end(s, end, object_class(unit, long_word), long_word);
        }
        *out = (Selection){ .anchor = start, .head = end };
        return true;
    }
    if (cls == WORD_CAT_EOL) {
        *out = (Selection){ .anchor = start, .head = end };
        return true;
    }
    bool trailing = false;
    bool on_space = cls == WORD_CAT_SPACE;
    for (uint32_t i = 0; i < spec.count; i += 1) {
        if (i > 0) {
            if (!scan_unit_at(s, end, &unit) || object_class(unit, long_word) == WORD_CAT_EOL) {
                break;
            }
            WordCat next = object_class(unit, long_word);
            end = run_end(s, end, next, long_word);
            on_space = next == WORD_CAT_SPACE;
        }
        if (on_space) {
            if (scan_unit_at(s, end, &unit) && object_class(unit, long_word) != WORD_CAT_EOL) {
                end = run_end(s, end, object_class(unit, long_word), long_word);
            }
            trailing = true;
            continue;
        }
        trailing = false;
        if (scan_unit_at(s, end, &unit) && object_class(unit, long_word) == WORD_CAT_SPACE) {
            end = run_end(s, end, WORD_CAT_SPACE, long_word);
            trailing = true;
        }
    }
    if (!trailing && cls != WORD_CAT_SPACE && scan_unit_before(s, start, &unit) &&
        object_class(unit, long_word) == WORD_CAT_SPACE) {
        start = run_start(s, start, WORD_CAT_SPACE, long_word);
    }
    *out = (Selection){ .anchor = start, .head = end };
    return true;
}

static uint64_t line_count_effective(Scan* s) {
    uint64_t lines = buffer_line_count(s->buf);
    uint8_t byte = 0;
    if (s->total > 0 && scan_byte(s, s->total - 1, &byte) && byte == '\n') {
        lines -= 1;
    }
    return s->total == 0 ? 0 : lines;
}

static bool line_is_blank(Scan* s, uint64_t line) {
    ScanLine info = { 0 };
    scan_line_at(s, line, &info);
    return info.content_end == info.start;
}

static uint64_t para_run_end(Scan* s, uint64_t line, uint64_t lines) {
    bool blank = line_is_blank(s, line);
    uint64_t l = line;
    while (l + 1 < lines && line_is_blank(s, l + 1) == blank) {
        l += 1;
    }
    return l;
}

static uint64_t para_run_start(Scan* s, uint64_t line) {
    bool blank = line_is_blank(s, line);
    uint64_t l = line;
    while (l > 0 && line_is_blank(s, l - 1) == blank) {
        l -= 1;
    }
    return l;
}

static bool paragraph_object(Scan* s, TextObjSpec spec, uint64_t cursor, Selection* out) {
    uint64_t lines = line_count_effective(s);
    uint64_t line = scan_line_of(s, cursor);
    if (line >= lines) {
        return false;
    }
    bool started_blank = line_is_blank(s, line);
    uint64_t start = para_run_start(s, line);
    uint64_t end_line = para_run_end(s, line, lines);
    if (!spec.around) {
        for (uint32_t i = 1; i < spec.count && end_line + 1 < lines; i += 1) {
            end_line = para_run_end(s, end_line + 1, lines);
        }
    } else {
        uint64_t cur = start;
        bool trailing = false;
        for (uint32_t i = 0; i < spec.count && cur < lines; i += 1) {
            if (line_is_blank(s, cur)) {
                cur = para_run_end(s, cur, lines) + 1;
                if (cur < lines) {
                    cur = para_run_end(s, cur, lines) + 1;
                }
                trailing = false;
                continue;
            }
            cur = para_run_end(s, cur, lines) + 1;
            trailing = cur < lines && line_is_blank(s, cur);
            if (trailing) {
                cur = para_run_end(s, cur, lines) + 1;
            }
        }
        end_line = cur - 1;
        if (!trailing && !started_blank && start > 0 && line_is_blank(s, start - 1)) {
            start = para_run_start(s, start - 1);
        }
    }
    *out = (Selection){
        .anchor = scan_line_start_or_total(s, start),
        .head = scan_line_start_or_total(s, end_line + 1),
    };
    return true;
}

static bool pair_object(Scan* s, TextObjSpec spec, uint64_t cursor, Selection* out) {
    uint64_t open_pos = 0;
    uint64_t close_pos = 0;
    if (!textobj_find_pair(s, spec.open, spec.close, cursor, spec.count, &open_pos, &close_pos)) {
        return false;
    }
    if (spec.around) {
        *out = (Selection){ .anchor = open_pos, .head = close_pos + 1 };
    } else {
        *out = (Selection){ .anchor = open_pos + 1, .head = close_pos };
    }
    return true;
}

[[nodiscard]] ExecStatus textobj_select(const Buffer* buf, SelectionSet* set, TextObjSpec spec) {
    assert(buf != nullptr);
    assert(set != nullptr);
    assert(spec.count >= 1);
    Scan scan = { 0 };
    scan_init(&scan, buf);
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        Selection sel = items[i];
        sel.anchor = scan_snap(&scan, sel.anchor);
        sel.head = scan_snap(&scan, sel.head);
        uint64_t cursor = scan_cursor(&scan, sel);
        Selection found = { 0 };
        bool ok = false;
        switch (spec.kind) {
        case TEXTOBJ_WORD:
        case TEXTOBJ_LONG_WORD:
            ok = word_object(&scan, spec, cursor, &found);
            break;
        case TEXTOBJ_PARAGRAPH:
            ok = paragraph_object(&scan, spec, cursor, &found);
            break;
        case TEXTOBJ_PAIR:
            ok = pair_object(&scan, spec, cursor, &found);
            break;
        }
        items[i] = ok ? found : sel;
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}

[[nodiscard]] ExecStatus textobj_match_bracket(const Buffer* buf, SelectionSet* set, bool extend) {
    assert(buf != nullptr);
    assert(set != nullptr);
    Scan scan = { 0 };
    scan_init(&scan, buf);
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        Selection sel = items[i];
        sel.anchor = scan_snap(&scan, sel.anchor);
        sel.head = scan_snap(&scan, sel.head);
        uint64_t cursor = scan_cursor(&scan, sel);
        uint8_t byte = 0;
        items[i] = sel;
        if (!scan_byte(&scan, cursor, &byte)) {
            continue;
        }
        for (uint64_t p = 0; p < sizeof(BRACKET_PAIRS) / sizeof(BRACKET_PAIRS[0]); p += 1) {
            uint64_t target = 0;
            bool found = false;
            if (byte == BRACKET_PAIRS[p].open) {
                found = find_close(&scan, BRACKET_PAIRS[p], cursor, 1, &target);
            } else if (byte == BRACKET_PAIRS[p].close) {
                found = find_open(&scan, BRACKET_PAIRS[p], cursor, 1, &target);
            } else {
                continue;
            }
            if (found) {
                items[i] = extend ? scan_place(&scan, scan_extend_anchor(&scan, sel), target)
                                  : scan_cell(&scan, target);
            }
            break;
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}
