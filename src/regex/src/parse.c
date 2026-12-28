/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-27
 */
#include "regex_internal.h"

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>

typedef struct {
    u32 alt;
    u32 cat;
    u32 slot;
    u64 open_offset;
    bool capturing;
} Frame;

typedef struct {
    ByteSlice pattern;
    u64 cursor;
    RxAst* ast;
    RegexError* out_error;
    Frame stack[REGEX_MAX_NEST + 1];
    u32 depth;
} Parser;

typedef struct {
    bool syntax_ok;
    bool too_large;
    u16 minimum;
    u16 maximum;
    u64 next_offset;
} Braces;

static const RxRange DIGIT_RANGES[] = { { 0x30, 0x39 } };
static const RxRange WORD_RANGES[] = {
    { 0x30, 0x39 },
    { 0x41, 0x5A },
    { 0x5F, 0x5F },
    { 0x61, 0x7A },
};
static const RxRange SPACE_RANGES[] = { { 0x09, 0x0D }, { 0x20, 0x20 } };

/**
 * record a parse error kind and byte offset and return STATUS_ERR_INVALID.
 *
 * @param parser non-null parser state
 * @param kind error classification
 * @param offset failing byte offset inside the pattern
 * @return always returns STATUS_ERR_INVALID
 */
[[nodiscard]] static ExecStatus fail_parse(Parser* parser, RegexErrorKind kind, u64 offset) {
    *parser->out_error = (RegexError){ .kind = kind, .offset = offset };
    return STATUS_ERR_INVALID;
}

/**
 * append a new syntax tree node with default repeat and flag fields.
 *
 * @param parser non-null parser state
 * @param kind node classification
 * @param first first child or payload field
 * @param second second child or payload field
 * @param out_index non-null output receiving the created node index
 * @return execution status from rx_ast_add
 */
[[nodiscard]] static ExecStatus make_node(
    Parser* parser,
    RxNodeKind kind,
    u32 first,
    u32 second,
    u32* out_index
) {
    RxNode node = {
        .first = first,
        .second = second,
        .minimum = 0,
        .maximum = 0,
        .kind = kind,
        .flag = 0,
    };
    return rx_ast_add(parser->ast, node, out_index);
}

/**
 * append a single inclusive codepoint range to a range buffer.
 *
 * @param buffer non-null destination range buffer
 * @param low inclusive minimum codepoint
 * @param high inclusive maximum codepoint
 * @return execution status from rx_buffer_append
 */
[[nodiscard]] static ExecStatus ranges_push(ByteBuffer* buffer, u32 low, u32 high) {
    RxRange range = { .low = low, .high = high };
    return rx_buffer_append(buffer, &range, static_cast(u64, sizeof(RxRange)));
}

/**
 * return the number of RxRange records stored in buffer.
 *
 * @param buffer non-null byte buffer storing RxRange items
 * @return range element count
 */
[[nodiscard]] static u32 range_count(const ByteBuffer* buffer) {
    return u32_from_u64(byte_buffer_length(buffer) / static_cast(u64, sizeof(RxRange)));
}

/**
 * return a mutable RxRange view over a range buffer.
 *
 * @param buffer non-null byte buffer storing RxRange items
 * @return mutable range array pointer
 */
[[nodiscard]] static RxRange* range_items(ByteBuffer* buffer) {
    return reinterpret_cast(RxRange*, static_cast(void*, byte_buffer_mutable_data(buffer)));
}

/**
 * sort and coalesce overlapping or adjacent codepoint ranges in place.
 *
 * @param ranges mutable array of count codepoint ranges
 * @param count number of entries in ranges
 * @return normalized range count
 */
[[nodiscard]] static u32 normalize_ranges(RxRange* ranges, u32 count) {
    for (u32 gap = count / 2; gap > 0; gap /= 2) {
        for (u32 outer = gap; outer < count; outer += 1) {
            RxRange saved = ranges[outer];
            u32 inner = outer;
            while (inner >= gap && ranges[inner - gap].low > saved.low) {
                ranges[inner] = ranges[inner - gap];
                inner -= gap;
            }
            ranges[inner] = saved;
        }
    }
    if (count == 0) {
        return 0;
    }
    u32 out_count = 0;
    for (u32 index = 1; index < count; index += 1) {
        bool overlaps = ranges[index].low <= ranges[out_count].high;
        bool adjacent = ranges[index].low == ranges[out_count].high + 1;
        if (overlaps || adjacent) {
            ranges[out_count].high = max_u32(ranges[out_count].high, ranges[index].high);
        } else {
            out_count += 1;
            ranges[out_count] = ranges[index];
        }
    }
    return out_count + 1;
}

/**
 * append the complement of sorted disjoint ranges over [0, RX_MAX_CODEPOINT].
 *
 * @param dest non-null destination range buffer
 * @param ranges normalized source range array
 * @param count number of entries in ranges
 * @return execution status from ranges_push
 */
[[nodiscard]] static ExecStatus push_complement(
    ByteBuffer* dest,
    const RxRange* ranges,
    u32 count
) {
    u32 next_codepoint = 0;
    for (u32 index = 0; index < count; index += 1) {
        if (ranges[index].low > next_codepoint) {
            ExecStatus status = ranges_push(dest, next_codepoint, ranges[index].low - 1);
            if (status != STATUS_OK) {
                return status;
            }
        }
        next_codepoint = ranges[index].high + 1;
    }
    if (next_codepoint <= RX_MAX_CODEPOINT) {
        return ranges_push(dest, next_codepoint, RX_MAX_CODEPOINT);
    }
    return STATUS_OK;
}

/**
 * populate the 128-bit ASCII lookup bitmap of a character class.
 *
 * @param class_info non-null class descriptor to update
 * @param ranges normalized range array
 * @param count number of entries in ranges
 */
static void set_ascii_bits(RxClass* class_info, const RxRange* ranges, u32 count) {
    class_info->ascii[0] = 0;
    class_info->ascii[1] = 0;
    for (u32 index = 0; index < count; index += 1) {
        if (ranges[index].low > 127) {
            break;
        }
        u32 high = min_u32(ranges[index].high, 127);
        for (u32 codepoint = ranges[index].low; codepoint <= high; codepoint += 1) {
            class_info->ascii[codepoint >> 6] |= 1ULL << (codepoint & 63U);
        }
    }
}

/**
 * finalize a character class node from collected ranges, optionally negating it.
 *
 * @param parser non-null parser state
 * @param items non-null buffer holding collected RxRange items
 * @param negate true to invert the character class
 * @param out_atom non-null output receiving the created class node index
 * @return execution status; STATUS_OK on success or an allocation or overflow error
 */
[[nodiscard]] static ExecStatus finish_class(
    Parser* parser,
    ByteBuffer* items,
    bool negate,
    u32* out_atom
) {
    u32 normalized = normalize_ranges(range_items(items), range_count(items));
    ByteBuffer* complement = nullptr;
    const RxRange* final_items = range_items(items);
    u32 final_count = normalized;
    ExecStatus status = STATUS_OK;
    if (negate) {
        status = byte_buffer_create(parser->ast->allocator, 0, &complement);
        if (status != STATUS_OK) {
            return status;
        }
        status = push_complement(complement, final_items, normalized);
        if (status != STATUS_OK) {
            byte_buffer_destroy(complement);
            return status;
        }
        final_items = range_items(complement);
        final_count = range_count(complement);
    }
    RxClass class_info = { .first = range_count(parser->ast->ranges), .count = final_count };
    set_ascii_bits(&class_info, final_items, final_count);
    if (final_count > 0) {
        status = rx_buffer_append(
            parser->ast->ranges, final_items,
            static_cast(u64, final_count) * static_cast(u64, sizeof(RxRange))
        );
    }
    byte_buffer_destroy(complement);
    if (status != STATUS_OK) {
        return status;
    }
    u32 class_index =
        u32_from_u64(byte_buffer_length(parser->ast->classes) / static_cast(u64, sizeof(RxClass)));
    status = rx_buffer_append(parser->ast->classes, &class_info, static_cast(u64, sizeof(RxClass)));
    if (status != STATUS_OK) {
        return status;
    }
    return make_node(parser, RXN_CLASS, class_index, 0, out_atom);
}

/**
 * append the codepoint ranges corresponding to a shorthand escape letter.
 *
 * @param dest non-null destination range buffer
 * @param letter shorthand class selector (d, D, w, W, s, or S)
 * @return execution status from push_complement or rx_buffer_append
 */
[[nodiscard]] static ExecStatus push_shorthand(ByteBuffer* dest, u8 letter) {
    const RxRange* preset = nullptr;
    u32 preset_count = 0;
    switch (letter | 0x20U) {
    case 'd':
        preset = DIGIT_RANGES;
        preset_count = static_cast(u32, sizeof(DIGIT_RANGES) / sizeof(RxRange));
        break;
    case 'w':
        preset = WORD_RANGES;
        preset_count = static_cast(u32, sizeof(WORD_RANGES) / sizeof(RxRange));
        break;
    default:
        preset = SPACE_RANGES;
        preset_count = static_cast(u32, sizeof(SPACE_RANGES) / sizeof(RxRange));
        break;
    }
    if (letter >= 'A' && letter <= 'Z') {
        return push_complement(dest, preset, preset_count);
    }
    return rx_buffer_append(
        dest, preset, static_cast(u64, preset_count) * static_cast(u64, sizeof(RxRange))
    );
}

/**
 * test whether a codepoint names a shorthand character class escape.
 *
 * @param codepoint escaped codepoint
 * @return true for d, D, w, W, s, or S
 */
[[nodiscard]] static bool is_shorthand_letter(u32 codepoint) {
    return codepoint == 'd' || codepoint == 'D' || codepoint == 'w' || codepoint == 'W'
           || codepoint == 's' || codepoint == 'S';
}

/**
 * test whether a codepoint is an ASCII letter or decimal digit.
 *
 * @param codepoint codepoint to classify
 * @return true for ASCII alphanumerics
 */
[[nodiscard]] static bool is_ascii_alnum(u32 codepoint) {
    return (codepoint >= '0' && codepoint <= '9') || (codepoint >= 'a' && codepoint <= 'z')
           || (codepoint >= 'A' && codepoint <= 'Z');
}

/**
 * convert one ASCII hexadecimal digit byte to its integer value.
 *
 * @param byte candidate hexadecimal digit byte
 * @return value in [0, 15], or -1 when invalid
 */
[[nodiscard]] static i32 hex_value(u8 byte) {
    if (byte >= '0' && byte <= '9') {
        return static_cast(i32, byte - '0');
    }
    if (byte >= 'a' && byte <= 'f') {
        return static_cast(i32, byte - 'a') + 10;
    }
    if (byte >= 'A' && byte <= 'F') {
        return static_cast(i32, byte - 'A') + 10;
    }
    return -1;
}

/**
 * parse two hexadecimal digits following a \x escape sequence.
 *
 * @param parser non-null parser state
 * @param out_byte non-null output receiving the parsed byte
 * @return true when two valid hex digits were consumed
 */
[[nodiscard]] static bool parse_hex_byte(Parser* parser, u8* out_byte) {
    if (parser->cursor + 2 > parser->pattern.len) {
        return false;
    }
    i32 high = hex_value(parser->pattern.ptr[parser->cursor]);
    i32 low = hex_value(parser->pattern.ptr[parser->cursor + 1]);
    if (high < 0 || low < 0) {
        return false;
    }
    *out_byte = u8_from_u32(static_cast(u32, high) * 16U + static_cast(u32, low));
    parser->cursor += 2;
    return true;
}

/**
 * decode a single-letter control escape character.
 *
 * @param codepoint escaped letter
 * @param out_value non-null output receiving the control codepoint
 * @return true when codepoint is a recognized control escape
 */
[[nodiscard]] static bool simple_escape_value(u32 codepoint, u32* out_value) {
    switch (codepoint) {
    case 'n':
        *out_value = '\n';
        return true;
    case 't':
        *out_value = '\t';
        return true;
    case 'r':
        *out_value = '\r';
        return true;
    case 'f':
        *out_value = '\f';
        return true;
    case 'v':
        *out_value = '\v';
        return true;
    default:
        return false;
    }
}

typedef struct {
    u32 codepoint;
    bool is_set;
} ClassItem;

/**
 * parse one character or shorthand escape inside a bracket character class.
 *
 * @param parser non-null parser state
 * @param items non-null range buffer receiving shorthand expansions
 * @param out_item non-null output describing the parsed item
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus parse_class_item(
    Parser* parser,
    ByteBuffer* items,
    ClassItem* out_item
) {
    u64 start = parser->cursor;
    TextToken token = { 0 };
    [[maybe_unused]] bool ok = utf8_decode_next(parser->pattern, parser->cursor, &token);
    assert(ok);
    parser->cursor += token.byte_len;
    out_item->is_set = false;
    if (token.is_raw_byte) {
        return fail_parse(parser, REGEX_ERR_RAW_IN_CLASS, start);
    }
    if (token.codepoint != '\\') {
        out_item->codepoint = token.codepoint;
        return STATUS_OK;
    }
    if (parser->cursor >= parser->pattern.len) {
        return fail_parse(parser, REGEX_ERR_TRAILING_BACKSLASH, start);
    }
    TextToken escaped = { 0 };
    ok = utf8_decode_next(parser->pattern, parser->cursor, &escaped);
    assert(ok);
    parser->cursor += escaped.byte_len;
    if (escaped.is_raw_byte) {
        return fail_parse(parser, REGEX_ERR_RAW_IN_CLASS, start);
    }
    if (is_shorthand_letter(escaped.codepoint)) {
        out_item->is_set = true;
        return push_shorthand(items, u8_from_u32(escaped.codepoint));
    }
    if (simple_escape_value(escaped.codepoint, &out_item->codepoint)) {
        return STATUS_OK;
    }
    if (escaped.codepoint == 'x') {
        u8 byte = 0;
        if (!parse_hex_byte(parser, &byte)) {
            return fail_parse(parser, REGEX_ERR_BAD_ESCAPE, start);
        }
        if (byte >= 0x80U) {
            return fail_parse(parser, REGEX_ERR_RAW_IN_CLASS, start);
        }
        out_item->codepoint = byte;
        return STATUS_OK;
    }
    if (is_ascii_alnum(escaped.codepoint)) {
        return fail_parse(parser, REGEX_ERR_BAD_ESCAPE, start);
    }
    out_item->codepoint = escaped.codepoint;
    return STATUS_OK;
}

/**
 * test whether the next two bytes inside a character class begin a range.
 *
 * @param parser non-null parser state
 * @return true when a hyphen is followed by a character other than closing bracket
 */
[[nodiscard]] static bool class_range_follows(const Parser* parser) {
    if (parser->cursor + 1 >= parser->pattern.len || parser->pattern.ptr[parser->cursor] != '-') {
        return false;
    }
    return parser->pattern.ptr[parser->cursor + 1] != ']';
}

/**
 * parse all items inside a bracket character class up to the closing bracket.
 *
 * @param parser non-null parser state
 * @param open_offset byte offset of the opening bracket for error reporting
 * @param items non-null destination buffer receiving parsed ranges
 * @param out_negate non-null output set to true for negated classes
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus parse_class_body(
    Parser* parser,
    u64 open_offset,
    ByteBuffer* items,
    bool* out_negate
) {
    *out_negate = false;
    if (parser->cursor < parser->pattern.len && parser->pattern.ptr[parser->cursor] == '^') {
        *out_negate = true;
        parser->cursor += 1;
    }
    bool first = true;
    for (;;) {
        if (parser->cursor >= parser->pattern.len) {
            return fail_parse(parser, REGEX_ERR_UNCLOSED_CLASS, open_offset);
        }
        if (parser->pattern.ptr[parser->cursor] == ']' && !first) {
            parser->cursor += 1;
            return STATUS_OK;
        }
        first = false;
        u64 item_offset = parser->cursor;
        ClassItem low = { 0 };
        ExecStatus status = parse_class_item(parser, items, &low);
        if (status != STATUS_OK) {
            return status;
        }
        if (low.is_set) {
            continue;
        }
        u32 high_codepoint = low.codepoint;
        if (class_range_follows(parser)) {
            parser->cursor += 1;
            ClassItem high = { 0 };
            status = parse_class_item(parser, items, &high);
            if (status != STATUS_OK) {
                return status;
            }
            if (high.is_set || high.codepoint < low.codepoint) {
                return fail_parse(parser, REGEX_ERR_BAD_RANGE, item_offset);
            }
            high_codepoint = high.codepoint;
        }
        status = ranges_push(items, low.codepoint, high_codepoint);
        if (status != STATUS_OK) {
            return status;
        }
    }
}

/**
 * parse a bracket character class expression and build its AST node.
 *
 * @param parser non-null parser state
 * @param open_offset byte offset of the opening bracket
 * @param out_atom non-null output receiving the created class node index
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus parse_class(Parser* parser, u64 open_offset, u32* out_atom) {
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(parser->ast->allocator, 0, &items);
    if (status != STATUS_OK) {
        return status;
    }
    bool negate = false;
    status = parse_class_body(parser, open_offset, items, &negate);
    if (status == STATUS_OK) {
        status = finish_class(parser, items, negate, out_atom);
    }
    byte_buffer_destroy(items);
    return status;
}

/**
 * build a character class AST node for a standalone shorthand escape.
 *
 * @param parser non-null parser state
 * @param letter shorthand class selector byte
 * @param out_atom non-null output receiving the created class node index
 * @return execution status; STATUS_OK on success or an allocation error
 */
[[nodiscard]] static ExecStatus shorthand_atom(Parser* parser, u8 letter, u32* out_atom) {
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(parser->ast->allocator, 0, &items);
    if (status != STATUS_OK) {
        return status;
    }
    status = push_shorthand(items, letter);
    if (status == STATUS_OK) {
        status = finish_class(parser, items, false, out_atom);
    }
    byte_buffer_destroy(items);
    return status;
}

/**
 * build an assertion AST node carrying the requested boundary kind.
 *
 * @param parser non-null parser state
 * @param kind boundary assertion kind
 * @param out_atom non-null output receiving the created assertion node index
 * @return execution status from make_node
 */
[[nodiscard]] static ExecStatus assert_atom(Parser* parser, RxAssertKind kind, u32* out_atom) {
    ExecStatus status = make_node(parser, RXN_ASSERT, 0, 0, out_atom);
    if (status != STATUS_OK) {
        return status;
    }
    rx_ast_node_mut(parser->ast, *out_atom)->flag = kind;
    return STATUS_OK;
}

/**
 * parse a backslash escape sequence outside a character class.
 *
 * @param parser non-null parser state
 * @param slash_offset byte offset of the leading backslash
 * @param out_atom non-null output receiving the created AST node index
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus parse_escape(Parser* parser, u64 slash_offset, u32* out_atom) {
    if (parser->cursor >= parser->pattern.len) {
        return fail_parse(parser, REGEX_ERR_TRAILING_BACKSLASH, slash_offset);
    }
    TextToken escaped = { 0 };
    [[maybe_unused]] bool ok = utf8_decode_next(parser->pattern, parser->cursor, &escaped);
    assert(ok);
    parser->cursor += escaped.byte_len;
    if (escaped.is_raw_byte) {
        return make_node(parser, RXN_RAW, escaped.raw_byte, 0, out_atom);
    }
    u32 codepoint = escaped.codepoint;
    if (is_shorthand_letter(codepoint)) {
        return shorthand_atom(parser, u8_from_u32(codepoint), out_atom);
    }
    if (codepoint == 'b') {
        return assert_atom(parser, RXA_WORD, out_atom);
    }
    if (codepoint == 'B') {
        return assert_atom(parser, RXA_NOT_WORD, out_atom);
    }
    u32 simple = 0;
    if (simple_escape_value(codepoint, &simple)) {
        return make_node(parser, RXN_CHAR, simple, 0, out_atom);
    }
    if (codepoint == 'x') {
        u8 byte = 0;
        if (!parse_hex_byte(parser, &byte)) {
            return fail_parse(parser, REGEX_ERR_BAD_ESCAPE, slash_offset);
        }
        RxNodeKind kind = RXN_CHAR;
        if (byte >= 0x80U) {
            kind = RXN_RAW;
        }
        return make_node(parser, kind, byte, 0, out_atom);
    }
    if (is_ascii_alnum(codepoint)) {
        return fail_parse(parser, REGEX_ERR_BAD_ESCAPE, slash_offset);
    }
    return make_node(parser, RXN_CHAR, codepoint, 0, out_atom);
}

/**
 * scan a brace repetition specifier without mutating parser cursor.
 *
 * @param parser non-null parser state positioned on the opening brace
 * @return parsed brace bounds and validity flags
 */
[[nodiscard]] static Braces scan_braces(const Parser* parser) {
    Braces braces = {
        .syntax_ok = false,
        .too_large = false,
        .minimum = 0,
        .maximum = 0,
        .next_offset = parser->cursor,
    };
    u64 index = parser->cursor + 1;
    u32 low = 0;
    u32 high = 0;
    u32 digits = 0;
    while (index < parser->pattern.len) {
        u8 ch = parser->pattern.ptr[index];
        if (ch < '0' || ch > '9') {
            break;
        }
        low = min_u32(low * 10U + static_cast(u32, ch - '0'), 100000U);
        digits += 1;
        index += 1;
    }
    if (digits == 0 || index >= parser->pattern.len) {
        return braces;
    }
    bool open_ended = false;
    u32 high_digits = 0;
    if (parser->pattern.ptr[index] == ',') {
        index += 1;
        while (index < parser->pattern.len) {
            u8 ch = parser->pattern.ptr[index];
            if (ch < '0' || ch > '9') {
                break;
            }
            high = min_u32(high * 10U + static_cast(u32, ch - '0'), 100000U);
            high_digits += 1;
            index += 1;
        }
        open_ended = high_digits == 0;
    } else {
        high = low;
    }
    if (index >= parser->pattern.len || parser->pattern.ptr[index] != '}') {
        return braces;
    }
    bool too_large = low > REGEX_MAX_REPEAT || (!open_ended && high > REGEX_MAX_REPEAT);
    braces.syntax_ok = true;
    braces.too_large = too_large;
    braces.next_offset = index + 1;
    if (!too_large) {
        braces.minimum = u16_from_u32(low);
        u16 max_val = u16_from_u32(high);
        if (open_ended) {
            max_val = RX_REPEAT_INF;
        }
        braces.maximum = max_val;
    }
    return braces;
}

/**
 * wrap an atom node index in a repeat AST node.
 *
 * @param parser non-null parser state
 * @param atom non-null pointer to the target node index, replaced by the repeat node
 * @param minimum minimum repetition count
 * @param maximum maximum repetition count or RX_REPEAT_INF
 * @param greedy true for greedy matching
 * @return execution status from make_node
 */
[[nodiscard]] static ExecStatus wrap_repeat(
    Parser* parser,
    u32* atom,
    u16 minimum,
    u16 maximum,
    bool greedy
) {
    u32 repeat_index = 0;
    ExecStatus status = make_node(parser, RXN_REPEAT, *atom, 0, &repeat_index);
    if (status != STATUS_OK) {
        return status;
    }
    RxNode* node = rx_ast_node_mut(parser->ast, repeat_index);
    node->minimum = minimum;
    node->maximum = maximum;
    node->flag = 0U;
    if (greedy) {
        node->flag = 1U;
    }
    *atom = repeat_index;
    return STATUS_OK;
}

/**
 * consume any quantifier immediately following an atom and wrap the atom node.
 *
 * @param parser non-null parser state
 * @param atom non-null pointer to the parsed atom node index
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus apply_quantifier(Parser* parser, u32* atom) {
    if (parser->cursor >= parser->pattern.len) {
        return STATUS_OK;
    }
    u64 start = parser->cursor;
    u8 byte = parser->pattern.ptr[parser->cursor];
    u16 minimum = 0;
    u16 maximum = 0;
    if (byte == '*') {
        maximum = RX_REPEAT_INF;
        parser->cursor += 1;
    } else if (byte == '+') {
        minimum = 1;
        maximum = RX_REPEAT_INF;
        parser->cursor += 1;
    } else if (byte == '?') {
        maximum = 1;
        parser->cursor += 1;
    } else if (byte == '{') {
        Braces braces = scan_braces(parser);
        if (!braces.syntax_ok) {
            return STATUS_OK;
        }
        if (braces.too_large) {
            return fail_parse(parser, REGEX_ERR_REPEAT_TOO_LARGE, start);
        }
        if (braces.maximum != RX_REPEAT_INF && braces.maximum < braces.minimum) {
            return fail_parse(parser, REGEX_ERR_BAD_REPEAT, start);
        }
        minimum = braces.minimum;
        maximum = braces.maximum;
        parser->cursor = braces.next_offset;
    } else {
        return STATUS_OK;
    }
    bool greedy = true;
    if (parser->cursor < parser->pattern.len && parser->pattern.ptr[parser->cursor] == '?') {
        greedy = false;
        parser->cursor += 1;
    }
    return wrap_repeat(parser, atom, minimum, maximum, greedy);
}

/**
 * convert an unset concatenation accumulator into the shared empty AST node.
 *
 * @param cat accumulated concatenation node index or RX_NONE
 * @return valid node index representing the sequence
 */
[[nodiscard]] static u32 finish_cat(u32 cat) {
    if (cat == RX_NONE) {
        return RX_EMPTY_NODE;
    }
    return cat;
}

/**
 * join two AST nodes under a binary concatenation or alternation node.
 *
 * @param parser non-null parser state
 * @param kind binary node kind (RXN_CAT or RXN_ALT)
 * @param left left operand node index, or RX_NONE
 * @param right right operand node index
 * @param out_index non-null output receiving the combined node index
 * @return execution status from make_node
 */
[[nodiscard]] static ExecStatus join_nodes(
    Parser* parser,
    RxNodeKind kind,
    u32 left,
    u32 right,
    u32* out_index
) {
    if (left == RX_NONE) {
        *out_index = right;
        return STATUS_OK;
    }
    return make_node(parser, kind, left, right, out_index);
}

/**
 * combine the alternation and concatenation accumulators of a group frame.
 *
 * @param parser non-null parser state
 * @param frame non-null frame to finalize
 * @param out_index non-null output receiving the frame root node index
 * @return execution status from join_nodes
 */
[[nodiscard]] static ExecStatus finish_frame(Parser* parser, const Frame* frame, u32* out_index) {
    return join_nodes(parser, RXN_ALT, frame->alt, finish_cat(frame->cat), out_index);
}

/**
 * push a new capturing or non-capturing group frame onto the parser stack.
 *
 * @param parser non-null parser state
 * @param open_offset byte offset of the opening parenthesis
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID
 */
[[nodiscard]] static ExecStatus open_group(Parser* parser, u64 open_offset) {
    if (parser->depth >= REGEX_MAX_NEST) {
        return fail_parse(parser, REGEX_ERR_NESTING, open_offset);
    }
    bool capturing = true;
    if (parser->cursor < parser->pattern.len && parser->pattern.ptr[parser->cursor] == '?') {
        if (parser->cursor + 1 >= parser->pattern.len) {
            return fail_parse(parser, REGEX_ERR_BAD_GROUP_SYNTAX, open_offset);
        }
        if (parser->pattern.ptr[parser->cursor + 1] != ':') {
            return fail_parse(parser, REGEX_ERR_BAD_GROUP_SYNTAX, open_offset);
        }
        capturing = false;
        parser->cursor += 2;
    }
    u32 slot = 0;
    if (capturing) {
        if (parser->ast->group_count + 1 >= REGEX_MAX_GROUPS) {
            return fail_parse(parser, REGEX_ERR_TOO_MANY_GROUPS, open_offset);
        }
        parser->ast->group_count += 1;
        slot = parser->ast->group_count;
    }
    parser->depth += 1;
    parser->stack[parser->depth] = (Frame){
        .alt = RX_NONE,
        .cat = RX_NONE,
        .slot = slot,
        .open_offset = open_offset,
        .capturing = capturing,
    };
    return STATUS_OK;
}

/**
 * pop the active group frame and wrap its body in a group AST node.
 *
 * @param parser non-null parser state
 * @param close_offset byte offset of the closing parenthesis
 * @param out_atom non-null output receiving the created group node index
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus close_group(Parser* parser, u64 close_offset, u32* out_atom) {
    if (parser->depth == 0) {
        return fail_parse(parser, REGEX_ERR_UNMATCHED_PAREN, close_offset);
    }
    Frame frame = parser->stack[parser->depth];
    parser->depth -= 1;
    u32 body = 0;
    ExecStatus status = finish_frame(parser, &frame, &body);
    if (status != STATUS_OK) {
        return status;
    }
    if (!frame.capturing) {
        return make_node(parser, RXN_GROUP, body, 0, out_atom);
    }
    status = make_node(parser, RXN_GROUP, body, frame.slot, out_atom);
    if (status != STATUS_OK) {
        return status;
    }
    rx_ast_node_mut(parser->ast, *out_atom)->flag = 1;
    return STATUS_OK;
}

/**
 * fold the current concatenation branch into the active frame alternation list.
 *
 * @param parser non-null parser state
 * @return execution status from join_nodes
 */
[[nodiscard]] static ExecStatus alternate_branch(Parser* parser) {
    Frame* frame = &parser->stack[parser->depth];
    ExecStatus status =
        join_nodes(parser, RXN_ALT, frame->alt, finish_cat(frame->cat), &frame->alt);
    frame->cat = RX_NONE;
    return status;
}

/**
 * parse one syntax token at the current position into an optional atom node.
 *
 * @param parser non-null parser state
 * @param token decoded UTF-8 or raw byte token
 * @param token_offset starting byte offset of token in the pattern
 * @param out_atom non-null output receiving the created node index, or RX_NONE for grouping ops
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus parse_atom(
    Parser* parser,
    TextToken token,
    u64 token_offset,
    u32* out_atom
) {
    if (token.is_raw_byte) {
        return make_node(parser, RXN_RAW, token.raw_byte, 0, out_atom);
    }
    switch (token.codepoint) {
    case '(':
        return open_group(parser, token_offset);
    case ')':
        return close_group(parser, token_offset, out_atom);
    case '|':
        return alternate_branch(parser);
    case '*':
    case '+':
    case '?':
        return fail_parse(parser, REGEX_ERR_NOTHING_TO_REPEAT, token_offset);
    case '{': {
        parser->cursor = token_offset;
        Braces braces = scan_braces(parser);
        parser->cursor = token_offset + 1;
        if (braces.syntax_ok) {
            return fail_parse(parser, REGEX_ERR_NOTHING_TO_REPEAT, token_offset);
        }
        return make_node(parser, RXN_CHAR, '{', 0, out_atom);
    }
    case '[':
        return parse_class(parser, token_offset, out_atom);
    case '.':
        return make_node(parser, RXN_ANY, 0, 0, out_atom);
    case '^':
        return assert_atom(parser, RXA_BOL, out_atom);
    case '$':
        return assert_atom(parser, RXA_EOL, out_atom);
    case '\\':
        return parse_escape(parser, token_offset, out_atom);
    default:
        return make_node(parser, RXN_CHAR, token.codepoint, 0, out_atom);
    }
}

/**
 * append a parsed atom node to the active frame concatenation sequence.
 *
 * @param parser non-null parser state
 * @param atom node index to append
 * @return execution status from join_nodes
 */
[[nodiscard]] static ExecStatus append_atom(Parser* parser, u32 atom) {
    Frame* frame = &parser->stack[parser->depth];
    return join_nodes(parser, RXN_CAT, frame->cat, atom, &frame->cat);
}

/**
 * parse a pattern slice into an initialized syntax tree.
 *
 * @param ast non-null initialized syntax tree
 * @param pattern pattern bytes to parse
 * @param out_error non-null output receiving parse errors
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus rx_parse(RxAst* ast, ByteSlice pattern, RegexError* out_error) {
    assert(ast != nullptr);
    assert(out_error != nullptr);
    *out_error = (RegexError){ .kind = REGEX_ERR_NONE, .offset = 0 };
    Parser local = {
        .pattern = pattern, .cursor = 0, .ast = ast, .out_error = out_error, .depth = 0
    };
    Parser* parser = &local;
    if (pattern.len > REGEX_MAX_PATTERN) {
        return fail_parse(parser, REGEX_ERR_TOO_LONG, 0);
    }
    parser->stack[0] = (Frame){ .alt = RX_NONE, .cat = RX_NONE, .slot = 0, .open_offset = 0 };
    u32 empty = 0;
    ExecStatus status = make_node(parser, RXN_EMPTY, 0, 0, &empty);
    if (status != STATUS_OK) {
        return status;
    }
    assert(empty == RX_EMPTY_NODE);
    while (parser->cursor < pattern.len) {
        TextToken token = { 0 };
        [[maybe_unused]] bool ok = utf8_decode_next(pattern, parser->cursor, &token);
        assert(ok);
        u64 token_offset = parser->cursor;
        parser->cursor += token.byte_len;
        u32 atom = RX_NONE;
        status = parse_atom(parser, token, token_offset, &atom);
        if (status != STATUS_OK) {
            return status;
        }
        if (atom == RX_NONE) {
            continue;
        }
        status = apply_quantifier(parser, &atom);
        if (status == STATUS_OK) {
            status = append_atom(parser, atom);
        }
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (parser->depth > 0) {
        return fail_parse(
            parser, REGEX_ERR_UNCLOSED_GROUP, parser->stack[parser->depth].open_offset
        );
    }
    return finish_frame(parser, &parser->stack[0], &ast->root);
}
