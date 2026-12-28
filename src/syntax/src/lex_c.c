/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-28
 */
#include "lex_c.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_util.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 RAW_DELIM_MAX = 16;
static constexpr u32 STATE_HEADER_LEN = 2;

typedef enum : u8 {
    C_MODE_CODE = 0,
    C_MODE_BLOCK,
    C_MODE_STRING,
    C_MODE_RAW,
    C_MODE_LINE_COMMENT,
} CMode;

static constexpr u8 C_MODE_LAST = C_MODE_LINE_COMMENT;

typedef struct {
    CMode mode;
    bool directive;
    u8 quote;
    u8 delim_len;
    u8 delim[RAW_DELIM_MAX];
} CState;

typedef struct {
    ByteSlice line;
    u32 count;
    LexOut* out;
    CState state;
    bool at_start;
} CScanner;

typedef struct {
    const char* text;
    u8 length;
    TokenKind kind;
} WordEntry;

static const WordEntry WORDS[] = {
    { "NULL", 4, TOKEN_CONSTANT },
    { "_Alignas", 8, TOKEN_KEYWORD },
    { "_Alignof", 8, TOKEN_KEYWORD },
    { "_Atomic", 7, TOKEN_KEYWORD },
    { "_BitInt", 7, TOKEN_TYPE },
    { "_Bool", 5, TOKEN_TYPE },
    { "_Complex", 8, TOKEN_TYPE },
    { "_Decimal128", 11, TOKEN_TYPE },
    { "_Decimal32", 10, TOKEN_TYPE },
    { "_Decimal64", 10, TOKEN_TYPE },
    { "_Generic", 8, TOKEN_KEYWORD },
    { "_Imaginary", 10, TOKEN_TYPE },
    { "_Noreturn", 9, TOKEN_KEYWORD },
    { "_Static_assert", 14, TOKEN_KEYWORD },
    { "_Thread_local", 13, TOKEN_KEYWORD },
    { "__asm__", 7, TOKEN_KEYWORD },
    { "__attribute__", 13, TOKEN_KEYWORD },
    { "__declspec", 10, TOKEN_KEYWORD },
    { "__extension__", 13, TOKEN_KEYWORD },
    { "__inline", 8, TOKEN_KEYWORD },
    { "__inline__", 10, TOKEN_KEYWORD },
    { "__int128", 8, TOKEN_TYPE },
    { "__restrict", 10, TOKEN_KEYWORD },
    { "__restrict__", 12, TOKEN_KEYWORD },
    { "__typeof__", 10, TOKEN_KEYWORD },
    { "alignas", 7, TOKEN_KEYWORD },
    { "alignof", 7, TOKEN_KEYWORD },
    { "asm", 3, TOKEN_KEYWORD },
    { "auto", 4, TOKEN_KEYWORD },
    { "bool", 4, TOKEN_TYPE },
    { "break", 5, TOKEN_KEYWORD },
    { "case", 4, TOKEN_KEYWORD },
    { "catch", 5, TOKEN_KEYWORD },
    { "char", 4, TOKEN_TYPE },
    { "char16_t", 8, TOKEN_TYPE },
    { "char32_t", 8, TOKEN_TYPE },
    { "char8_t", 7, TOKEN_TYPE },
    { "class", 5, TOKEN_KEYWORD },
    { "co_await", 8, TOKEN_KEYWORD },
    { "co_return", 9, TOKEN_KEYWORD },
    { "co_yield", 8, TOKEN_KEYWORD },
    { "concept", 7, TOKEN_KEYWORD },
    { "const", 5, TOKEN_KEYWORD },
    { "const_cast", 10, TOKEN_KEYWORD },
    { "consteval", 9, TOKEN_KEYWORD },
    { "constexpr", 9, TOKEN_KEYWORD },
    { "constinit", 9, TOKEN_KEYWORD },
    { "continue", 8, TOKEN_KEYWORD },
    { "decltype", 8, TOKEN_KEYWORD },
    { "default", 7, TOKEN_KEYWORD },
    { "defined", 7, TOKEN_KEYWORD },
    { "delete", 6, TOKEN_KEYWORD },
    { "do", 2, TOKEN_KEYWORD },
    { "double", 6, TOKEN_TYPE },
    { "dynamic_cast", 12, TOKEN_KEYWORD },
    { "else", 4, TOKEN_KEYWORD },
    { "enum", 4, TOKEN_KEYWORD },
    { "explicit", 8, TOKEN_KEYWORD },
    { "extern", 6, TOKEN_KEYWORD },
    { "false", 5, TOKEN_CONSTANT },
    { "float", 5, TOKEN_TYPE },
    { "for", 3, TOKEN_KEYWORD },
    { "friend", 6, TOKEN_KEYWORD },
    { "goto", 4, TOKEN_KEYWORD },
    { "if", 2, TOKEN_KEYWORD },
    { "inline", 6, TOKEN_KEYWORD },
    { "int", 3, TOKEN_TYPE },
    { "long", 4, TOKEN_TYPE },
    { "mutable", 7, TOKEN_KEYWORD },
    { "namespace", 9, TOKEN_KEYWORD },
    { "new", 3, TOKEN_KEYWORD },
    { "noexcept", 8, TOKEN_KEYWORD },
    { "nullptr", 7, TOKEN_CONSTANT },
    { "operator", 8, TOKEN_KEYWORD },
    { "private", 7, TOKEN_KEYWORD },
    { "protected", 9, TOKEN_KEYWORD },
    { "public", 6, TOKEN_KEYWORD },
    { "register", 8, TOKEN_KEYWORD },
    { "reinterpret_cast", 16, TOKEN_KEYWORD },
    { "requires", 8, TOKEN_KEYWORD },
    { "restrict", 8, TOKEN_KEYWORD },
    { "return", 6, TOKEN_KEYWORD },
    { "short", 5, TOKEN_TYPE },
    { "signed", 6, TOKEN_TYPE },
    { "sizeof", 6, TOKEN_KEYWORD },
    { "static", 6, TOKEN_KEYWORD },
    { "static_assert", 13, TOKEN_KEYWORD },
    { "static_cast", 11, TOKEN_KEYWORD },
    { "struct", 6, TOKEN_KEYWORD },
    { "switch", 6, TOKEN_KEYWORD },
    { "template", 8, TOKEN_KEYWORD },
    { "this", 4, TOKEN_KEYWORD },
    { "thread_local", 12, TOKEN_KEYWORD },
    { "throw", 5, TOKEN_KEYWORD },
    { "true", 4, TOKEN_CONSTANT },
    { "try", 3, TOKEN_KEYWORD },
    { "typedef", 7, TOKEN_KEYWORD },
    { "typeid", 6, TOKEN_KEYWORD },
    { "typename", 8, TOKEN_KEYWORD },
    { "typeof", 6, TOKEN_KEYWORD },
    { "typeof_unqual", 13, TOKEN_KEYWORD },
    { "union", 5, TOKEN_KEYWORD },
    { "unsigned", 8, TOKEN_TYPE },
    { "using", 5, TOKEN_KEYWORD },
    { "virtual", 7, TOKEN_KEYWORD },
    { "void", 4, TOKEN_TYPE },
    { "volatile", 8, TOKEN_KEYWORD },
    { "wchar_t", 7, TOKEN_TYPE },
    { "while", 5, TOKEN_KEYWORD },
};

static constexpr u32 WORD_COUNT = static_cast(u32, sizeof(WORDS) / sizeof(WORDS[0]));

/**
 * test whether byte can begin a c or c++ identifier.
 *
 * @param byte byte value to classify
 * @return true for ASCII letters, underscore, dollar sign, or non-ASCII bytes
 */
[[nodiscard]] static bool is_ident_start(u8 byte) {
    return lex_is_alpha(byte) || byte == '_' || byte == '$' || byte >= 0x80U;
}

/**
 * test whether byte can continue a c or c++ identifier.
 *
 * @param byte byte value to classify
 * @return true for identifier start bytes or ASCII digits
 */
[[nodiscard]] static bool is_ident_char(u8 byte) {
    return is_ident_start(byte) || lex_is_digit(byte);
}

/**
 * test whether byte is a c operator or punctuator styled as TOKEN_OPERATOR.
 *
 * @param byte byte value to classify
 * @return true when byte belongs to the operator character set
 */
[[nodiscard]] static bool is_operator(u8 byte) {
    switch (byte) {
    case '+':
    case '-':
    case '*':
    case '/':
    case '%':
    case '=':
    case '<':
    case '>':
    case '!':
    case '&':
    case '|':
    case '^':
    case '~':
    case '?':
    case ':':
    case '#':
        return true;
    default:
        return false;
    }
}

/**
 * decode the incoming c lexer state handle into a CState value.
 *
 * @param table non-null state table owning the record
 * @param incoming line state handle to decode
 * @return decoded state, defaulting to plain code on malformed records
 */
[[nodiscard]] static CState decode_state(const StateTable* table, LineState incoming) {
    CState state = { .mode = C_MODE_CODE };
    ByteSlice record = state_table_get(table, incoming);
    if (record.len < STATE_HEADER_LEN || record.ptr[0] > C_MODE_LAST) {
        return state;
    }
    state.mode = static_cast(CMode, record.ptr[0]);
    state.directive = record.ptr[1] != 0;
    ByteSlice payload = slice_drop(record, STATE_HEADER_LEN);
    switch (state.mode) {
    case C_MODE_STRING:
        if (payload.len < 1U) {
            state.mode = C_MODE_CODE;
            return state;
        }
        state.quote = payload.ptr[0];
        break;
    case C_MODE_RAW:
        if (payload.len > RAW_DELIM_MAX) {
            state.mode = C_MODE_CODE;
            return state;
        }
        state.delim_len = narrow_u8(payload.len);
        for (u64 index = 0; index < payload.len; index += 1U) {
            state.delim[index] = payload.ptr[index];
        }
        break;
    case C_MODE_CODE:
    case C_MODE_BLOCK:
    case C_MODE_LINE_COMMENT:
        break;
    }
    return state;
}

/**
 * intern the outgoing c lexer state into table.
 *
 * @param table non-null state table
 * @param state c lexer state to encode
 * @param out non-null output receiving the interned line state handle
 * @return execution status from state interning
 */
[[nodiscard]] static ExecStatus intern_state(
    StateTable* table,
    const CState* state,
    LineState* out
) {
    *out = LINE_STATE_DEFAULT;
    if (state->mode == C_MODE_CODE && !state->directive) {
        return STATUS_OK;
    }
    u8 record[STATE_HEADER_LEN + RAW_DELIM_MAX];
    u64 length = STATE_HEADER_LEN;
    record[0] = state->mode;
    record[1] = 0;
    if (state->directive) {
        record[1] = 1U;
    }
    switch (state->mode) {
    case C_MODE_STRING:
        record[length] = state->quote;
        length += 1U;
        break;
    case C_MODE_RAW:
        for (u8 index = 0; index < state->delim_len; index += 1U) {
            record[length] = state->delim[index];
            length += 1U;
        }
        break;
    case C_MODE_CODE:
    case C_MODE_BLOCK:
    case C_MODE_LINE_COMMENT:
        break;
    }
    return lex_intern_record(table, record, length, out);
}

/**
 * compare a candidate identifier slice lexicographically against a sorted WordEntry.
 *
 * @param word identifier byte slice
 * @param entry non-null word table entry
 * @return negative, zero, or positive ordering result
 */
[[nodiscard]] static i32 compare_word(ByteSlice word, const WordEntry* entry) {
    u64 common = min_u64(word.len, entry->length);
    for (u64 index = 0; index < common; index += 1U) {
        u8 left = word.ptr[index];
        u8 right = static_cast(u8, entry->text[index]);
        if (left != right) {
            if (left < right) {
                return -1;
            }
            return 1;
        }
    }
    if (word.len == entry->length) {
        return 0;
    }
    if (word.len < entry->length) {
        return -1;
    }
    return 1;
}

/**
 * look up the token classification of a complete c or c++ identifier.
 *
 * @param word identifier byte slice
 * @return matching keyword, type, or constant kind, or TOKEN_PLAIN otherwise
 */
[[nodiscard]] TokenKind lex_c_word_kind(ByteSlice word) {
    u32 low = 0;
    u32 high = WORD_COUNT;
    while (low < high) {
        u32 mid = low + (high - low) / 2U;
        i32 order = compare_word(word, &WORDS[mid]);
        if (order == 0) {
            return WORDS[mid].kind;
        }
        if (order < 0) {
            high = mid;
        } else {
            low = mid + 1U;
        }
    }
    return TOKEN_PLAIN;
}

/**
 * test whether word consists of uppercase ASCII letters, digits, and underscores.
 *
 * @param word identifier byte slice
 * @return true when length is at least two and at least one uppercase letter is present
 */
[[nodiscard]] static bool is_all_caps(ByteSlice word) {
    if (word.len < 2U) {
        return false;
    }
    bool has_letter = false;
    for (u64 index = 0; index < word.len; index += 1U) {
        u8 byte = word.ptr[index];
        if (byte >= 'A' && byte <= 'Z') {
            has_letter = true;
        } else if (!lex_is_digit(byte) && byte != '_') {
            return false;
        }
    }
    return has_letter;
}

/**
 * test whether word ends with the POSIX type suffix "_t".
 *
 * @param word identifier byte slice
 * @return true when word is longer than two bytes and ends with "_t"
 */
[[nodiscard]] static bool has_suffix_t(ByteSlice word) {
    return word.len > 2U && word.ptr[word.len - 2U] == '_' && word.ptr[word.len - 1U] == 't';
}

/**
 * advance past ASCII spaces and horizontal tabs starting at from.
 *
 * @param line line byte slice
 * @param from inclusive starting byte offset
 * @return offset of the first non-space/tab byte or line end
 */
[[nodiscard]] static u32 skip_horizontal_blanks(ByteSlice line, u32 from) {
    u32 cursor = from;
    while (cursor < line.len) {
        const u8 byte = line.ptr[cursor];
        if (byte != ' ' && byte != '\t') {
            break;
        }
        cursor += 1U;
    }
    return cursor;
}

/**
 * test whether line ends with a line-continuation backslash before an optional trailing CR.
 *
 * @param line line byte slice
 * @return true when the final non-CR byte is a backslash
 */
[[nodiscard]] static bool ends_with_backslash(ByteSlice line) {
    if (line.len == 0) {
        return false;
    }
    u64 last = line.len - 1U;
    if (line.ptr[last] == '\r' && last > 0) {
        last -= 1U;
    }
    return line.ptr[last] == '\\';
}

/**
 * classify an identifier word using the keyword table, "_t" convention, call syntax, and caps.
 *
 * @param word identifier byte slice
 * @param called true when the word is followed by '(' after optional horizontal blanks
 * @return resolved token kind
 */
[[nodiscard]] static TokenKind classify_word(ByteSlice word, bool called) {
    TokenKind kind = lex_c_word_kind(word);
    if (kind != TOKEN_PLAIN) {
        return kind;
    }
    if (has_suffix_t(word)) {
        return TOKEN_TYPE;
    }
    if (called) {
        return TOKEN_FUNCTION;
    }
    if (is_all_caps(word)) {
        return TOKEN_CONSTANT;
    }
    return TOKEN_PLAIN;
}

/**
 * test whether word is a standard c or c++ string/char encoding prefix.
 *
 * @param word identifier byte slice immediately before a quote
 * @return true for L, u, U, or u8
 */
[[nodiscard]] static bool is_encoding_prefix(ByteSlice word) {
    return slice_eq(word, SLICE_LIT("L")) || slice_eq(word, SLICE_LIT("u"))
           || slice_eq(word, SLICE_LIT("U")) || slice_eq(word, SLICE_LIT("u8"));
}

/**
 * test whether word is a c++ raw string literal prefix.
 *
 * @param word identifier byte slice immediately before a quote
 * @return true for R, LR, uR, UR, or u8R
 */
[[nodiscard]] static bool is_raw_prefix(ByteSlice word) {
    return slice_eq(word, SLICE_LIT("R")) || slice_eq(word, SLICE_LIT("LR"))
           || slice_eq(word, SLICE_LIT("uR")) || slice_eq(word, SLICE_LIT("UR"))
           || slice_eq(word, SLICE_LIT("u8R"));
}

/**
 * test whether a preprocessor directive name takes an angle-bracketed header path.
 *
 * @param name directive identifier slice without leading '#'
 * @return true for include, include_next, import, or embed
 */
[[nodiscard]] static bool is_header_directive(ByteSlice name) {
    return slice_eq(name, SLICE_LIT("include")) || slice_eq(name, SLICE_LIT("include_next"))
           || slice_eq(name, SLICE_LIT("import")) || slice_eq(name, SLICE_LIT("embed"));
}

typedef struct {
    u32 end;
    bool closed;
} QuotedScan;

/**
 * scan a quoted string or character literal body respecting backslash escapes.
 *
 * @param line line byte slice
 * @param from inclusive offset inside the literal body
 * @param quote delimiter quote byte
 * @return scan result holding exclusive end offset and closure flag
 */
[[nodiscard]] static QuotedScan scan_quoted(ByteSlice line, u32 from, u8 quote) {
    u32 count = narrow_u32(line.len);
    u32 cursor = from;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        if (byte == '\\') {
            cursor = min_u32(cursor + 2U, count);
            continue;
        }
        if (byte == quote) {
            return (QuotedScan){ .end = cursor + 1U, .closed = true };
        }
        cursor += 1U;
    }
    return (QuotedScan){ .end = count, .closed = false };
}

/**
 * emit a quoted string or character span and update scanner mode when unclosed.
 *
 * @param scanner mutable c scanner state
 * @param start inclusive span start offset including any prefix
 * @param body inclusive offset where quoted body scanning begins
 * @param quote delimiter quote byte
 * @return exclusive end offset of the emitted span
 */
[[nodiscard]] static u32 lex_quoted(CScanner* scanner, u32 start, u32 body, u8 quote) {
    QuotedScan scan = scan_quoted(scanner->line, body, quote);
    lex_out_push(scanner->out, start, scan.end, TOKEN_STRING);
    if (scan.closed) {
        scanner->state.mode = C_MODE_CODE;
    } else {
        scanner->state.mode = C_MODE_STRING;
    }
    scanner->state.quote = quote;
    return scan.end;
}

/**
 * scan a block comment body from from and emit its span starting at start.
 *
 * @param scanner mutable c scanner state
 * @param start inclusive span start offset
 * @param from inclusive search start offset inside the comment body
 * @return offset immediately after the closing delimiter, or line end when unclosed
 */
[[nodiscard]] static u32 lex_block(CScanner* scanner, u32 start, u32 from) {
    u32 count = scanner->count;
    for (u32 cursor = from; cursor + 1U < count; cursor += 1U) {
        if (scanner->line.ptr[cursor] == '*' && scanner->line.ptr[cursor + 1U] == '/') {
            lex_out_push(scanner->out, start, cursor + 2U, TOKEN_COMMENT);
            scanner->state.mode = C_MODE_CODE;
            return cursor + 2U;
        }
    }
    lex_out_push(scanner->out, start, count, TOKEN_COMMENT);
    scanner->state.mode = C_MODE_BLOCK;
    return count;
}

/**
 * locate the closing delimiter sequence ")delim\"" of a c++ raw string literal.
 *
 * @param line line byte slice
 * @param from inclusive offset inside the raw string body
 * @param delim delimiter bytes saved on opening
 * @param delim_len byte count of delim
 * @param out_end non-null output receiving the exclusive end offset on match
 * @return true when the closing sequence was found on line
 */
[[nodiscard]] static bool find_raw_end(
    ByteSlice line,
    u32 from,
    const u8* delim,
    u8 delim_len,
    u32* out_end
) {
    u32 count = narrow_u32(line.len);
    for (u32 cursor = from; static_cast(u64, cursor) + delim_len + 2U <= count; cursor += 1U) {
        if (line.ptr[cursor] != ')' || line.ptr[cursor + 1U + delim_len] != '"') {
            continue;
        }
        ByteSlice have = slice_sub(
            line, static_cast(u64, cursor) + 1U, static_cast(u64, cursor) + 1U + delim_len
        );
        if (slice_eq(have, slice_from_parts(delim, delim_len))) {
            *out_end = cursor + delim_len + 2U;
            return true;
        }
    }
    return false;
}

/**
 * continue lexing an open c++ raw string literal from start.
 *
 * @param scanner mutable c scanner state
 * @param start inclusive starting byte offset on the current line
 * @return exclusive end offset of the emitted string span
 */
[[nodiscard]] static u32 lex_raw_rest(CScanner* scanner, u32 start) {
    u32 end = 0;
    if (find_raw_end(scanner->line, start, scanner->state.delim, scanner->state.delim_len, &end)) {
        lex_out_push(scanner->out, start, end, TOKEN_STRING);
        scanner->state.mode = C_MODE_CODE;
        return end;
    }
    lex_out_push(scanner->out, start, scanner->count, TOKEN_STRING);
    return scanner->count;
}

/**
 * test whether byte is allowed in a c++ raw string delimiter.
 *
 * @param byte byte value to classify
 * @return true for printable non-space ASCII excluding parentheses, backslash, and quote
 */
[[nodiscard]] static bool is_delim_char(u8 byte) {
    return byte > ' ' && byte < 0x7FU && byte != '(' && byte != ')' && byte != '\\' && byte != '"';
}

/**
 * attempt to parse and emit a c++ raw string literal opening at quote_at.
 *
 * @param scanner mutable c scanner state
 * @param start inclusive start offset including the raw prefix
 * @param quote_at offset of the opening double quote
 * @param out_next non-null output receiving the next scan offset on success
 * @return true when a valid raw string opening delimiter was found
 */
[[nodiscard]] static bool lex_raw_open(CScanner* scanner, u32 start, u32 quote_at, u32* out_next) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 open = quote_at + 1U;
    while (open < count && line.ptr[open] != '(') {
        if (open - (quote_at + 1U) >= RAW_DELIM_MAX || !is_delim_char(line.ptr[open])) {
            return false;
        }
        open += 1U;
    }
    if (open >= count) {
        return false;
    }
    scanner->state.delim_len = narrow_u8(open - (quote_at + 1U));
    for (u8 index = 0; index < scanner->state.delim_len; index += 1U) {
        scanner->state.delim[index] = line.ptr[quote_at + 1U + index];
    }
    u32 end = 0;
    if (find_raw_end(line, open + 1U, scanner->state.delim, scanner->state.delim_len, &end)) {
        lex_out_push(scanner->out, start, end, TOKEN_STRING);
        *out_next = end;
        return true;
    }
    lex_out_push(scanner->out, start, count, TOKEN_STRING);
    scanner->state.mode = C_MODE_RAW;
    *out_next = count;
    return true;
}

/**
 * lex an identifier or prefixed string/character literal starting at start.
 *
 * @param scanner mutable c scanner state
 * @param start inclusive starting offset of the identifier
 * @return exclusive end offset of the emitted token
 */
[[nodiscard]] static u32 lex_ident(CScanner* scanner, u32 start) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 end = start;
    while (end < count && is_ident_char(line.ptr[end])) {
        end += 1U;
    }
    ByteSlice word = slice_sub(line, start, end);
    if (end < count) {
        const u8 next = line.ptr[end];
        if (next == '"' || next == '\'') {
            u32 raw_end = 0;
            if (next == '"' && is_raw_prefix(word)) {
                if (lex_raw_open(scanner, start, end, &raw_end)) {
                    return raw_end;
                }
            }
            if (is_encoding_prefix(word) || is_raw_prefix(word)) {
                return lex_quoted(scanner, start, end + 1U, next);
            }
        }
    }
    u32 after = skip_horizontal_blanks(line, end);
    bool called = after < count && line.ptr[after] == '(';
    TokenKind kind = classify_word(word, called);
    if (kind != TOKEN_PLAIN) {
        lex_out_push(scanner->out, start, end, kind);
    }
    return end;
}

/**
 * test whether byte is an ASCII sign character starting a numeric exponent.
 *
 * @param byte byte value to classify
 * @return true for '+' or '-'
 */
[[nodiscard]] static bool is_sign(u8 byte) {
    return byte == '+' || byte == '-';
}

/**
 * test whether cursor points at a c++ digit separator followed by an ASCII identifier byte.
 *
 * @param line line byte slice
 * @param cursor current byte offset
 * @param count total byte length of line
 * @return true when a digit separator starts at cursor
 */
[[nodiscard]] static bool is_digit_sep(ByteSlice line, u32 cursor, u32 count) {
    if (line.ptr[cursor] != '\'' || cursor + 1U >= count) {
        return false;
    }
    const u8 next = line.ptr[cursor + 1U];
    return is_ident_char(next) && next < 0x80U;
}

/**
 * scan a c or c++ numeric literal including exponents and digit separators.
 *
 * @param line line byte slice
 * @param start inclusive starting offset of the numeric literal
 * @return exclusive end offset of the literal
 */
[[nodiscard]] static u32 scan_number(ByteSlice line, u32 start) {
    u32 count = narrow_u32(line.len);
    u32 cursor = start;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        bool exponent = byte == 'e' || byte == 'E' || byte == 'p' || byte == 'P';
        bool plain_digit = is_ident_char(byte) && byte < 0x80U;
        const bool exp_next = exponent && cursor + 1U < count;
        bool exp_signed = exp_next && is_sign(line.ptr[cursor + 1U]);
        if (exp_signed || is_digit_sep(line, cursor, count)) {
            cursor += 2U;
        } else if (plain_digit || byte == '.') {
            cursor += 1U;
        } else {
            break;
        }
    }
    return cursor;
}

/**
 * lex a preprocessor directive starting at start and style angle-bracketed header names.
 *
 * @param scanner mutable c scanner state
 * @param start offset of the leading '#'
 * @return next byte offset after the directive name or header path
 */
[[nodiscard]] static u32 lex_directive(CScanner* scanner, u32 start) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    scanner->state.directive = true;
    u32 name_start = skip_horizontal_blanks(line, start + 1U);
    u32 name_end = name_start;
    while (name_end < count && is_ident_char(line.ptr[name_end])) {
        name_end += 1U;
    }
    if (name_end == name_start) {
        lex_out_push(scanner->out, start, start + 1U, TOKEN_KEYWORD);
        return start + 1U;
    }
    lex_out_push(scanner->out, start, name_end, TOKEN_KEYWORD);
    if (!is_header_directive(slice_sub(line, name_start, name_end))) {
        return name_end;
    }
    u32 open = skip_horizontal_blanks(line, name_end);
    if (open >= count || line.ptr[open] != '<') {
        return name_end;
    }
    for (u32 cursor = open + 1U; cursor < count; cursor += 1U) {
        if (line.ptr[cursor] == '>') {
            lex_out_push(scanner->out, open, cursor + 1U, TOKEN_STRING);
            return cursor + 1U;
        }
    }
    return name_end;
}

/**
 * lex one c or c++ token in normal code mode at offset.
 *
 * @param scanner mutable c scanner state
 * @param offset current byte offset strictly less than scanner->count
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_code_token(CScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u8 byte = line.ptr[offset];
    if (lex_is_blank(byte)) {
        return offset + 1U;
    }
    u8 next = 0;
    if (offset + 1U < count) {
        next = line.ptr[offset + 1U];
    }
    if (byte == '/' && next == '/') {
        lex_out_push(scanner->out, offset, count, TOKEN_COMMENT);
        scanner->state.mode = C_MODE_LINE_COMMENT;
        return count;
    }
    if (byte == '/' && next == '*') {
        return lex_block(scanner, offset, offset + 2U);
    }
    bool first = scanner->at_start;
    scanner->at_start = false;
    if (byte == '#' && first) {
        return lex_directive(scanner, offset);
    }
    if (is_ident_start(byte)) {
        return lex_ident(scanner, offset);
    }
    const bool dot_digit = byte == '.' && lex_is_digit(next);
    if (lex_is_digit(byte) || dot_digit) {
        u32 end = scan_number(line, offset);
        lex_out_push(scanner->out, offset, end, TOKEN_NUMBER);
        return end;
    }
    if (byte == '"' || byte == '\'') {
        return lex_quoted(scanner, offset, offset + 1U, byte);
    }
    if (is_operator(byte)) {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
    }
    return offset + 1U;
}

/**
 * finalize end-of-line continuation state for strings, directives, and line comments.
 *
 * @param state mutable c lexer state
 * @param line line byte slice inspected for a trailing continuation backslash
 */
static void finish_state(CState* state, ByteSlice line) {
    bool continued = ends_with_backslash(line);
    switch (state->mode) {
    case C_MODE_CODE:
        state->directive = state->directive && continued;
        break;
    case C_MODE_BLOCK:
    case C_MODE_RAW:
        break;
    case C_MODE_STRING:
    case C_MODE_LINE_COMMENT:
        if (!continued) {
            state->mode = C_MODE_CODE;
            state->directive = false;
        }
        break;
    }
}

/**
 * lex one line of c or c++ source using state records {mode, directive, payload...}.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_c_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    CState initial = decode_state(table, incoming);
    CScanner scanner = {
        .line = line,
        .count = narrow_u32(line.len),
        .out = out,
        .state = initial,
        .at_start =
            !initial.directive && initial.mode != C_MODE_STRING && initial.mode != C_MODE_RAW,
    };
    u32 offset = 0;
    while (offset < scanner.count) {
        switch (scanner.state.mode) {
        case C_MODE_CODE:
            offset = lex_code_token(&scanner, offset);
            break;
        case C_MODE_BLOCK:
            offset = lex_block(&scanner, offset, offset);
            break;
        case C_MODE_STRING:
            offset = lex_quoted(&scanner, offset, offset, scanner.state.quote);
            break;
        case C_MODE_RAW:
            offset = lex_raw_rest(&scanner, offset);
            break;
        case C_MODE_LINE_COMMENT:
            lex_out_push(scanner.out, offset, scanner.count, TOKEN_COMMENT);
            offset = scanner.count;
            break;
        }
    }
    finish_state(&scanner.state, line);
    return intern_state(table, &scanner.state, &out->state);
}
