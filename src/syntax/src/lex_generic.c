/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-30
 */
#include "lex_generic.h"
#include "syntax/language_defaults.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_generic_spec.h"
#include "lex_util.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 GEN_RECORD_LEN = 3;
static constexpr u8 GEN_DEPTH_MAX = 250;
static constexpr u32 GEN_CHAR_ESCAPE_MAX = 12;
static constexpr u32 GEN_PREFIX_MAX = 3;

typedef enum : u8 {
    GEN_MODE_NORMAL = 0,
    GEN_MODE_BLOCK,
    GEN_MODE_QUOTE,
    GEN_MODE_TRIPLE,
    GEN_MODE_LONG_COMMENT,
    GEN_MODE_LONG_STRING,
    GEN_MODE_RAW,
    GEN_MODE_SCALAR,
} GenMode;

static constexpr u8 GEN_MODE_LAST = GEN_MODE_SCALAR;

typedef struct {
    GenMode mode;
    u8 detail;
} GenState;

typedef struct {
    const LangSpec* spec;
    ByteSlice line;
    u32 count;
    u32 first;
    LexOut* out;
    GenState state;
    u32 parent_col;
} GenScanner;

/**
 * return the lowercase form of an ASCII letter, leaving other bytes unchanged.
 *
 * @param byte byte value to fold
 * @return folded byte value
 */
[[nodiscard]] static u8 fold_byte(u8 byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return narrow_u8(static_cast(u32, byte) + static_cast(u32, 'a' - 'A'));
    }
    return byte;
}

/**
 * return the UTF-8 sequence length announced by lead, counting stray bytes as one.
 *
 * @param lead leading byte value
 * @return byte length in the range 1 through 4
 */
[[nodiscard]] static u32 utf8_len(u8 lead) {
    if (lead >= 0xF0U && lead <= 0xF7U) {
        return 4;
    }
    if (lead >= 0xE0U && lead < 0xF0U) {
        return 3;
    }
    if (lead >= 0xC0U && lead < 0xE0U) {
        return 2;
    }
    return 1;
}

/**
 * test whether target occurs in a null-terminated character list.
 *
 * @param chars null-terminated candidate character list, or nullptr
 * @param target byte value to locate
 * @return true when target appears in chars
 */
[[nodiscard]] static bool has_char(const char* chars, u8 target) {
    if (chars == nullptr || target == 0) {
        return false;
    }
    for (const char* cursor = chars; *cursor != '\0'; cursor += 1) {
        if (static_cast(u8, *cursor) == target) {
            return true;
        }
    }
    return false;
}

/**
 * look up the quoting rule matching target in spec.
 *
 * @param spec language specification table
 * @param target quote delimiter byte
 * @return matching quote rule, or nullptr when absent
 */
[[nodiscard]] static const QuoteRule* find_rule(const LangSpec* spec, u8 target) {
    if (spec->quotes == nullptr || target == 0) {
        return nullptr;
    }
    for (const QuoteRule* rule = spec->quotes; rule->quote != 0; rule += 1) {
        if (rule->quote == target) {
            return rule;
        }
    }
    return nullptr;
}

/**
 * test whether target can open a string or character literal in spec.
 *
 * @param spec language specification table
 * @param target candidate opening byte
 * @return true when target matches a quote rule or char_quote
 */
[[nodiscard]] static bool is_quote_start(const LangSpec* spec, u8 target) {
    return find_rule(spec, target) != nullptr
           || (spec->char_quote != 0 && target == spec->char_quote);
}

/**
 * test whether byte can begin an identifier under spec.
 *
 * @param spec language specification table
 * @param byte byte value to classify
 * @return true for ASCII letters, underscore, non-ASCII bytes, or '$' when enabled
 */
[[nodiscard]] static bool is_ident_start(const LangSpec* spec, u8 byte) {
    return lex_is_alpha(byte) || byte == '_' || byte >= 0x80U
           || (spec->ident_dollar && byte == '$');
}

/**
 * test whether byte can continue an identifier under spec.
 *
 * @param spec language specification table
 * @param byte byte value to classify
 * @return true for identifier start bytes, digits, or '-' when enabled
 */
[[nodiscard]] static bool is_ident_byte(const LangSpec* spec, u8 byte) {
    return is_ident_start(spec, byte) || lex_is_digit(byte) || (spec->ident_dash && byte == '-');
}

/**
 * match pattern at offset within scanner->line without reading past scanner->count.
 *
 * @param scanner generic scanner state
 * @param offset starting byte offset
 * @param pattern null-terminated delimiter literal, or nullptr
 * @return length of pattern on match, or zero otherwise
 */
[[nodiscard]] static u32 match_at(const GenScanner* scanner, u32 offset, const char* pattern) {
    if (pattern == nullptr) {
        return 0;
    }
    u32 step = 0;
    while (pattern[step] != '\0') {
        if (offset + step >= scanner->count) {
            return 0;
        }
        if (scanner->line.ptr[offset + step] != static_cast(u8, pattern[step])) {
            return 0;
        }
        step += 1U;
    }
    return step;
}

/**
 * compare word against pattern, optionally folding ASCII case on word.
 *
 * @param pattern null-terminated lowercase pattern
 * @param word candidate word byte slice
 * @param fold true to fold ASCII uppercase letters in word
 * @return true when word equals pattern
 */
[[nodiscard]] static bool word_equals(const char* pattern, ByteSlice word, bool fold) {
    for (u64 index = 0; index < word.len; index += 1U) {
        u8 want = static_cast(u8, pattern[index]);
        if (want == 0) {
            return false;
        }
        u8 have = word.ptr[index];
        if (fold) {
            have = fold_byte(have);
        }
        if (have != want) {
            return false;
        }
    }
    return pattern[word.len] == '\0';
}

/**
 * test whether word matches any entry in a nullptr-terminated word list.
 *
 * @param list nullptr-terminated array of word literals, or nullptr
 * @param word candidate word byte slice
 * @param fold true for case-insensitive matching
 * @return true when word matches an entry
 */
[[nodiscard]] static bool word_in(const char* const* list, ByteSlice word, bool fold) {
    if (list == nullptr) {
        return false;
    }
    for (u32 index = 0; list[index] != nullptr; index += 1U) {
        if (word_equals(list[index], word, fold)) {
            return true;
        }
    }
    return false;
}

/**
 * return the nearest non-blank byte before offset, or zero at the start of the line.
 *
 * @param scanner generic scanner state
 * @param offset exclusive search boundary
 * @return preceding non-blank byte, or zero when none exists
 */
[[nodiscard]] static u8 prev_byte(const GenScanner* scanner, u32 offset) {
    u32 cursor = offset;
    while (cursor > 0) {
        cursor -= 1U;
        if (!lex_is_blank(scanner->line.ptr[cursor])) {
            return scanner->line.ptr[cursor];
        }
    }
    return 0;
}

typedef struct {
    u32 start;
    u32 from;
} ScanSpan;

/** scan a non-nesting Pascal parenthesis comment across lines. */
[[nodiscard]] static u32 scan_pascal_comment(GenScanner* scanner, ScanSpan span) {
    u32 cursor = span.from;
    while (cursor + 1U < scanner->count) {
        if (scanner->line.ptr[cursor] == '*' && scanner->line.ptr[cursor + 1U] == ')') {
            u32 end = cursor + 2U;
            lex_out_push(scanner->out, span.start, end, TOKEN_COMMENT);
            scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
            return end;
        }
        cursor += 1U;
    }
    if (span.start < scanner->count) {
        lex_out_push(scanner->out, span.start, scanner->count, TOKEN_COMMENT);
    }
    scanner->state = (GenState){ .mode = GEN_MODE_BLOCK, .detail = GEN_DEPTH_MAX };
    return scanner->count;
}

/**
 * scan a block comment supporting optional nesting and update scanner->state.
 *
 * @param scanner mutable generic scanner state
 * @param span inclusive span start and body search start offsets
 * @param depth_in incoming nesting depth
 * @return exclusive end offset of the emitted comment span
 */
[[nodiscard]] static u32 scan_block(GenScanner* scanner, ScanSpan span, u8 depth_in) {
    const LangSpec* spec = scanner->spec;
    u32 depth = depth_in;
    u32 cursor = span.from;
    while (cursor < scanner->count) {
        u32 close_len = match_at(scanner, cursor, spec->block_close);
        if (close_len > 0) {
            cursor += close_len;
            depth -= 1U;
            if (depth == 0) {
                lex_out_push(scanner->out, span.start, cursor, TOKEN_COMMENT);
                scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
                return cursor;
            }
            continue;
        }
        u32 open_len = 0;
        if (spec->nest_blocks) {
            open_len = match_at(scanner, cursor, spec->block_open);
        }
        if (open_len > 0) {
            if (depth < GEN_DEPTH_MAX) {
                depth += 1U;
            }
            cursor += open_len;
            continue;
        }
        cursor += 1U;
    }
    if (span.start < scanner->count) {
        lex_out_push(scanner->out, span.start, scanner->count, TOKEN_COMMENT);
    }
    scanner->state = (GenState){ .mode = GEN_MODE_BLOCK, .detail = narrow_u8(depth) };
    return scanner->count;
}

/**
 * scan a quoted string according to rule and update scanner->state.
 *
 * @param scanner mutable generic scanner state
 * @param start inclusive span start offset including any prefix
 * @param from inclusive search start offset inside the string body
 * @param rule quote rule describing multiline and raw behavior
 * @return exclusive end offset of the emitted string span
 */
[[nodiscard]] static u32 scan_quote(
    GenScanner* scanner,
    u32 start,
    u32 from,
    const QuoteRule* rule
) {
    u32 cursor = from;
    while (cursor < scanner->count) {
        u8 byte = scanner->line.ptr[cursor];
        if (byte == '\\' && !rule->raw) {
            if (cursor + 1U >= scanner->count) {
                lex_out_push(scanner->out, start, scanner->count, TOKEN_STRING);
                scanner->state = (GenState){ .mode = GEN_MODE_QUOTE, .detail = rule->quote };
                return scanner->count;
            }
            cursor += 2U;
            continue;
        }
        if (byte == rule->quote) {
            bool doubled =
                rule->raw && cursor + 1U < scanner->count && scanner->line.ptr[cursor + 1U] == byte;
            if (doubled) {
                cursor += 2U;
                continue;
            }
            lex_out_push(scanner->out, start, cursor + 1U, TOKEN_STRING);
            scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
            return cursor + 1U;
        }
        cursor += 1U;
    }
    if (start < scanner->count) {
        lex_out_push(scanner->out, start, scanner->count, TOKEN_STRING);
    }
    if (rule->multiline) {
        scanner->state = (GenState){ .mode = GEN_MODE_QUOTE, .detail = rule->quote };
    } else {
        scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
    }
    return scanner->count;
}

/**
 * test whether three consecutive quote bytes fit and match starting at offset.
 *
 * @param scanner generic scanner state
 * @param offset starting byte offset
 * @param quote quote delimiter byte
 * @return true when three matching quotes start at offset
 */
[[nodiscard]] static bool is_triple_quote(const GenScanner* scanner, u32 offset, u8 quote) {
    if (offset + 2U >= scanner->count || scanner->line.ptr[offset] != quote) {
        return false;
    }
    return scanner->line.ptr[offset + 1U] == quote && scanner->line.ptr[offset + 2U] == quote;
}

/**
 * scan a triple-quoted multiline string and update scanner->state.
 *
 * @param scanner mutable generic scanner state
 * @param span inclusive span start and body search start offsets
 * @param quote delimiter quote byte
 * @return exclusive end offset of the emitted string span
 */
[[nodiscard]] static u32 scan_triple(GenScanner* scanner, ScanSpan span, u8 quote) {
    u32 cursor = span.from;
    while (cursor < scanner->count) {
        u8 byte = scanner->line.ptr[cursor];
        if (byte == '\\') {
            cursor += 2U;
            continue;
        }
        if (is_triple_quote(scanner, cursor, quote)) {
            lex_out_push(scanner->out, span.start, cursor + 3U, TOKEN_STRING);
            scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
            return cursor + 3U;
        }
        cursor += 1U;
    }
    if (span.start < scanner->count) {
        lex_out_push(scanner->out, span.start, scanner->count, TOKEN_STRING);
    }
    scanner->state = (GenState){ .mode = GEN_MODE_TRIPLE, .detail = quote };
    return scanner->count;
}

/**
 * parse a lua long bracket opener starting at offset and store its equals count.
 *
 * @param scanner generic scanner state
 * @param offset offset of the opening '['
 * @param level non-null output receiving the bracket level
 * @return offset immediately after the second '[', or zero when not an opener
 */
[[nodiscard]] static u32 long_open(const GenScanner* scanner, u32 offset, u8* level) {
    if (offset >= scanner->count || scanner->line.ptr[offset] != '[') {
        return 0;
    }
    u32 cursor = offset + 1U;
    u32 equals = 0;
    while (cursor < scanner->count && scanner->line.ptr[cursor] == '=') {
        equals += 1U;
        cursor += 1U;
    }
    if (cursor >= scanner->count || scanner->line.ptr[cursor] != '[') {
        return 0;
    }
    if (equals > GEN_DEPTH_MAX) {
        return 0;
    }
    *level = narrow_u8(equals);
    return cursor + 1U;
}

/**
 * return the exclusive end offset of a lua long closing bracket at cursor, or zero on mismatch.
 *
 * @param line source line slice being scanned
 * @param count length of line to inspect
 * @param cursor offset of a candidate opening ']' byte
 * @param level equals count required before the closing ']'
 * @return offset immediately after the closing ']', or zero when no match starts at cursor
 */
[[nodiscard]] static u32 match_long_close(ByteSlice line, u32 count, u32 cursor, u8 level) {
    if (line.ptr[cursor] != ']') {
        return 0;
    }
    u32 probe = cursor + 1U;
    u32 equals = 0;
    while (probe < count && equals < level) {
        if (line.ptr[probe] != '=') {
            return 0;
        }
        equals += 1U;
        probe += 1U;
    }
    if (equals != level || probe >= count) {
        return 0;
    }
    if (line.ptr[probe] != ']') {
        return 0;
    }
    return probe + 1U;
}

/**
 * scan a lua long bracket comment or string up to the matching closing level.
 *
 * @param scanner mutable generic scanner state
 * @param span inclusive span start and body search start offsets
 * @param level equals count required in the closer
 * @param is_comment true to style as comment, false for string
 * @return exclusive end offset of the emitted span
 */
[[nodiscard]] static u32 scan_long(GenScanner* scanner, ScanSpan span, u8 level, bool is_comment) {
    TokenKind kind = TOKEN_STRING;
    GenMode open_mode = GEN_MODE_LONG_STRING;
    if (is_comment) {
        kind = TOKEN_COMMENT;
        open_mode = GEN_MODE_LONG_COMMENT;
    }
    u32 cursor = span.from;
    while (cursor < scanner->count) {
        u32 close_end = match_long_close(scanner->line, scanner->count, cursor, level);
        if (close_end > 0) {
            lex_out_push(scanner->out, span.start, close_end, kind);
            scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
            return close_end;
        }
        cursor += 1U;
    }
    if (span.start < scanner->count) {
        lex_out_push(scanner->out, span.start, scanner->count, kind);
    }
    scanner->state = (GenState){ .mode = open_mode, .detail = level };
    return scanner->count;
}

/**
 * scan a rust raw string closing at a quote followed by hashes '#' characters.
 *
 * @param scanner mutable generic scanner state
 * @param span inclusive span start and body search start offsets
 * @param hashes number of closing '#' characters required
 * @return exclusive end offset of the emitted string span
 */
[[nodiscard]] static u32 scan_raw(GenScanner* scanner, ScanSpan span, u8 hashes) {
    u32 cursor = span.from;
    while (cursor < scanner->count) {
        if (scanner->line.ptr[cursor] == '"') {
            u32 probe = cursor + 1U;
            u32 seen = 0;
            while (probe < scanner->count && seen < hashes) {
                if (scanner->line.ptr[probe] != '#') {
                    break;
                }
                seen += 1U;
                probe += 1U;
            }
            if (seen == hashes) {
                lex_out_push(scanner->out, span.start, probe, TOKEN_STRING);
                scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
                return probe;
            }
        }
        cursor += 1U;
    }
    if (span.start < scanner->count) {
        lex_out_push(scanner->out, span.start, scanner->count, TOKEN_STRING);
    }
    scanner->state = (GenState){ .mode = GEN_MODE_RAW, .detail = hashes };
    return scanner->count;
}

/**
 * continue or close a yaml block scalar based on line indentation relative to parent.
 *
 * @param scanner mutable generic scanner state
 * @param parent indentation column of the block scalar header line
 * @return line end while inside the scalar, or zero when normal lexing resumes
 */
[[nodiscard]] static u32 scan_scalar(GenScanner* scanner, u32 parent) {
    if (scanner->first >= scanner->count) {
        scanner->state = (GenState){ .mode = GEN_MODE_SCALAR, .detail = narrow_u8(parent) };
        return scanner->count;
    }
    if (scanner->first > parent) {
        lex_out_push(scanner->out, scanner->first, scanner->count, TOKEN_STRING);
        scanner->state = (GenState){ .mode = GEN_MODE_SCALAR, .detail = narrow_u8(parent) };
        return scanner->count;
    }
    scanner->state = (GenState){ .mode = GEN_MODE_NORMAL };
    return 0;
}

/**
 * style a character literal or advance past a rust lifetime or label.
 *
 * @param scanner mutable generic scanner state
 * @param start inclusive span start offset including any prefix
 * @param quote_at offset of the opening single quote
 * @return exclusive end offset of the literal or lifetime token
 */
[[nodiscard]] static u32 lex_char(GenScanner* scanner, u32 start, u32 quote_at) {
    const LangSpec* spec = scanner->spec;
    u32 body = quote_at + 1U;
    if (body >= scanner->count) {
        return quote_at + 1U;
    }
    u8 byte = scanner->line.ptr[body];
    u32 probe = body;
    if (byte == '\\') {
        probe = body + 2U;
        u32 limit = min_u32(scanner->count, body + GEN_CHAR_ESCAPE_MAX);
        while (probe < limit && scanner->line.ptr[probe] != '\'') {
            probe += 1U;
        }
    } else if (byte != '\'') {
        probe = body + utf8_len(byte);
    }
    if (probe > body && probe < scanner->count) {
        if (scanner->line.ptr[probe] == '\'') {
            lex_out_push(scanner->out, start, probe + 1U, TOKEN_STRING);
            return probe + 1U;
        }
    }
    u32 end = quote_at + 1U;
    while (end < scanner->count && is_ident_byte(spec, scanner->line.ptr[end])) {
        end += 1U;
    }
    return end;
}

/**
 * open a triple-quoted string, regular string, or character literal at quote_at.
 *
 * @param scanner mutable generic scanner state
 * @param start inclusive span start offset including any prefix
 * @param quote_at offset of the opening quote byte
 * @return exclusive end offset of the emitted token
 */
[[nodiscard]] static u32 lex_string_at(GenScanner* scanner, u32 start, u32 quote_at) {
    const LangSpec* spec = scanner->spec;
    u8 quote = scanner->line.ptr[quote_at];
    if (has_char(spec->triples, quote) && is_triple_quote(scanner, quote_at, quote)) {
        ScanSpan span = { .start = start, .from = quote_at + 3U };
        return scan_triple(scanner, span, quote);
    }
    const QuoteRule* rule = find_rule(spec, quote);
    if (rule == nullptr) {
        return lex_char(scanner, start, quote_at);
    }
    return scan_quote(scanner, start, quote_at + 1U, rule);
}

/** test whether the dashes before offset belong to an Agda name such as "-->". */
[[nodiscard]] static bool agda_operator(const GenScanner* scanner, u32 offset) {
    u32 cursor = offset;
    while (cursor < scanner->count && scanner->line.ptr[cursor] == '-') {
        cursor += 1U;
    }
    return cursor < scanner->count && language_agda_name(scanner->line.ptr[cursor]);
}

/**
 * lex a line comment, long bracket comment, or block comment starting at offset.
 *
 * @param scanner mutable generic scanner state
 * @param offset current byte offset
 * @return next offset after the comment, or zero when no comment begins at offset
 */
[[nodiscard]] static u32 lex_comment(GenScanner* scanner, u32 offset) {
    const LangSpec* spec = scanner->spec;
    if (spec->pascal_paren_comments && match_at(scanner, offset, "(*") > 0U) {
        return scan_pascal_comment(scanner, (ScanSpan){ .start = offset, .from = offset + 2U });
    }
    u32 open_len = match_at(scanner, offset, spec->block_open);
    if (open_len > 0) {
        ScanSpan span = { .start = offset, .from = offset + open_len };
        return scan_block(scanner, span, 1);
    }
    if (spec->line_comments != nullptr) {
        for (u32 index = 0; spec->line_comments[index] != nullptr; index += 1U) {
            u32 length = match_at(scanner, offset, spec->line_comments[index]);
            if (length == 0) {
                continue;
            }
            if (spec->line_comment_exclude != nullptr) {
                u32 excluded = match_at(scanner, offset + length, spec->line_comment_exclude);
                if (excluded > 0U) {
                    continue;
                }
            }
            if (spec->agda_line_comment && agda_operator(scanner, offset + length)) {
                continue;
            }
            if (spec->line_comment_symbols && offset + length < scanner->count) {
                u8 next = scanner->line.ptr[offset + length];
                bool symbol = next >= 0x21U && next <= 0x2fU;
                symbol = symbol || (next >= 0x3aU && next <= 0x40U);
                symbol = symbol || (next >= 0x5bU && next <= 0x60U);
                symbol = symbol || (next >= 0x7bU && next <= 0x7eU);
                if (symbol) {
                    continue;
                }
            }
            if (spec->comment_after_blank && offset > 0) {
                if (!lex_is_blank(scanner->line.ptr[offset - 1U])) {
                    continue;
                }
            }
            u8 level = 0;
            u32 after = 0;
            if (spec->long_brackets) {
                after = long_open(scanner, offset + length, &level);
            }
            if (after > 0) {
                ScanSpan span = { .start = offset, .from = after };
                return scan_long(scanner, span, level, true);
            }
            lex_out_push(scanner->out, offset, scanner->count, TOKEN_COMMENT);
            return scanner->count;
        }
    }
    return 0;
}

/**
 * test whether a yaml value may begin at offset so apostrophes inside text stay plain.
 *
 * @param scanner generic scanner state
 * @param offset candidate quote byte offset
 * @return true when the preceding non-blank byte permits a quoted yaml value
 */
[[nodiscard]] static bool value_position(const GenScanner* scanner, u32 offset) {
    u8 prev = prev_byte(scanner, offset);
    return prev == 0 || prev == ':' || prev == '-' || prev == ',' || prev == '[' || prev == '{'
           || prev == '?';
}

/**
 * lex a long bracket string, quoted string, or character literal beginning at offset.
 *
 * @param scanner mutable generic scanner state
 * @param offset current byte offset
 * @param byte byte at offset
 * @return next offset after the literal, or zero when none starts at offset
 */
[[nodiscard]] static u32 lex_quoted(GenScanner* scanner, u32 offset, u8 byte) {
    const LangSpec* spec = scanner->spec;
    if (spec->long_brackets && byte == '[') {
        u8 level = 0;
        u32 after = long_open(scanner, offset, &level);
        if (after > 0) {
            ScanSpan span = { .start = offset, .from = after };
            return scan_long(scanner, span, level, false);
        }
        return 0;
    }
    if (!is_quote_start(spec, byte)) {
        return 0;
    }
    if (spec->quotes_at_value && !value_position(scanner, offset)) {
        return 0;
    }
    if (spec->char_quote_exact && byte == spec->char_quote) {
        if (offset + 2U >= scanner->count || scanner->line.ptr[offset + 2U] != byte) {
            return 0;
        }
    }
    return lex_string_at(scanner, offset, offset);
}

/**
 * test whether byte at offset starts a decorator annotation under spec.
 *
 * @param scanner generic scanner state
 * @param offset current byte offset
 * @param byte byte at offset
 * @return true when a decorator begins at offset
 */
[[nodiscard]] static bool starts_decorator(const GenScanner* scanner, u32 offset, u8 byte) {
    const LangSpec* spec = scanner->spec;
    if (spec->decorator == 0 || byte != spec->decorator) {
        return false;
    }
    if (offset + 1U >= scanner->count) {
        return false;
    }
    u8 next = scanner->line.ptr[offset + 1U];
    return lex_is_alpha(next) || next == '_';
}

/**
 * test whether byte can continue a decorator annotation name.
 *
 * @param byte byte value to classify
 * @return true for ASCII alphanumerics, underscore, or dot
 */
[[nodiscard]] static bool is_decorator_byte(u8 byte) {
    if (lex_is_alnum(byte)) {
        return true;
    }
    return byte == '_' || byte == '.';
}

/**
 * lex a decorator annotation or bracketed rust attribute beginning at offset.
 *
 * @param scanner mutable generic scanner state
 * @param offset current byte offset
 * @param byte byte at offset
 * @return next offset after the annotation, or zero when none matches
 */
[[nodiscard]] static u32 lex_annotation(GenScanner* scanner, u32 offset, u8 byte) {
    const LangSpec* spec = scanner->spec;
    if (starts_decorator(scanner, offset, byte)) {
        if (spec->decorator_line_start && offset != scanner->first) {
            return 0;
        }
        u32 cursor = offset + 1U;
        while (cursor < scanner->count && is_decorator_byte(scanner->line.ptr[cursor])) {
            cursor += 1U;
        }
        lex_out_push(scanner->out, offset, cursor, TOKEN_PROPERTY);
        return cursor;
    }
    if (spec->attributes && byte == '#') {
        u32 cursor = offset + 1U;
        if (cursor < scanner->count && scanner->line.ptr[cursor] == '!') {
            cursor += 1U;
        }
        if (cursor >= scanner->count || scanner->line.ptr[cursor] != '[') {
            return 0;
        }
        u32 depth = 0;
        while (cursor < scanner->count) {
            u8 current = scanner->line.ptr[cursor];
            cursor += 1U;
            if (current == '[') {
                depth += 1U;
            } else if (current == ']') {
                depth -= 1U;
                if (depth == 0) {
                    break;
                }
            }
        }
        lex_out_push(scanner->out, offset, cursor, TOKEN_PROPERTY);
        return cursor;
    }
    return 0;
}

/**
 * lex a make variable reference beginning at '$'.
 *
 * @param scanner mutable generic scanner state
 * @param offset offset of the leading '$'
 * @return exclusive end offset of the variable reference
 */
[[nodiscard]] static u32 make_ref(GenScanner* scanner, u32 offset) {
    u32 body = offset + 1U;
    if (body >= scanner->count) {
        return offset + 1U;
    }
    u8 next = scanner->line.ptr[body];
    u32 end = 0;
    if (next == '(' || next == '{') {
        u8 closer = '}';
        if (next == '(') {
            closer = ')';
        }
        u32 depth = 1;
        end = body + 1U;
        while (end < scanner->count && depth > 0) {
            if (scanner->line.ptr[end] == next) {
                depth += 1U;
            } else if (scanner->line.ptr[end] == closer) {
                depth -= 1U;
            }
            end += 1U;
        }
    } else {
        end = min_u32(body + utf8_len(next), scanner->count);
    }
    lex_out_push(scanner->out, offset, end, TOKEN_VARIABLE);
    return end;
}

/**
 * test whether byte is a yaml block scalar modifier character.
 *
 * @param byte byte value to classify
 * @return true for '-', '+', or an ASCII digit
 */
[[nodiscard]] static bool is_scalar_mod(u8 byte) {
    if (lex_is_digit(byte)) {
        return true;
    }
    return byte == '-' || byte == '+';
}

/**
 * test whether prev permits a yaml block scalar header immediately after it.
 *
 * @param prev nearest preceding non-blank byte or zero at line start
 * @return true for line start, ':', '-', or '?'
 */
[[nodiscard]] static bool is_scalar_prev(u8 prev) {
    switch (prev) {
    case 0:
    case ':':
    case '-':
    case '?':
        return true;
    default:
        return false;
    }
}

/**
 * test whether a yaml '|' or '>' indicator introduces a block scalar header.
 *
 * @param scanner generic scanner state
 * @param offset offset of the '|' or '>' byte
 * @param end non-null output receiving the header end offset
 * @return true when the line tail contains only modifiers, blanks, or a comment
 */
[[nodiscard]] static bool scalar_header(const GenScanner* scanner, u32 offset, u32* end) {
    u32 cursor = offset + 1U;
    while (cursor < scanner->count && is_scalar_mod(scanner->line.ptr[cursor])) {
        cursor += 1U;
    }
    u32 after = lex_skip_blanks(scanner->line, cursor, scanner->count);
    if (after < scanner->count) {
        if (scanner->line.ptr[after] != '#' || after == cursor) {
            return false;
        }
    }
    if (!is_scalar_prev(prev_byte(scanner, offset))) {
        return false;
    }
    *end = cursor;
    return true;
}

/**
 * test whether byte starts a yaml anchor, alias, or tag token.
 *
 * @param byte byte value to classify
 * @return true for '&', '*', or '!'
 */
[[nodiscard]] static bool is_yaml_sigil(u8 byte) {
    return byte == '&' || byte == '*' || byte == '!';
}

/**
 * test whether byte terminates a yaml anchor, alias, or tag token.
 *
 * @param byte byte value to classify
 * @return true for blanks, ',', ']', or '}'
 */
[[nodiscard]] static bool is_yaml_sigil_stop(u8 byte) {
    if (lex_is_blank(byte)) {
        return true;
    }
    switch (byte) {
    case ',':
    case ']':
    case '}':
        return true;
    default:
        return false;
    }
}

/**
 * lex language-specific yaml or make constructs beginning at offset.
 *
 * @param scanner mutable generic scanner state
 * @param offset current byte offset
 * @param byte byte at offset
 * @return next offset after the construct, or zero when none matches
 */
[[nodiscard]] static u32 lex_special(GenScanner* scanner, u32 offset, u8 byte) {
    const LangSpec* spec = scanner->spec;
    switch (spec->style) {
    case LANG_STYLE_CODE:
        return 0;
    case LANG_STYLE_MAKE:
        if (byte == '$') {
            return make_ref(scanner, offset);
        }
        return 0;
    case LANG_STYLE_YAML:
        break;
    }
    bool at_word = offset == 0 || lex_is_blank(scanner->line.ptr[offset - 1U]);
    bool has_next = offset + 1U < scanner->count && !lex_is_blank(scanner->line.ptr[offset + 1U]);
    const bool sigil_ready = at_word && has_next;
    if (is_yaml_sigil(byte) && sigil_ready) {
        u32 cursor = offset + 1U;
        while (cursor < scanner->count && !is_yaml_sigil_stop(scanner->line.ptr[cursor])) {
            cursor += 1U;
        }
        TokenKind kind = TOKEN_VARIABLE;
        if (byte == '!') {
            kind = TOKEN_TYPE;
        }
        lex_out_push(scanner->out, offset, cursor, kind);
        return cursor;
    }
    u32 header_end = 0;
    const bool is_block = byte == '|' || byte == '>';
    if (is_block && scalar_header(scanner, offset, &header_end)) {
        lex_out_push(scanner->out, offset, header_end, TOKEN_OPERATOR);
        scanner->state =
            (GenState){ .mode = GEN_MODE_SCALAR, .detail = narrow_u8(scanner->parent_col) };
        return header_end;
    }
    return 0;
}

/**
 * test whether offset starts a 0x or 0X hexadecimal literal prefix.
 *
 * @param scanner generic scanner state
 * @param offset starting byte offset of the number
 * @return true when a hex prefix appears at offset
 */
[[nodiscard]] static bool is_hex_start(const GenScanner* scanner, u32 offset) {
    if (scanner->line.ptr[offset] != '0' || offset + 1U >= scanner->count) {
        return false;
    }
    u8 next = scanner->line.ptr[offset + 1U];
    return next == 'x' || next == 'X';
}

/**
 * test whether the byte immediately after cursor is an ASCII decimal digit.
 *
 * @param scanner generic scanner state
 * @param cursor current byte offset
 * @return true when cursor + 1 is in bounds and holds a digit
 */
[[nodiscard]] static bool has_digit_after(const GenScanner* scanner, u32 cursor) {
    if (cursor + 1U >= scanner->count) {
        return false;
    }
    return lex_is_digit(scanner->line.ptr[cursor + 1U]);
}

/**
 * test whether cursor sits on a signed decimal exponent marker such as e+1.
 *
 * @param scanner generic scanner state
 * @param cursor current byte offset
 * @param hex true when scanning a hexadecimal literal
 * @return true when e/E followed by +/- and a digit starts at cursor
 */
[[nodiscard]] static bool is_exponent_sign(const GenScanner* scanner, u32 cursor, bool hex) {
    if (hex || cursor + 2U >= scanner->count) {
        return false;
    }
    u8 byte = scanner->line.ptr[cursor];
    if (byte != 'e' && byte != 'E') {
        return false;
    }
    u8 sign = scanner->line.ptr[cursor + 1U];
    if (sign != '+' && sign != '-') {
        return false;
    }
    return lex_is_digit(scanner->line.ptr[cursor + 2U]);
}

/**
 * scan a numeric literal starting at offset and emit TOKEN_NUMBER.
 *
 * @param scanner mutable generic scanner state
 * @param offset starting byte offset of the number
 * @return exclusive end offset of the number token
 */
[[nodiscard]] static u32 lex_number(GenScanner* scanner, u32 offset) {
    u32 cursor = offset;
    bool hex = is_hex_start(scanner, offset);
    while (cursor < scanner->count) {
        u8 byte = scanner->line.ptr[cursor];
        bool dot_digit = byte == '.' && has_digit_after(scanner, cursor);
        bool ident_char = lex_is_alnum(byte) || byte == '_';
        if (is_exponent_sign(scanner, cursor, hex)) {
            cursor += 2U;
        } else if (dot_digit || ident_char) {
            cursor += 1U;
        } else {
            break;
        }
    }
    lex_out_push(scanner->out, offset, cursor, TOKEN_NUMBER);
    return cursor;
}

/**
 * test whether byte at offset begins a numeric literal under spec.
 *
 * @param scanner generic scanner state
 * @param offset current byte offset
 * @param byte byte at offset
 * @return true when a numeric literal starts at offset
 */
[[nodiscard]] static bool starts_number(const GenScanner* scanner, u32 offset, u8 byte) {
    if (!scanner->spec->numbers) {
        return false;
    }
    if (lex_is_digit(byte)) {
        return true;
    }
    if (byte != '.' || !has_digit_after(scanner, offset)) {
        return false;
    }
    u8 before = ' ';
    if (offset > 0) {
        before = scanner->line.ptr[offset - 1U];
    }
    return !is_ident_byte(scanner->spec, before) && before != ')' && before != ']';
}

/**
 * classify an identifier beginning with an uppercase ASCII letter as type or constant.
 *
 * @param word non-empty identifier byte slice starting with 'A'..'Z'
 * @return resolved token kind: TOKEN_TYPE, TOKEN_CONSTANT, or TOKEN_PLAIN
 */
[[nodiscard]] static TokenKind classify_case_word(ByteSlice word) {
    bool has_lower = false;
    bool all_caps = true;
    for (u64 index = 0; index < word.len; index += 1U) {
        u8 byte = word.ptr[index];
        const bool is_lower = byte >= 'a' && byte <= 'z';
        if (is_lower || byte >= 0x80U) {
            has_lower = true;
        }
        const bool is_upper = byte >= 'A' && byte <= 'Z';
        const bool is_caps_tail = lex_is_digit(byte) || byte == '_';
        if (!is_upper && !is_caps_tail) {
            all_caps = false;
        }
    }
    if (has_lower || word.len == 1U) {
        return TOKEN_TYPE;
    }
    if (all_caps) {
        return TOKEN_CONSTANT;
    }
    return TOKEN_PLAIN;
}

/**
 * classify an identifier word using spec word groups, capitalization rules, and call syntax.
 *
 * @param scanner generic scanner state
 * @param start inclusive start offset of the identifier
 * @param end exclusive end offset of the identifier
 * @return resolved token kind
 */
[[nodiscard]] static TokenKind classify_word(const GenScanner* scanner, u32 start, u32 end) {
    const LangSpec* spec = scanner->spec;
    ByteSlice word = slice_sub(scanner->line, start, end);
    if (spec->first_word_only) {
        bool at_first =
            start == scanner->first
            || (start == scanner->first + 1U && scanner->line.ptr[scanner->first] == '-');
        if (!at_first || scanner->line.ptr[0] == '\t') {
            return TOKEN_PLAIN;
        }
    }
    for (u32 group = 0; group < LANG_GROUPS_MAX; group += 1U) {
        if (word_in(spec->groups[group].words, word, spec->fold_case)) {
            return spec->groups[group].kind;
        }
    }
    u8 lead = word.ptr[0];
    const bool upper_lead = lead >= 'A' && lead <= 'Z';
    if (spec->case_classes && upper_lead) {
        TokenKind case_kind = classify_case_word(word);
        if (case_kind != TOKEN_PLAIN) {
            return case_kind;
        }
    }
    u8 after = 0;
    if (end < scanner->count) {
        after = scanner->line.ptr[end];
    }
    if (spec->calls && after == '(') {
        return TOKEN_FUNCTION;
    }
    if (spec->bang_calls && after == '!') {
        const bool is_neq = end + 1U < scanner->count && scanner->line.ptr[end + 1U] == '=';
        if (!is_neq) {
            return TOKEN_FUNCTION;
        }
    }
    return TOKEN_PLAIN;
}

/**
 * test whether word is a rust raw string prefix.
 *
 * @param word identifier slice preceding a quote or hash
 * @return true for r, br, or cr
 */
[[nodiscard]] static bool is_raw_prefix(ByteSlice word) {
    if (slice_eq(word, SLICE_LIT("r")) || slice_eq(word, SLICE_LIT("br"))) {
        return true;
    }
    return slice_eq(word, SLICE_LIT("cr"));
}

/**
 * lex a python/rust string prefix or rust raw string opener attached to an identifier.
 *
 * @param scanner mutable generic scanner state
 * @param start inclusive start offset of the prefix identifier
 * @param end exclusive end offset of the prefix identifier
 * @return next offset after the string literal, or zero for an ordinary identifier
 */
[[nodiscard]] static u32 lex_prefixed(GenScanner* scanner, u32 start, u32 end) {
    const LangSpec* spec = scanner->spec;
    ByteSlice word = slice_sub(scanner->line, start, end);
    u8 next = scanner->line.ptr[end];
    const bool raw_delim = next == '"' || next == '#';
    const bool raw_ready = spec->hash_raw && raw_delim;
    if (raw_ready && is_raw_prefix(word)) {
        u32 cursor = end;
        u32 hashes = 0;
        while (cursor < scanner->count && scanner->line.ptr[cursor] == '#') {
            hashes += 1U;
            cursor += 1U;
        }
        if (cursor < scanner->count && hashes <= GEN_DEPTH_MAX) {
            if (scanner->line.ptr[cursor] == '"') {
                ScanSpan span = { .start = start, .from = cursor + 1U };
                return scan_raw(scanner, span, narrow_u8(hashes));
            }
        }
    }
    if (spec->prefixes == nullptr || word.len > GEN_PREFIX_MAX) {
        return 0;
    }
    if (is_quote_start(spec, next) && word_in(spec->prefixes, word, true)) {
        return lex_string_at(scanner, start, end);
    }
    return 0;
}

/**
 * lex an identifier word or prefixed literal beginning at offset.
 *
 * @param scanner mutable generic scanner state
 * @param offset inclusive start offset of the word
 * @return exclusive end offset of the consumed token
 */
[[nodiscard]] static u32 lex_word(GenScanner* scanner, u32 offset) {
    u32 cursor = offset + 1U;
    while (cursor < scanner->count && is_ident_byte(scanner->spec, scanner->line.ptr[cursor])) {
        cursor += 1U;
    }
    if (cursor < scanner->count) {
        u32 next = lex_prefixed(scanner, offset, cursor);
        if (next > 0) {
            return next;
        }
    }
    TokenKind kind = classify_word(scanner, offset, cursor);
    if (kind != TOKEN_PLAIN) {
        lex_out_push(scanner->out, offset, cursor, kind);
    }
    return cursor;
}

/**
 * lex one token at offset and return an offset strictly greater than offset.
 *
 * @param scanner mutable generic scanner state
 * @param offset current byte offset strictly less than scanner->count
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_token(GenScanner* scanner, u32 offset) {
    u8 byte = scanner->line.ptr[offset];
    if (lex_is_blank(byte)) {
        return offset + 1U;
    }
    bool zig_quoted_identifier = scanner->spec->zig_lines && byte == '@';
    zig_quoted_identifier = zig_quoted_identifier && offset + 1U < scanner->count;
    zig_quoted_identifier = zig_quoted_identifier && scanner->line.ptr[offset + 1U] == '"';
    if (zig_quoted_identifier) {
        u32 cursor = offset + 2U;
        while (cursor < scanner->count && scanner->line.ptr[cursor] != '"') {
            if (scanner->line.ptr[cursor] == '\\' && cursor + 1U < scanner->count) {
                cursor += 1U;
            }
            cursor += 1U;
        }
        if (cursor < scanner->count) {
            return cursor + 1U;
        }
        return scanner->count;
    }
    bool zig_multiline = scanner->spec->zig_lines && byte == '\\';
    zig_multiline =
        zig_multiline && offset + 1U < scanner->count && scanner->line.ptr[offset + 1U] == '\\';
    if (zig_multiline) {
        lex_out_push(scanner->out, offset, scanner->count, TOKEN_STRING);
        return scanner->count;
    }
    u32 next = lex_comment(scanner, offset);
    if (next == 0) {
        next = lex_quoted(scanner, offset, byte);
    }
    if (next == 0) {
        next = lex_annotation(scanner, offset, byte);
    }
    if (next == 0) {
        next = lex_special(scanner, offset, byte);
    }
    if (next > 0) {
        return next;
    }
    if (starts_number(scanner, offset, byte)) {
        return lex_number(scanner, offset);
    }
    if (is_ident_start(scanner->spec, byte)) {
        return lex_word(scanner, offset);
    }
    return offset + 1U;
}

/**
 * test whether byte at offset is a yaml colon followed by end-of-line or a blank.
 *
 * @param scanner generic scanner state
 * @param offset byte offset to test
 * @return true when offset points at a mapping key colon terminator
 */
[[nodiscard]] static bool is_colon_end(const GenScanner* scanner, u32 offset) {
    if (offset >= scanner->count || scanner->line.ptr[offset] != ':') {
        return false;
    }
    if (offset + 1U == scanner->count) {
        return true;
    }
    return lex_is_blank(scanner->line.ptr[offset + 1U]);
}

/**
 * test whether lead byte cannot start an unquoted yaml mapping key.
 *
 * @param lead first byte of the candidate key
 * @return true when lead introduces another yaml construct
 */
[[nodiscard]] static bool is_yaml_key_blocked(u8 lead) {
    switch (lead) {
    case '#':
    case '[':
    case '{':
    case '|':
    case '>':
    case '&':
    case '*':
    case '!':
    case '%':
    case '@':
    case '`':
    case ',':
        return true;
    default:
        return false;
    }
}

/**
 * scan a single- or double-quoted yaml mapping key and return its colon offset.
 *
 * @param scanner generic scanner state
 * @param lead opening quote byte
 * @param offset offset of the opening quote
 * @return offset of the terminating colon, or zero when absent
 */
[[nodiscard]] static u32 scan_yaml_quoted_key(const GenScanner* scanner, u8 lead, u32 offset) {
    u32 cursor = offset + 1U;
    while (cursor < scanner->count) {
        u8 byte = scanner->line.ptr[cursor];
        if (lead == '"' && byte == '\\') {
            cursor += 2U;
            continue;
        }
        if (byte == lead) {
            const bool dbl_squote = lead == '\'' && cursor + 1U < scanner->count;
            if (dbl_squote && scanner->line.ptr[cursor + 1U] == '\'') {
                cursor += 2U;
                continue;
            }
            break;
        }
        cursor += 1U;
    }
    u32 after = scanner->count;
    if (cursor < scanner->count) {
        after = lex_skip_blanks(scanner->line, cursor + 1U, scanner->count);
    }
    if (is_colon_end(scanner, after)) {
        return after;
    }
    return 0;
}

/**
 * locate the colon ending a yaml mapping key starting at offset.
 *
 * @param scanner generic scanner state
 * @param offset inclusive start offset of the candidate key
 * @return offset of the terminating colon, or zero when not a mapping key
 */
[[nodiscard]] static u32 yaml_key_colon(const GenScanner* scanner, u32 offset) {
    u8 lead = scanner->line.ptr[offset];
    if (lead == '"' || lead == '\'') {
        return scan_yaml_quoted_key(scanner, lead, offset);
    }
    if (is_yaml_key_blocked(lead)) {
        return 0;
    }
    for (u32 cursor = offset + 1U; cursor < scanner->count; cursor += 1U) {
        if (is_colon_end(scanner, cursor)) {
            return cursor;
        }
        if (scanner->line.ptr[cursor] == '#' && lex_is_blank(scanner->line.ptr[cursor - 1U])) {
            return 0;
        }
    }
    return 0;
}

/**
 * test whether offset sits on a yaml sequence dash followed by end-of-line or blank.
 *
 * @param scanner generic scanner state
 * @param offset byte offset to check
 * @return true when a sequence indicator starts at offset
 */
[[nodiscard]] static bool is_seq_dash(const GenScanner* scanner, u32 offset) {
    if (offset >= scanner->count || scanner->line.ptr[offset] != '-') {
        return false;
    }
    if (offset + 1U == scanner->count) {
        return true;
    }
    return lex_is_blank(scanner->line.ptr[offset + 1U]);
}

/**
 * style leading yaml structure such as document markers, sequence dashes, and mapping keys.
 *
 * @param scanner mutable generic scanner state
 * @return offset where ordinary token scanning resumes
 */
[[nodiscard]] static u32 yaml_prefix(GenScanner* scanner) {
    u32 offset = scanner->first;
    if (offset >= scanner->count) {
        return scanner->count;
    }
    bool marker = match_at(scanner, 0, "---") > 0 || match_at(scanner, 0, "...") > 0;
    if (offset == 0 && marker) {
        const bool doc_end = scanner->count == 3U || lex_is_blank(scanner->line.ptr[3]);
        if (doc_end) {
            lex_out_push(scanner->out, 0, 3, TOKEN_OPERATOR);
            return 3;
        }
    }
    scanner->parent_col = offset;
    while (is_seq_dash(scanner, offset)) {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        scanner->parent_col = offset;
        offset = lex_skip_blanks(scanner->line, offset + 1U, scanner->count);
    }
    if (offset >= scanner->count) {
        return scanner->count;
    }
    u32 colon = yaml_key_colon(scanner, offset);
    if (colon == 0) {
        return offset;
    }
    scanner->parent_col = offset;
    u32 key_end = colon;
    while (key_end > offset && lex_is_blank(scanner->line.ptr[key_end - 1U])) {
        key_end -= 1U;
    }
    lex_out_push(scanner->out, offset, key_end, TOKEN_PROPERTY);
    lex_out_push(scanner->out, colon, colon + 1U, TOKEN_OPERATOR);
    return colon + 1U;
}

/**
 * style a make target or variable name range, highlighting embedded variable references.
 *
 * @param scanner mutable generic scanner state
 * @param from inclusive start offset of the name range
 * @param end exclusive end offset of the name range
 * @param kind token kind applied to literal segments
 */
static void make_name(GenScanner* scanner, u32 from, u32 end, TokenKind kind) {
    u32 cursor = from;
    while (cursor < end) {
        u8 byte = scanner->line.ptr[cursor];
        if (lex_is_blank(byte)) {
            cursor += 1U;
        } else if (byte == '$') {
            cursor = make_ref(scanner, cursor);
        } else {
            u32 word_end = cursor;
            while (word_end < end) {
                const u8 part = scanner->line.ptr[word_end];
                if (lex_is_blank(part) || part == '$') {
                    break;
                }
                word_end += 1U;
            }
            lex_out_push(scanner->out, cursor, word_end, kind);
            cursor = word_end;
        }
    }
}

/**
 * test whether the word at offset is a make directive rather than a rule or assignment.
 *
 * @param scanner generic scanner state
 * @param offset offset of the first non-blank byte on the line
 * @return true when the leading word matches a make directive
 */
[[nodiscard]] static bool make_directive(const GenScanner* scanner, u32 offset) {
    u32 start = offset;
    if (scanner->line.ptr[offset] == '-') {
        start = offset + 1U;
    }
    u32 end = start;
    while (end < scanner->count && lex_is_alpha(scanner->line.ptr[end])) {
        end += 1U;
    }
    if (end == start) {
        return false;
    }
    return word_in(scanner->spec->groups[0].words, slice_sub(scanner->line, start, end), false);
}

/**
 * advance past a parenthesized or braced make variable expansion starting at '$'.
 *
 * @param scanner generic scanner state
 * @param offset offset of the leading '$'
 * @return offset immediately after the matching closer, or scanner->count when unclosed
 */
[[nodiscard]] static u32 skip_make_expansion(const GenScanner* scanner, u32 offset) {
    u32 cursor = offset + 1U;
    u32 depth = 0;
    u8 open = scanner->line.ptr[cursor];
    u8 closer = '}';
    if (open == '(') {
        closer = ')';
    }
    while (cursor < scanner->count) {
        if (scanner->line.ptr[cursor] == open) {
            depth += 1U;
        } else if (scanner->line.ptr[cursor] == closer) {
            depth -= 1U;
        }
        cursor += 1U;
        if (depth == 0) {
            break;
        }
    }
    return cursor;
}

/**
 * test whether byte is a make compound assignment prefix before '='.
 *
 * @param byte byte value to classify
 * @return true for ':', '?', '+', or '!'
 */
[[nodiscard]] static bool is_make_assign_mod(u8 byte) {
    switch (byte) {
    case ':':
    case '?':
    case '+':
    case '!':
        return true;
    default:
        return false;
    }
}

/**
 * style a make assignment operator or rule colon at its detected position.
 *
 * @param scanner mutable generic scanner state
 * @param start inclusive start offset of the left-hand side
 * @param operator_at offset of the '=' or ':' byte
 * @return offset where normal token scanning resumes
 */
[[nodiscard]] static u32 emit_make_head(GenScanner* scanner, u32 start, u32 operator_at) {
    if (scanner->line.ptr[operator_at] == '=') {
        u32 op_start = operator_at;
        while (op_start > start && is_make_assign_mod(scanner->line.ptr[op_start - 1U])) {
            op_start -= 1U;
        }
        make_name(scanner, start, op_start, TOKEN_VARIABLE);
        lex_out_push(scanner->out, op_start, operator_at + 1U, TOKEN_OPERATOR);
        return operator_at + 1U;
    }
    u32 end = operator_at + 1U;
    while (end < scanner->count && scanner->line.ptr[end] == ':') {
        end += 1U;
    }
    if (end < scanner->count && scanner->line.ptr[end] == '=') {
        make_name(scanner, start, operator_at, TOKEN_VARIABLE);
        lex_out_push(scanner->out, operator_at, end + 1U, TOKEN_OPERATOR);
        return end + 1U;
    }
    make_name(scanner, start, operator_at, TOKEN_FUNCTION);
    lex_out_push(scanner->out, operator_at, end, TOKEN_OPERATOR);
    return end;
}

/**
 * style the head of a make assignment or rule line and return where scanning resumes.
 *
 * @param scanner mutable generic scanner state
 * @return offset after the head separator, or zero for recipes, comments, and directives
 */
[[nodiscard]] static u32 make_prefix(GenScanner* scanner) {
    u32 start = scanner->first;
    if (start >= scanner->count || scanner->line.ptr[0] == '\t') {
        return 0;
    }
    if (scanner->line.ptr[start] == '#' || make_directive(scanner, start)) {
        return 0;
    }
    u32 cursor = start;
    while (cursor < scanner->count) {
        u8 byte = scanner->line.ptr[cursor];
        if (byte == '$' && cursor + 1U < scanner->count) {
            u8 next = scanner->line.ptr[cursor + 1U];
            if (next == '(' || next == '{') {
                cursor = skip_make_expansion(scanner, cursor);
                continue;
            }
        }
        if (byte == '$') {
            cursor += 2U;
            continue;
        }
        if (byte == '#') {
            return 0;
        }
        if (byte == '=' || byte == ':') {
            return emit_make_head(scanner, start, cursor);
        }
        cursor += 1U;
    }
    return 0;
}

/**
 * decode the incoming generic lexer state record and validate it against spec.
 *
 * @param spec language specification table
 * @param table non-null state table owning the record
 * @param incoming line state handle to decode
 * @return validated lexer state, defaulting to normal mode when invalid
 */
[[nodiscard]] static GenState decode_state(
    const LangSpec* spec,
    const StateTable* table,
    LineState incoming
) {
    GenState plain = { .mode = GEN_MODE_NORMAL };
    ByteSlice record = state_table_get(table, incoming);
    if (record.len != GEN_RECORD_LEN || record.ptr[0] == 0) {
        return plain;
    }
    if (record.ptr[0] > GEN_MODE_LAST || record.ptr[2] != 0) {
        return plain;
    }
    GenState state = { .mode = static_cast(GenMode, record.ptr[0]), .detail = record.ptr[1] };
    bool valid = false;
    switch (state.mode) {
    case GEN_MODE_NORMAL:
        break;
    case GEN_MODE_BLOCK: {
        u8 limit = 1U;
        if (spec->nest_blocks) {
            limit = GEN_DEPTH_MAX;
        }
        const bool pascal_comment = spec->pascal_paren_comments && state.detail == GEN_DEPTH_MAX;
        const bool in_range = (state.detail >= 1U && state.detail <= limit) || pascal_comment;
        valid = spec->block_open != nullptr && in_range;
        break;
    }
    case GEN_MODE_QUOTE:
        valid = find_rule(spec, state.detail) != nullptr;
        break;
    case GEN_MODE_TRIPLE:
        valid = has_char(spec->triples, state.detail);
        break;
    case GEN_MODE_LONG_COMMENT:
    case GEN_MODE_LONG_STRING:
        valid = spec->long_brackets && state.detail <= GEN_DEPTH_MAX;
        break;
    case GEN_MODE_RAW:
        valid = spec->hash_raw && state.detail <= GEN_DEPTH_MAX;
        break;
    case GEN_MODE_SCALAR:
        valid = spec->style == LANG_STYLE_YAML;
        break;
    }
    if (valid) {
        return state;
    }
    return plain;
}

/**
 * resume an open multiline construct carried over from the previous line.
 *
 * @param scanner mutable generic scanner state
 * @param incoming decoded incoming lexer state
 * @return offset where ordinary token scanning continues
 */
[[nodiscard]] static u32 resume(GenScanner* scanner, GenState incoming) {
    switch (incoming.mode) {
    case GEN_MODE_NORMAL:
        return 0;
    case GEN_MODE_BLOCK:
        if (incoming.detail == GEN_DEPTH_MAX && scanner->spec->pascal_paren_comments) {
            return scan_pascal_comment(scanner, (ScanSpan){ 0 });
        }
        return scan_block(scanner, (ScanSpan){ .start = 0, .from = 0 }, incoming.detail);
    case GEN_MODE_QUOTE:
        return scan_quote(scanner, 0, 0, find_rule(scanner->spec, incoming.detail));
    case GEN_MODE_TRIPLE:
        return scan_triple(scanner, (ScanSpan){ .start = 0, .from = 0 }, incoming.detail);
    case GEN_MODE_LONG_COMMENT:
        return scan_long(scanner, (ScanSpan){ .start = 0, .from = 0 }, incoming.detail, true);
    case GEN_MODE_LONG_STRING:
        return scan_long(scanner, (ScanSpan){ .start = 0, .from = 0 }, incoming.detail, false);
    case GEN_MODE_RAW:
        return scan_raw(scanner, (ScanSpan){ .start = 0, .from = 0 }, incoming.detail);
    case GEN_MODE_SCALAR:
        return scan_scalar(scanner, incoming.detail);
    }
    return 0;
}

/**
 * test whether kind is served by the table-driven generic lexer.
 *
 * @param kind lexer language selector
 * @return true when kind maps to a generic language specification
 */
[[nodiscard]] bool lex_generic_serves(LexerKind kind) {
    return lex_generic_spec(kind) != nullptr;
}

/**
 * lex one line of a generic lexer kind using state records {mode, value, 0}.
 *
 * @param kind generic lexer kind satisfying lex_generic_serves
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_generic_line(
    LexerKind kind,
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    const LangSpec* spec = lex_generic_spec(kind);
    assert(spec != nullptr);
    u32 count = lex_content_len(line);
    GenScanner scanner = {
        .spec = spec,
        .line = line,
        .count = count,
        .first = lex_skip_blanks(line, 0, count),
        .out = out,
        .state = { .mode = GEN_MODE_NORMAL },
    };
    u32 offset = resume(&scanner, decode_state(spec, table, incoming));
    bool fresh = scanner.state.mode == GEN_MODE_NORMAL;
    if (offset == 0 && fresh) {
        switch (spec->style) {
        case LANG_STYLE_CODE:
            break;
        case LANG_STYLE_YAML:
            offset = yaml_prefix(&scanner);
            break;
        case LANG_STYLE_MAKE:
            offset = make_prefix(&scanner);
            break;
        }
    }
    while (offset < count) {
        offset = lex_token(&scanner, offset);
    }
    out->state = LINE_STATE_DEFAULT;
    if (scanner.state.mode == GEN_MODE_NORMAL) {
        return STATUS_OK;
    }
    const u8 record[GEN_RECORD_LEN] = {
        static_cast(u8, scanner.state.mode),
        scanner.state.detail,
        0,
    };
    return lex_intern_record(table, record, GEN_RECORD_LEN, &out->state);
}
