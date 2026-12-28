/*
 * author: Walter Linhares
 * created: 2026-10-10
 * modified: 2026-12-28
 */
#include "selection/textobj.h"

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/word.h"

#include <assert.h>

typedef struct {
    u8 open;
    u8 close;
} PairChars;

static constexpr PairChars BRACKET_PAIRS[] = {
    { '(', ')' },
    { '[', ']' },
    { '{', '}' },
    { '<', '>' },
};

/**
 * map a delimiter selector character to its matching ASCII open and close bytes.
 *
 * @param codepoint selector character to resolve
 * @param out_open non-null output receiving the opening byte
 * @param out_close non-null output receiving the closing byte
 * @return true when codepoint maps to a known ASCII delimiter pair
 */
[[nodiscard]] bool textobj_pair_char(u32 codepoint, u8* out_open, u8* out_close) {
    if (codepoint == 'b') {
        codepoint = '(';
    } else if (codepoint == 'B') {
        codepoint = '{';
    }
    constexpr u64 pair_count = static_cast(u64, sizeof(BRACKET_PAIRS) / sizeof(BRACKET_PAIRS[0]));
    for (u64 index = 0U; index < pair_count; index += 1U) {
        if (codepoint == BRACKET_PAIRS[index].open || codepoint == BRACKET_PAIRS[index].close) {
            *out_open = BRACKET_PAIRS[index].open;
            *out_close = BRACKET_PAIRS[index].close;
            return true;
        }
    }
    switch (codepoint) {
    case '"':
    case '\'':
    case '`':
        *out_open = narrow_u8(codepoint);
        *out_close = narrow_u8(codepoint);
        return true;
    default:
        return false;
    }
}

/**
 * decode a text object selector character into a specification record.
 *
 * @param codepoint selector character such as w, W, p, or a pair delimiter
 * @param out_spec non-null output receiving the parsed specification
 * @return true when codepoint names a supported text object
 */
[[nodiscard]] bool textobj_from_char(u32 codepoint, TextObjSpec* out_spec) {
    out_spec->open = 0U;
    out_spec->close = 0U;
    switch (codepoint) {
    case 'w':
        out_spec->kind = TEXTOBJ_WORD;
        return true;
    case 'W':
        out_spec->kind = TEXTOBJ_LONG_WORD;
        return true;
    case 'p':
        out_spec->kind = TEXTOBJ_PARAGRAPH;
        return true;
    default:
        out_spec->kind = TEXTOBJ_PAIR;
        return textobj_pair_char(codepoint, &out_spec->open, &out_spec->close);
    }
}

/**
 * scan backward from position to find the matching opening bracket at level.
 *
 * @param scan active buffer scanner
 * @param pair bracket open and close bytes
 * @param position starting byte offset
 * @param level nesting count to escape
 * @param out_offset non-null output receiving the opening delimiter offset
 * @return true when found within TEXTOBJ_SCAN_LIMIT
 */
[[nodiscard]] static bool find_open(
    Scan* scan,
    PairChars pair,
    u64 position,
    u32 level,
    u64* out_offset
) {
    u8 byte = 0U;
    if (!scan_byte(scan, position, &byte)) {
        return false;
    }
    u64 walk = position;
    if (byte == pair.open) {
        walk = position + 1U;
    }
    u64 floor = 0U;
    if (position > TEXTOBJ_SCAN_LIMIT) {
        floor = position - TEXTOBJ_SCAN_LIMIT;
    }
    u64 depth = 0U;
    u32 remaining = level;
    while (walk > floor) {
        walk -= 1U;
        if (!scan_byte(scan, walk, &byte)) {
            return false;
        }
        if (byte == pair.close) {
            depth += 1U;
        } else if (byte == pair.open) {
            if (depth == 0U) {
                remaining -= 1U;
                if (remaining == 0U) {
                    *out_offset = walk;
                    return true;
                }
            } else {
                depth -= 1U;
            }
        }
    }
    return false;
}

/**
 * scan forward from position to find the matching closing bracket at level.
 *
 * @param scan active buffer scanner
 * @param pair bracket open and close bytes
 * @param position starting byte offset
 * @param level nesting count to escape
 * @param out_offset non-null output receiving the closing delimiter offset
 * @return true when found within TEXTOBJ_SCAN_LIMIT
 */
[[nodiscard]] static bool find_close(
    Scan* scan,
    PairChars pair,
    u64 position,
    u32 level,
    u64* out_offset
) {
    u8 byte = 0U;
    if (!scan_byte(scan, position, &byte)) {
        return false;
    }
    u64 walk = position + 1U;
    if (byte == pair.close) {
        walk = position;
    }
    const u64 ceiling = min_u64(scan->total, position + TEXTOBJ_SCAN_LIMIT);
    u64 depth = 0U;
    u32 remaining = level;
    for (; walk < ceiling; walk += 1U) {
        if (!scan_byte(scan, walk, &byte)) {
            return false;
        }
        if (byte == pair.open) {
            depth += 1U;
        } else if (byte == pair.close) {
            if (depth == 0U) {
                remaining -= 1U;
                if (remaining == 0U) {
                    *out_offset = walk;
                    return true;
                }
            } else {
                depth -= 1U;
            }
        }
    }
    return false;
}

typedef struct {
    u8 quote;
    u64 position;
    u32 level;
} QuoteQuery;

/**
 * scan backward from query.position to locate the query.level-th preceding quote byte.
 *
 * @param scan active buffer scanner
 * @param query ASCII quote byte, starting offset, and nesting count
 * @param out_offset non-null output receiving the matched offset
 * @return true when found within TEXTOBJ_SCAN_LIMIT
 */
[[nodiscard]] static bool find_quote_prev(Scan* scan, QuoteQuery query, u64* out_offset) {
    u64 floor = 0U;
    if (query.position > TEXTOBJ_SCAN_LIMIT) {
        floor = query.position - TEXTOBJ_SCAN_LIMIT;
    }
    u64 walk = query.position;
    u32 remaining = query.level;
    u8 byte = 0U;
    while (walk > floor) {
        walk -= 1U;
        if (!scan_byte(scan, walk, &byte)) {
            return false;
        }
        if (byte == query.quote) {
            remaining -= 1U;
            if (remaining == 0U) {
                *out_offset = walk;
                return true;
            }
        }
    }
    return false;
}

/**
 * scan forward from query.position to locate the query.level-th following quote byte.
 *
 * @param scan active buffer scanner
 * @param query ASCII quote byte, starting offset, and nesting count
 * @param out_offset non-null output receiving the matched offset
 * @return true when found within TEXTOBJ_SCAN_LIMIT
 */
[[nodiscard]] static bool find_quote_next(Scan* scan, QuoteQuery query, u64* out_offset) {
    const u64 ceiling = min_u64(scan->total, query.position + TEXTOBJ_SCAN_LIMIT);
    u32 remaining = query.level;
    u8 byte = 0U;
    for (u64 walk = query.position + 1U; walk < ceiling; walk += 1U) {
        if (!scan_byte(scan, walk, &byte)) {
            return false;
        }
        if (byte == query.quote) {
            remaining -= 1U;
            if (remaining == 0U) {
                *out_offset = walk;
                return true;
            }
        }
    }
    return false;
}

/**
 * locate the surrounding single-byte ASCII delimiter pair around cursor.
 *
 * @param scan non-null scanner state over the target buffer
 * @param query delimiter bytes, cursor offset, and nesting level (at least 1)
 * @param out_span non-null output receiving open and close delimiter offsets
 * @return true when a matching pair was found within TEXTOBJ_SCAN_LIMIT
 */
[[nodiscard]] bool textobj_find_pair(
    Scan* scan,
    TextObjPairQuery query,
    TextObjPairSpan* out_span
) {
    assert(query.level >= 1U);
    u8 byte = 0U;
    if (!scan_byte(scan, query.cursor, &byte)) {
        return false;
    }
    if (query.open == query.close) {
        if (byte == query.open) {
            return false;
        }
        QuoteQuery open_query = {
            .quote = query.open,
            .position = query.cursor,
            .level = query.level,
        };
        if (!find_quote_prev(scan, open_query, &out_span->open)) {
            return false;
        }
        QuoteQuery close_query = {
            .quote = query.close,
            .position = query.cursor,
            .level = query.level,
        };
        return find_quote_next(scan, close_query, &out_span->close);
    }
    const PairChars pair = { .open = query.open, .close = query.close };
    return find_open(scan, pair, query.cursor, query.level, &out_span->open)
           && find_close(scan, pair, query.cursor, query.level, &out_span->close);
}

/**
 * classify a unit as a word-object category, folding punctuation for WORD objects.
 *
 * @param unit decoded grapheme unit
 * @param long_word true for whitespace-delimited WORD objects
 * @return adjusted word category
 */
[[nodiscard]] static WordCat object_class(ScanUnit unit, bool long_word) {
    const WordCat category = word_category(unit);
    if (!long_word) {
        return category;
    }
    if (category == WORD_CAT_PUNCT || category == WORD_CAT_OTHER) {
        return WORD_CAT_WORD;
    }
    return category;
}

/**
 * scan forward to the end of a contiguous run matching category.
 *
 * @param scan active buffer scanner
 * @param position starting byte offset
 * @param category run category to consume
 * @param long_word true for WORD classification
 * @return byte offset past the run
 */
[[nodiscard]] static u64 run_end(Scan* scan, u64 position, WordCat category, bool long_word) {
    u64 walk = position;
    ScanUnit unit = { 0 };
    while (scan_unit_at(scan, walk, &unit) && object_class(unit, long_word) == category) {
        walk = unit.end;
        if (category == WORD_CAT_EOL) {
            break;
        }
    }
    return walk;
}

/**
 * scan backward to the start of a contiguous run matching category.
 *
 * @param scan active buffer scanner
 * @param position starting byte offset
 * @param category run category to consume
 * @param long_word true for WORD classification
 * @return starting byte offset of the run
 */
[[nodiscard]] static u64 run_start(Scan* scan, u64 position, WordCat category, bool long_word) {
    if (category == WORD_CAT_EOL) {
        return position;
    }
    u64 walk = position;
    ScanUnit unit = { 0 };
    while (scan_unit_before(scan, walk, &unit) && object_class(unit, long_word) == category) {
        walk = unit.start;
    }
    return walk;
}

/**
 * resolve a word or WORD text object around cursor.
 *
 * @param scan active buffer scanner
 * @param spec text object specification
 * @param cursor block cursor byte offset
 * @param out_selection non-null output receiving the resolved span
 * @return true when a unit exists at cursor
 */
[[nodiscard]] static bool word_object(
    Scan* scan,
    TextObjSpec spec,
    u64 cursor,
    Selection* out_selection
) {
    const bool long_word = spec.kind == TEXTOBJ_LONG_WORD;
    ScanUnit unit = { 0 };
    if (!scan_unit_at(scan, cursor, &unit)) {
        return false;
    }
    const WordCat category = object_class(unit, long_word);
    u64 start = run_start(scan, cursor, category, long_word);
    u64 end = run_end(scan, cursor, category, long_word);
    if (!spec.around) {
        for (u32 step = 1U; step < spec.count && scan_unit_at(scan, end, &unit); step += 1U) {
            end = run_end(scan, end, object_class(unit, long_word), long_word);
        }
        *out_selection = (Selection){ .anchor = start, .head = end };
        return true;
    }
    if (category == WORD_CAT_EOL) {
        *out_selection = (Selection){ .anchor = start, .head = end };
        return true;
    }
    bool trailing = false;
    bool on_space = category == WORD_CAT_SPACE;
    for (u32 step = 0U; step < spec.count; step += 1U) {
        if (step > 0U) {
            if (!scan_unit_at(scan, end, &unit) || object_class(unit, long_word) == WORD_CAT_EOL) {
                break;
            }
            const WordCat next = object_class(unit, long_word);
            end = run_end(scan, end, next, long_word);
            on_space = next == WORD_CAT_SPACE;
        }
        if (on_space) {
            if (scan_unit_at(scan, end, &unit) && object_class(unit, long_word) != WORD_CAT_EOL) {
                end = run_end(scan, end, object_class(unit, long_word), long_word);
            }
            trailing = true;
            continue;
        }
        trailing = false;
        if (scan_unit_at(scan, end, &unit) && object_class(unit, long_word) == WORD_CAT_SPACE) {
            end = run_end(scan, end, WORD_CAT_SPACE, long_word);
            trailing = true;
        }
    }
    if (!trailing && category != WORD_CAT_SPACE) {
        if (scan_unit_before(scan, start, &unit)) {
            if (object_class(unit, long_word) == WORD_CAT_SPACE) {
                start = run_start(scan, start, WORD_CAT_SPACE, long_word);
            }
        }
    }
    *out_selection = (Selection){ .anchor = start, .head = end };
    return true;
}

/**
 * return the number of non-trailing-empty lines in the buffer.
 *
 * @param scan active buffer scanner
 * @return effective line count
 */
[[nodiscard]] static u64 line_count_effective(Scan* scan) {
    u64 lines = buffer_line_count(scan->buf);
    u8 byte = 0U;
    if (scan->total > 0U) {
        if (scan_byte(scan, scan->total - 1U, &byte) && byte == '\n') {
            lines -= 1U;
        }
    }
    if (scan->total == 0U) {
        return 0U;
    }
    return lines;
}

/**
 * report whether a line contains zero non-EOL bytes.
 *
 * @param scan active buffer scanner
 * @param line zero-based line index
 * @return true when line is empty
 */
[[nodiscard]] static bool line_is_blank(Scan* scan, u64 line) {
    ScanLine info = { 0 };
    scan_line_at(scan, line, &info);
    return info.content_end == info.start;
}

/**
 * find the last line in the contiguous blank or non-blank run containing line.
 *
 * @param scan active buffer scanner
 * @param line starting line index
 * @param lines effective line count
 * @return inclusive ending line index of the run
 */
[[nodiscard]] static u64 para_run_end(Scan* scan, u64 line, u64 lines) {
    const bool blank = line_is_blank(scan, line);
    u64 walk = line;
    while (walk + 1U < lines && line_is_blank(scan, walk + 1U) == blank) {
        walk += 1U;
    }
    return walk;
}

/**
 * find the first line in the contiguous blank or non-blank run containing line.
 *
 * @param scan active buffer scanner
 * @param line starting line index
 * @return inclusive starting line index of the run
 */
[[nodiscard]] static u64 para_run_start(Scan* scan, u64 line) {
    const bool blank = line_is_blank(scan, line);
    u64 walk = line;
    while (walk > 0U && line_is_blank(scan, walk - 1U) == blank) {
        walk -= 1U;
    }
    return walk;
}

/**
 * resolve a paragraph text object around cursor.
 *
 * @param scan active buffer scanner
 * @param spec text object specification
 * @param cursor block cursor byte offset
 * @param out_selection non-null output receiving the resolved linewise span
 * @return true when cursor lies on an effective line
 */
[[nodiscard]] static bool paragraph_object(
    Scan* scan,
    TextObjSpec spec,
    u64 cursor,
    Selection* out_selection
) {
    const u64 lines = line_count_effective(scan);
    const u64 line = scan_line_of(scan, cursor);
    if (line >= lines) {
        return false;
    }
    const bool started_blank = line_is_blank(scan, line);
    u64 start = para_run_start(scan, line);
    u64 end_line = para_run_end(scan, line, lines);
    if (!spec.around) {
        for (u32 step = 1U; step < spec.count && end_line + 1U < lines; step += 1U) {
            end_line = para_run_end(scan, end_line + 1U, lines);
        }
    } else {
        u64 walk = start;
        bool trailing = false;
        for (u32 step = 0U; step < spec.count && walk < lines; step += 1U) {
            if (line_is_blank(scan, walk)) {
                walk = para_run_end(scan, walk, lines) + 1U;
                if (walk < lines) {
                    walk = para_run_end(scan, walk, lines) + 1U;
                }
                trailing = false;
                continue;
            }
            walk = para_run_end(scan, walk, lines) + 1U;
            trailing = walk < lines && line_is_blank(scan, walk);
            if (trailing) {
                walk = para_run_end(scan, walk, lines) + 1U;
            }
        }
        end_line = walk - 1U;
        if (!trailing && !started_blank) {
            if (start > 0U && line_is_blank(scan, start - 1U)) {
                start = para_run_start(scan, start - 1U);
            }
        }
    }
    *out_selection = (Selection){
        .anchor = scan_line_bound(scan, start),
        .head = scan_line_bound(scan, end_line + 1U),
    };
    return true;
}

/**
 * resolve a delimiter pair text object around cursor.
 *
 * @param scan active buffer scanner
 * @param spec text object specification containing pair bytes and count
 * @param cursor block cursor byte offset
 * @param out_selection non-null output receiving the resolved span
 * @return true when a surrounding pair was found
 */
[[nodiscard]] static bool pair_object(
    Scan* scan,
    TextObjSpec spec,
    u64 cursor,
    Selection* out_selection
) {
    const TextObjPairQuery query = {
        .open = spec.open,
        .close = spec.close,
        .cursor = cursor,
        .level = spec.count,
    };
    TextObjPairSpan span = { 0 };
    if (!textobj_find_pair(scan, query, &span)) {
        return false;
    }
    if (spec.around) {
        *out_selection = (Selection){ .anchor = span.open, .head = span.close + 1U };
    } else {
        *out_selection = (Selection){ .anchor = span.open + 1U, .head = span.close };
    }
    return true;
}

/**
 * expand or replace each selection with its surrounding text object.
 *
 * @param buffer non-null buffer to inspect
 * @param set non-null selection set updated and normalized in place
 * @param spec text object kind, around/inner flag, count, and pair bytes
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] ExecStatus textobj_select(const Buffer* buffer, SelectionSet* set, TextObjSpec spec) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    assert(spec.count >= 1U);
    Scan scan = { 0 };
    scan_init(&scan, buffer);
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        Selection current = items[index];
        current.anchor = scan_snap(&scan, current.anchor);
        current.head = scan_snap(&scan, current.head);
        const u64 cursor = scan_cursor(&scan, current);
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
        items[index] = current;
        if (ok) {
            items[index] = found;
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}

/**
 * find the matching bracket partner for a single bracket byte at cursor.
 *
 * @param scan active buffer scanner
 * @param cursor byte offset holding a candidate bracket
 * @param byte bracket byte value read at cursor
 * @param out_target non-null output receiving the partner offset
 * @return true when byte is a known bracket and its partner was found
 */
[[nodiscard]] static bool find_bracket_partner(Scan* scan, u64 cursor, u8 byte, u64* out_target) {
    constexpr u64 pair_count = static_cast(u64, sizeof(BRACKET_PAIRS) / sizeof(BRACKET_PAIRS[0]));
    for (u64 index = 0U; index < pair_count; index += 1U) {
        if (byte == BRACKET_PAIRS[index].open) {
            return find_close(scan, BRACKET_PAIRS[index], cursor, 1U, out_target);
        }
        if (byte == BRACKET_PAIRS[index].close) {
            return find_open(scan, BRACKET_PAIRS[index], cursor, 1U, out_target);
        }
    }
    return false;
}

/**
 * jump or extend each selection sitting on a bracket to its matching partner.
 *
 * @param buffer non-null buffer to inspect
 * @param set non-null selection set updated and normalized in place
 * @param extend true to preserve anchor and extend to the partner bracket
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] ExecStatus textobj_match_bracket(
    const Buffer* buffer,
    SelectionSet* set,
    bool extend
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    Scan scan = { 0 };
    scan_init(&scan, buffer);
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        Selection current = items[index];
        current.anchor = scan_snap(&scan, current.anchor);
        current.head = scan_snap(&scan, current.head);
        const u64 cursor = scan_cursor(&scan, current);
        u8 byte = 0U;
        items[index] = current;
        u64 target = 0U;
        if (scan_byte(&scan, cursor, &byte) && find_bracket_partner(&scan, cursor, byte, &target)) {
            if (extend) {
                items[index] = scan_place(&scan, scan_extend_anchor(&scan, current), target);
            } else {
                items[index] = scan_cell(&scan, target);
            }
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}
