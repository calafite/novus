/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-10
 */
#include "syntax/lex_generic.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/lex_generic_spec.h"
#include "syntax/lex_util.h"
#include "syntax/state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t GEN_RECORD_LEN = 3;
constexpr uint8_t GEN_DEPTH_MAX = 250;
constexpr uint32_t GEN_CHAR_ESCAPE_MAX = 12;
constexpr uint32_t GEN_PREFIX_MAX = 3;

typedef enum : uint8_t {
    GEN_MODE_NORMAL = 0,
    GEN_MODE_BLOCK,
    GEN_MODE_QUOTE,
    GEN_MODE_TRIPLE,
    GEN_MODE_LONG_COMMENT,
    GEN_MODE_LONG_STRING,
    GEN_MODE_RAW,
    GEN_MODE_SCALAR,
} GenMode;

constexpr uint8_t GEN_MODE_LAST = GEN_MODE_SCALAR;

typedef struct {
    GenMode mode;
    uint8_t arg;
} GenState;

typedef struct {
    const LangSpec* spec;
    ByteSlice line;
    uint32_t n;
    uint32_t first;
    LexOut* out;
    GenState state;
    uint32_t parent_col;
} GenCtx;

/* the lowercase form of an ASCII letter, any other byte unchanged. */
static uint8_t fold_byte(uint8_t c) {
    if (c >= 'A' && c <= 'Z') {
        return (uint8_t)(c + ('a' - 'A'));
    }
    return c;
}

/* the byte length of the UTF-8 sequence a lead byte announces; stray bytes count as one. */
static uint32_t utf8_len(uint8_t lead) {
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

/* true when the character occurs in a null terminated list of characters. */
static bool has_char(const char* chars, uint8_t c) {
    if (chars == nullptr || c == 0) {
        return false;
    }
    for (const char* p = chars; *p != '\0'; p += 1) {
        if ((uint8_t)*p == c) {
            return true;
        }
    }
    return false;
}

/* the rule of a quote character, or nullptr when the language has no such string. */
static const QuoteRule* find_rule(const LangSpec* spec, uint8_t c) {
    if (spec->quotes == nullptr || c == 0) {
        return nullptr;
    }
    for (const QuoteRule* rule = spec->quotes; rule->quote != 0; rule += 1) {
        if (rule->quote == c) {
            return rule;
        }
    }
    return nullptr;
}

/* true when the byte can open any kind of string or char literal in the language. */
static bool is_quote_start(const LangSpec* spec, uint8_t c) {
    return find_rule(spec, c) != nullptr || (spec->char_quote != 0 && c == spec->char_quote);
}

static bool is_ident_start(const LangSpec* spec, uint8_t c) {
    return lex_is_alpha(c) || c == '_' || c >= 0x80U || (spec->ident_dollar && c == '$');
}

static bool is_ident_byte(const LangSpec* spec, uint8_t c) {
    return is_ident_start(spec, c) || lex_is_digit(c) || (spec->ident_dash && c == '-');
}

/*
 * the length of a pattern when it occurs in the line at the given offset, else zero. the match
 * never reads past the content of the line.
 */
static uint32_t match_at(const GenCtx* cx, uint32_t at, const char* pattern) {
    if (pattern == nullptr) {
        return 0;
    }
    uint32_t k = 0;
    while (pattern[k] != '\0') {
        if (at + k >= cx->n || cx->line.ptr[at + k] != (uint8_t)pattern[k]) {
            return 0;
        }
        k += 1U;
    }
    return k;
}

/* compares a word with a pattern, folding the case of the word when asked. */
static bool word_equals(const char* pattern, ByteSlice word, bool fold) {
    for (uint64_t k = 0; k < word.len; k += 1U) {
        uint8_t want = (uint8_t)pattern[k];
        if (want == 0) {
            return false;
        }
        uint8_t have = fold ? fold_byte(word.ptr[k]) : word.ptr[k];
        if (have != want) {
            return false;
        }
    }
    return pattern[word.len] == '\0';
}

static bool word_in(const char* const* list, ByteSlice word, bool fold) {
    if (list == nullptr) {
        return false;
    }
    for (uint32_t i = 0; list[i] != nullptr; i += 1U) {
        if (word_equals(list[i], word, fold)) {
            return true;
        }
    }
    return false;
}

/* the nearest byte before the offset that is not a blank, or zero at the start of the line. */
static uint8_t prev_byte(const GenCtx* cx, uint32_t at) {
    uint32_t i = at;
    while (i > 0) {
        i -= 1U;
        if (!lex_is_blank(cx->line.ptr[i])) {
            return cx->line.ptr[i];
        }
    }
    return 0;
}

/*
 * scans a block comment from the given offset. the comment began at start, which is zero when it
 * carried over from the previous line. nested openers raise the depth for languages that nest.
 * the state stays inside the comment when the line ends first.
 */
static uint32_t scan_block(GenCtx* cx, uint32_t start, uint32_t from, uint8_t depth_in) {
    const LangSpec* spec = cx->spec;
    uint32_t depth = depth_in;
    uint32_t j = from;
    while (j < cx->n) {
        uint32_t close_len = match_at(cx, j, spec->block_close);
        if (close_len > 0) {
            j += close_len;
            depth -= 1U;
            if (depth == 0) {
                lex_out_push(cx->out, start, j, TOKEN_COMMENT);
                cx->state = (GenState){ .mode = GEN_MODE_NORMAL };
                return j;
            }
            continue;
        }
        uint32_t open_len = spec->nest_blocks ? match_at(cx, j, spec->block_open) : 0;
        if (open_len > 0) {
            depth = depth < GEN_DEPTH_MAX ? depth + 1U : depth;
            j += open_len;
            continue;
        }
        j += 1U;
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, TOKEN_COMMENT);
    }
    cx->state = (GenState){ .mode = GEN_MODE_BLOCK, .arg = u8_from_u64(depth) };
    return cx->n;
}

/*
 * scans a string from the given offset up to its closing quote. an escape skips the next byte
 * unless the rule is raw. a string that is not multiline stops at the end of the line, except
 * after a trailing backslash, which carries it to the next line. in a raw string two quotes in a
 * row stand for one quote inside the string.
 */
static uint32_t scan_quote(GenCtx* cx, uint32_t start, uint32_t from, const QuoteRule* rule) {
    uint32_t j = from;
    while (j < cx->n) {
        uint8_t c = cx->line.ptr[j];
        if (c == '\\' && !rule->raw) {
            if (j + 1U >= cx->n) {
                lex_out_push(cx->out, start, cx->n, TOKEN_STRING);
                cx->state = (GenState){ .mode = GEN_MODE_QUOTE, .arg = rule->quote };
                return cx->n;
            }
            j += 2U;
            continue;
        }
        if (c == rule->quote) {
            bool doubled = rule->raw && j + 1U < cx->n && cx->line.ptr[j + 1U] == c;
            if (doubled) {
                j += 2U;
                continue;
            }
            lex_out_push(cx->out, start, j + 1U, TOKEN_STRING);
            cx->state = (GenState){ .mode = GEN_MODE_NORMAL };
            return j + 1U;
        }
        j += 1U;
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, TOKEN_STRING);
    }
    cx->state = rule->multiline ? (GenState){ .mode = GEN_MODE_QUOTE, .arg = rule->quote }
                                : (GenState){ .mode = GEN_MODE_NORMAL };
    return cx->n;
}

/* scans a triple quoted string; it always continues on the next line until three quotes close. */
static uint32_t scan_triple(GenCtx* cx, uint32_t start, uint32_t from, uint8_t quote) {
    uint32_t j = from;
    while (j < cx->n) {
        uint8_t c = cx->line.ptr[j];
        if (c == '\\') {
            j += 2U;
            continue;
        }
        if (c == quote && j + 2U < cx->n && cx->line.ptr[j + 1U] == quote
            && cx->line.ptr[j + 2U] == quote) {
            lex_out_push(cx->out, start, j + 3U, TOKEN_STRING);
            cx->state = (GenState){ .mode = GEN_MODE_NORMAL };
            return j + 3U;
        }
        j += 1U;
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, TOKEN_STRING);
    }
    cx->state = (GenState){ .mode = GEN_MODE_TRIPLE, .arg = quote };
    return cx->n;
}

/*
 * reads the opener of a long bracket (an open bracket, any number of equals signs, an open
 * bracket) at the offset. returns the offset after the opener and stores the level, or zero when
 * the text is not an opener.
 */
static uint32_t long_open(const GenCtx* cx, uint32_t at, uint8_t* level) {
    if (at >= cx->n || cx->line.ptr[at] != '[') {
        return 0;
    }
    uint32_t j = at + 1U;
    uint32_t equals = 0;
    while (j < cx->n && cx->line.ptr[j] == '=') {
        equals += 1U;
        j += 1U;
    }
    if (j >= cx->n || cx->line.ptr[j] != '[' || equals > GEN_DEPTH_MAX) {
        return 0;
    }
    *level = u8_from_u64(equals);
    return j + 1U;
}

/* scans a long bracket comment or string up to the closer with the same level. */
static uint32_t scan_long(
    GenCtx* cx,
    uint32_t start,
    uint32_t from,
    uint8_t level,
    bool is_comment
) {
    TokenKind kind = is_comment ? TOKEN_COMMENT : TOKEN_STRING;
    uint32_t j = from;
    while (j < cx->n) {
        if (cx->line.ptr[j] == ']') {
            uint32_t k = j + 1U;
            uint32_t equals = 0;
            while (k < cx->n && cx->line.ptr[k] == '=' && equals < level) {
                equals += 1U;
                k += 1U;
            }
            if (equals == level && k < cx->n && cx->line.ptr[k] == ']') {
                lex_out_push(cx->out, start, k + 1U, kind);
                cx->state = (GenState){ .mode = GEN_MODE_NORMAL };
                return k + 1U;
            }
        }
        j += 1U;
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, kind);
    }
    cx->state = (GenState){
        .mode = is_comment ? GEN_MODE_LONG_COMMENT : GEN_MODE_LONG_STRING,
        .arg = level,
    };
    return cx->n;
}

/* scans a raw string that closes at a quote followed by the given number of hashes. */
static uint32_t scan_raw(GenCtx* cx, uint32_t start, uint32_t from, uint8_t hashes) {
    uint32_t j = from;
    while (j < cx->n) {
        if (cx->line.ptr[j] == '"') {
            uint32_t k = j + 1U;
            uint32_t seen = 0;
            while (k < cx->n && cx->line.ptr[k] == '#' && seen < hashes) {
                seen += 1U;
                k += 1U;
            }
            if (seen == hashes) {
                lex_out_push(cx->out, start, k, TOKEN_STRING);
                cx->state = (GenState){ .mode = GEN_MODE_NORMAL };
                return k;
            }
        }
        j += 1U;
    }
    if (start < cx->n) {
        lex_out_push(cx->out, start, cx->n, TOKEN_STRING);
    }
    cx->state = (GenState){ .mode = GEN_MODE_RAW, .arg = hashes };
    return cx->n;
}

/*
 * continues a yaml block scalar. blank lines stay inside it, as does every line indented deeper
 * than the line that started it. returns the offset where normal lexing resumes, which is the end
 * of the line while the scalar goes on and zero once a shallower line ends it.
 */
static uint32_t scan_scalar(GenCtx* cx, uint32_t parent) {
    if (cx->first >= cx->n) {
        cx->state = (GenState){ .mode = GEN_MODE_SCALAR, .arg = u8_from_u64(parent) };
        return cx->n;
    }
    if (cx->first > parent) {
        lex_out_push(cx->out, cx->first, cx->n, TOKEN_STRING);
        cx->state = (GenState){ .mode = GEN_MODE_SCALAR, .arg = u8_from_u64(parent) };
        return cx->n;
    }
    cx->state = (GenState){ .mode = GEN_MODE_NORMAL };
    return 0;
}

/*
 * styles a char literal, or a rust lifetime or label when the quote does not close a literal.
 * a literal holds one character or one escape of bounded length.
 */
static uint32_t lex_char(GenCtx* cx, uint32_t start, uint32_t quote_at) {
    const LangSpec* spec = cx->spec;
    uint32_t j = quote_at + 1U;
    if (j >= cx->n) {
        return quote_at + 1U;
    }
    uint8_t c = cx->line.ptr[j];
    uint32_t k = j;
    if (c == '\\') {
        k = j + 2U;
        while (k < cx->n && k < j + GEN_CHAR_ESCAPE_MAX && cx->line.ptr[k] != '\'') {
            k += 1U;
        }
    } else if (c != '\'') {
        k = j + utf8_len(c);
    }
    if (k > j && k < cx->n && cx->line.ptr[k] == '\'') {
        lex_out_push(cx->out, start, k + 1U, TOKEN_STRING);
        return k + 1U;
    }
    uint32_t m = quote_at + 1U;
    while (m < cx->n && is_ident_byte(spec, cx->line.ptr[m])) {
        m += 1U;
    }
    return m;
}

/* opens the string whose quote sits at the offset; start also covers an attached prefix. */
static uint32_t lex_string_at(GenCtx* cx, uint32_t start, uint32_t quote_at) {
    const LangSpec* spec = cx->spec;
    uint8_t c = cx->line.ptr[quote_at];
    if (has_char(spec->triples, c) && quote_at + 2U < cx->n && cx->line.ptr[quote_at + 1U] == c
        && cx->line.ptr[quote_at + 2U] == c) {
        return scan_triple(cx, start, quote_at + 3U, c);
    }
    const QuoteRule* rule = find_rule(spec, c);
    if (rule == nullptr) {
        return lex_char(cx, start, quote_at);
    }
    return scan_quote(cx, start, quote_at + 1U, rule);
}

/*
 * a comment that starts at the offset: a line comment runs to the end of the line, a block
 * comment or a long bracket comment starts a scan. returns the next offset, or zero when no
 * comment starts here.
 */
static uint32_t lex_comment(GenCtx* cx, uint32_t i) {
    const LangSpec* spec = cx->spec;
    if (spec->line_comments != nullptr) {
        for (uint32_t k = 0; spec->line_comments[k] != nullptr; k += 1U) {
            uint32_t len = match_at(cx, i, spec->line_comments[k]);
            if (len == 0) {
                continue;
            }
            if (spec->comment_after_blank && i > 0 && !lex_is_blank(cx->line.ptr[i - 1U])) {
                continue;
            }
            uint8_t level = 0;
            uint32_t after = spec->long_brackets ? long_open(cx, i + len, &level) : 0;
            if (after > 0) {
                return scan_long(cx, i, after, level, true);
            }
            lex_out_push(cx->out, i, cx->n, TOKEN_COMMENT);
            return cx->n;
        }
    }
    uint32_t open_len = match_at(cx, i, spec->block_open);
    if (open_len > 0) {
        return scan_block(cx, i, i + open_len, 1);
    }
    return 0;
}

/* true where a yaml value may begin, so an apostrophe inside plain text is not a quote. */
static bool value_position(const GenCtx* cx, uint32_t at) {
    uint8_t p = prev_byte(cx, at);
    return p == 0 || p == ':' || p == '-' || p == ',' || p == '[' || p == '{' || p == '?';
}

/* strings and char literals that start at the offset, or zero when none does. */
static uint32_t lex_quoted(GenCtx* cx, uint32_t i, uint8_t c) {
    const LangSpec* spec = cx->spec;
    if (spec->long_brackets && c == '[') {
        uint8_t level = 0;
        uint32_t after = long_open(cx, i, &level);
        return after > 0 ? scan_long(cx, i, after, level, false) : 0;
    }
    if (!is_quote_start(spec, c)) {
        return 0;
    }
    if (spec->quotes_at_value && !value_position(cx, i)) {
        return 0;
    }
    return lex_string_at(cx, i, i);
}

/* decorators and attributes: an annotation name, or a whole bracketed rust attribute. */
static uint32_t lex_annotation(GenCtx* cx, uint32_t i, uint8_t c) {
    const LangSpec* spec = cx->spec;
    if (spec->decorator != 0 && c == spec->decorator && i + 1U < cx->n
        && (lex_is_alpha(cx->line.ptr[i + 1U]) || cx->line.ptr[i + 1U] == '_')) {
        if (spec->decorator_line_start && i != cx->first) {
            return 0;
        }
        uint32_t j = i + 1U;
        while (j < cx->n
               && (lex_is_alnum(cx->line.ptr[j]) || cx->line.ptr[j] == '_'
                   || cx->line.ptr[j] == '.')) {
            j += 1U;
        }
        lex_out_push(cx->out, i, j, TOKEN_PROPERTY);
        return j;
    }
    if (spec->attributes && c == '#') {
        uint32_t k = i + 1U;
        if (k < cx->n && cx->line.ptr[k] == '!') {
            k += 1U;
        }
        if (k >= cx->n || cx->line.ptr[k] != '[') {
            return 0;
        }
        uint32_t depth = 0;
        while (k < cx->n) {
            uint8_t b = cx->line.ptr[k];
            k += 1U;
            if (b == '[') {
                depth += 1U;
            } else if (b == ']') {
                depth -= 1U;
                if (depth == 0) {
                    break;
                }
            }
        }
        lex_out_push(cx->out, i, k, TOKEN_PROPERTY);
        return k;
    }
    return 0;
}

/*
 * styles a make variable reference starting at a dollar sign: a bracketed reference up to its
 * matching closer, or the dollar and the one character after it. a lone dollar is left alone.
 * returns the offset after the reference.
 */
static uint32_t make_ref(GenCtx* cx, uint32_t i) {
    uint32_t j = i + 1U;
    if (j >= cx->n) {
        return i + 1U;
    }
    uint8_t c = cx->line.ptr[j];
    uint32_t end = 0;
    if (c == '(' || c == '{') {
        uint8_t closer = c == '(' ? (uint8_t)')' : (uint8_t)'}';
        uint32_t depth = 1;
        end = j + 1U;
        while (end < cx->n && depth > 0) {
            if (cx->line.ptr[end] == c) {
                depth += 1U;
            } else if (cx->line.ptr[end] == closer) {
                depth -= 1U;
            }
            end += 1U;
        }
    } else {
        end = min_u32(j + utf8_len(c), cx->n);
    }
    lex_out_push(cx->out, i, end, TOKEN_VARIABLE);
    return end;
}

/*
 * true when the rest of the line after a yaml pipe or fold indicator holds only chomping and
 * indent marks, blanks and perhaps a comment, which makes the indicator a block scalar header.
 * stores the offset where the header ends.
 */
static bool scalar_header(const GenCtx* cx, uint32_t i, uint32_t* end) {
    uint32_t j = i + 1U;
    while (j < cx->n
           && (cx->line.ptr[j] == '-' || cx->line.ptr[j] == '+' || lex_is_digit(cx->line.ptr[j]))) {
        j += 1U;
    }
    uint32_t k = lex_skip_blanks(cx->line, j, cx->n);
    if (k < cx->n && !(cx->line.ptr[k] == '#' && k > j)) {
        return false;
    }
    uint8_t p = prev_byte(cx, i);
    if (p != 0 && p != ':' && p != '-' && p != '?') {
        return false;
    }
    *end = j;
    return true;
}

/* the tokens that only yaml or make have: anchors, tags, block scalars and make references. */
static uint32_t lex_special(GenCtx* cx, uint32_t i, uint8_t c) {
    const LangSpec* spec = cx->spec;
    switch (spec->style) {
    case LANG_STYLE_CODE:
        return 0;
    case LANG_STYLE_MAKE:
        return c == '$' ? make_ref(cx, i) : 0;
    case LANG_STYLE_YAML:
        break;
    }
    bool at_word = i == 0 || lex_is_blank(cx->line.ptr[i - 1U]);
    bool has_next = i + 1U < cx->n && !lex_is_blank(cx->line.ptr[i + 1U]);
    if ((c == '&' || c == '*' || c == '!') && at_word && has_next) {
        uint32_t j = i + 1U;
        while (j < cx->n && !lex_is_blank(cx->line.ptr[j]) && cx->line.ptr[j] != ','
               && cx->line.ptr[j] != ']' && cx->line.ptr[j] != '}') {
            j += 1U;
        }
        lex_out_push(cx->out, i, j, c == '!' ? TOKEN_TYPE : TOKEN_VARIABLE);
        return j;
    }
    uint32_t header_end = 0;
    if ((c == '|' || c == '>') && scalar_header(cx, i, &header_end)) {
        lex_out_push(cx->out, i, header_end, TOKEN_OPERATOR);
        cx->state = (GenState){ .mode = GEN_MODE_SCALAR, .arg = u8_from_u64(cx->parent_col) };
        return header_end;
    }
    return 0;
}

/*
 * scans a number: digits, letters for radix prefixes and suffixes, underscores, a fraction and a
 * signed exponent. a dot belongs to the number only when a digit follows it.
 */
static uint32_t lex_number(GenCtx* cx, uint32_t i) {
    uint32_t j = i;
    bool hex = cx->line.ptr[i] == '0' && i + 1U < cx->n
               && (cx->line.ptr[i + 1U] == 'x' || cx->line.ptr[i + 1U] == 'X');
    while (j < cx->n) {
        uint8_t c = cx->line.ptr[j];
        if (c == '.' && j + 1U < cx->n && lex_is_digit(cx->line.ptr[j + 1U])) {
            j += 1U;
        } else if ((c == 'e' || c == 'E') && !hex && j + 2U < cx->n
                   && (cx->line.ptr[j + 1U] == '+' || cx->line.ptr[j + 1U] == '-')
                   && lex_is_digit(cx->line.ptr[j + 2U])) {
            j += 2U;
        } else if (lex_is_alnum(c) || c == '_') {
            j += 1U;
        } else {
            break;
        }
    }
    lex_out_push(cx->out, i, j, TOKEN_NUMBER);
    return j;
}

static bool starts_number(const GenCtx* cx, uint32_t i, uint8_t c) {
    if (!cx->spec->numbers) {
        return false;
    }
    if (lex_is_digit(c)) {
        return true;
    }
    if (c != '.' || i + 1U >= cx->n || !lex_is_digit(cx->line.ptr[i + 1U])) {
        return false;
    }
    uint8_t before = i > 0 ? cx->line.ptr[i - 1U] : (uint8_t)' ';
    return !is_ident_byte(cx->spec, before) && before != ')' && before != ']';
}

/*
 * the token kind of an identifier: a listed word wins, then the capitalization classes, then
 * the call and macro forms that look at the byte after the word.
 */
static TokenKind classify_word(const GenCtx* cx, uint32_t start, uint32_t end) {
    const LangSpec* spec = cx->spec;
    ByteSlice word = slice_sub(cx->line, start, end);
    if (spec->first_word_only) {
        bool at_first =
            start == cx->first || (start == cx->first + 1U && cx->line.ptr[cx->first] == '-');
        if (!at_first || cx->line.ptr[0] == '\t') {
            return TOKEN_PLAIN;
        }
    }
    for (uint32_t g = 0; g < LANG_GROUPS_MAX; g += 1U) {
        if (word_in(spec->groups[g].words, word, spec->fold_case)) {
            return spec->groups[g].kind;
        }
    }
    uint8_t lead = word.ptr[0];
    if (spec->case_classes && lead >= 'A' && lead <= 'Z') {
        bool has_lower = false;
        bool all_caps = true;
        for (uint64_t k = 0; k < word.len; k += 1U) {
            uint8_t c = word.ptr[k];
            if ((c >= 'a' && c <= 'z') || c >= 0x80U) {
                has_lower = true;
            }
            if (!((c >= 'A' && c <= 'Z') || lex_is_digit(c) || c == '_')) {
                all_caps = false;
            }
        }
        if (has_lower || word.len == 1U) {
            return TOKEN_TYPE;
        }
        if (all_caps) {
            return TOKEN_CONSTANT;
        }
    }
    uint8_t after = end < cx->n ? cx->line.ptr[end] : 0;
    if (spec->calls && after == '(') {
        return TOKEN_FUNCTION;
    }
    if (spec->bang_calls && after == '!' && !(end + 1U < cx->n && cx->line.ptr[end + 1U] == '=')) {
        return TOKEN_FUNCTION;
    }
    return TOKEN_PLAIN;
}

/*
 * a string prefix glued to a quote (python r"", rust b"") or a rust raw string opener. returns
 * the offset after the string scan, or zero when the word is an ordinary identifier.
 */
static uint32_t lex_prefixed(GenCtx* cx, uint32_t start, uint32_t end) {
    const LangSpec* spec = cx->spec;
    ByteSlice word = slice_sub(cx->line, start, end);
    uint8_t c = cx->line.ptr[end];
    if (spec->hash_raw && (c == '"' || c == '#')
        && (slice_eq(word, slice_from_cstr("r")) || slice_eq(word, slice_from_cstr("br"))
            || slice_eq(word, slice_from_cstr("cr")))) {
        uint32_t k = end;
        uint32_t hashes = 0;
        while (k < cx->n && cx->line.ptr[k] == '#') {
            hashes += 1U;
            k += 1U;
        }
        if (k < cx->n && cx->line.ptr[k] == '"' && hashes <= GEN_DEPTH_MAX) {
            return scan_raw(cx, start, k + 1U, u8_from_u64(hashes));
        }
    }
    if (spec->prefixes != nullptr && word.len <= GEN_PREFIX_MAX && is_quote_start(spec, c)
        && word_in(spec->prefixes, word, true)) {
        return lex_string_at(cx, start, end);
    }
    return 0;
}

static uint32_t lex_word(GenCtx* cx, uint32_t i) {
    uint32_t j = i + 1U;
    while (j < cx->n && is_ident_byte(cx->spec, cx->line.ptr[j])) {
        j += 1U;
    }
    if (j < cx->n) {
        uint32_t next = lex_prefixed(cx, i, j);
        if (next > 0) {
            return next;
        }
    }
    TokenKind kind = classify_word(cx, i, j);
    if (kind != TOKEN_PLAIN) {
        lex_out_push(cx->out, i, j, kind);
    }
    return j;
}

/* lexes the token at the offset and returns the offset after it, always past the start. */
static uint32_t lex_token(GenCtx* cx, uint32_t i) {
    uint8_t c = cx->line.ptr[i];
    if (lex_is_blank(c)) {
        return i + 1U;
    }
    uint32_t next = lex_comment(cx, i);
    if (next == 0) {
        next = lex_quoted(cx, i, c);
    }
    if (next == 0) {
        next = lex_annotation(cx, i, c);
    }
    if (next == 0) {
        next = lex_special(cx, i, c);
    }
    if (next > 0) {
        return next;
    }
    if (starts_number(cx, i, c)) {
        return lex_number(cx, i);
    }
    if (is_ident_start(cx->spec, c)) {
        return lex_word(cx, i);
    }
    return i + 1U;
}

/*
 * the offset of the colon that ends a yaml key starting at the offset, or zero when the text is
 * not a key. a key is a quoted or plain scalar followed by a colon and a blank or the line end.
 */
static uint32_t yaml_key_colon(const GenCtx* cx, uint32_t i) {
    uint8_t c = cx->line.ptr[i];
    if (c == '"' || c == '\'') {
        uint32_t j = i + 1U;
        while (j < cx->n) {
            uint8_t b = cx->line.ptr[j];
            if (c == '"' && b == '\\') {
                j += 2U;
                continue;
            }
            if (b == c) {
                if (c == '\'' && j + 1U < cx->n && cx->line.ptr[j + 1U] == '\'') {
                    j += 2U;
                    continue;
                }
                break;
            }
            j += 1U;
        }
        uint32_t k = j < cx->n ? lex_skip_blanks(cx->line, j + 1U, cx->n) : cx->n;
        bool colon = k < cx->n && cx->line.ptr[k] == ':'
                     && (k + 1U == cx->n || lex_is_blank(cx->line.ptr[k + 1U]));
        return colon ? k : 0;
    }
    if (c == '#' || c == '[' || c == '{' || c == '|' || c == '>' || c == '&' || c == '*' || c == '!'
        || c == '%' || c == '@' || c == '`' || c == ',') {
        return 0;
    }
    for (uint32_t j = i + 1U; j < cx->n; j += 1U) {
        uint8_t b = cx->line.ptr[j];
        if (b == ':' && (j + 1U == cx->n || lex_is_blank(cx->line.ptr[j + 1U]))) {
            return j;
        }
        if (b == '#' && lex_is_blank(cx->line.ptr[j - 1U])) {
            return 0;
        }
    }
    return 0;
}

/*
 * styles the structure at the start of a yaml line: document markers, sequence dashes and a
 * leading key. records the column that a block scalar on this line must be indented beyond.
 * returns the offset where ordinary lexing continues.
 */
static uint32_t yaml_prefix(GenCtx* cx) {
    uint32_t i = cx->first;
    if (i >= cx->n) {
        return cx->n;
    }
    bool marker = match_at(cx, 0, "---") > 0 || match_at(cx, 0, "...") > 0;
    if (i == 0 && marker && (cx->n == 3U || lex_is_blank(cx->line.ptr[3]))) {
        lex_out_push(cx->out, 0, 3, TOKEN_OPERATOR);
        return 3;
    }
    cx->parent_col = i;
    while (i < cx->n && cx->line.ptr[i] == '-'
           && (i + 1U == cx->n || lex_is_blank(cx->line.ptr[i + 1U]))) {
        lex_out_push(cx->out, i, i + 1U, TOKEN_OPERATOR);
        cx->parent_col = i;
        i = lex_skip_blanks(cx->line, i + 1U, cx->n);
    }
    if (i >= cx->n) {
        return cx->n;
    }
    uint32_t colon = yaml_key_colon(cx, i);
    if (colon == 0) {
        return i;
    }
    cx->parent_col = i;
    uint32_t key_end = colon;
    while (key_end > i && lex_is_blank(cx->line.ptr[key_end - 1U])) {
        key_end -= 1U;
    }
    lex_out_push(cx->out, i, key_end, TOKEN_PROPERTY);
    lex_out_push(cx->out, colon, colon + 1U, TOKEN_OPERATOR);
    return colon + 1U;
}

/* styles a stretch of a make name: references as variables, the rest with the given kind. */
static void make_name(GenCtx* cx, uint32_t from, uint32_t to, TokenKind kind) {
    uint32_t j = from;
    while (j < to) {
        uint8_t c = cx->line.ptr[j];
        if (lex_is_blank(c)) {
            j += 1U;
        } else if (c == '$') {
            j = make_ref(cx, j);
        } else {
            uint32_t k = j;
            while (k < to && !lex_is_blank(cx->line.ptr[k]) && cx->line.ptr[k] != '$') {
                k += 1U;
            }
            lex_out_push(cx->out, j, k, kind);
            j = k;
        }
    }
}

/* the first word of a make line is a directive, which has no rule or assignment part. */
static bool make_directive(const GenCtx* cx, uint32_t i) {
    uint32_t start = cx->line.ptr[i] == '-' ? i + 1U : i;
    uint32_t end = start;
    while (end < cx->n && lex_is_alpha(cx->line.ptr[end])) {
        end += 1U;
    }
    if (end == start) {
        return false;
    }
    return word_in(cx->spec->groups[0].words, slice_sub(cx->line, start, end), false);
}

/*
 * styles the head of a make line: the variable of an assignment with its operator, or the
 * targets of a rule with the colon. recipe lines, comments and directives have no head.
 * returns the offset where ordinary lexing continues.
 */
static uint32_t make_prefix(GenCtx* cx) {
    uint32_t i = cx->first;
    if (i >= cx->n || cx->line.ptr[0] == '\t' || cx->line.ptr[i] == '#' || make_directive(cx, i)) {
        return 0;
    }
    uint32_t j = i;
    while (j < cx->n) {
        uint8_t c = cx->line.ptr[j];
        if (c == '$' && j + 1U < cx->n
            && (cx->line.ptr[j + 1U] == '(' || cx->line.ptr[j + 1U] == '{')) {
            uint32_t depth = 0;
            uint8_t open = cx->line.ptr[j + 1U];
            uint8_t closer = open == '(' ? (uint8_t)')' : (uint8_t)'}';
            j += 1U;
            while (j < cx->n) {
                if (cx->line.ptr[j] == open) {
                    depth += 1U;
                } else if (cx->line.ptr[j] == closer) {
                    depth -= 1U;
                }
                j += 1U;
                if (depth == 0) {
                    break;
                }
            }
            continue;
        }
        if (c == '$') {
            j += 2U;
            continue;
        }
        if (c == '#') {
            return 0;
        }
        if (c == '=') {
            uint32_t op = j;
            while (op > i
                   && (cx->line.ptr[op - 1U] == ':' || cx->line.ptr[op - 1U] == '?'
                       || cx->line.ptr[op - 1U] == '+' || cx->line.ptr[op - 1U] == '!')) {
                op -= 1U;
            }
            make_name(cx, i, op, TOKEN_VARIABLE);
            lex_out_push(cx->out, op, j + 1U, TOKEN_OPERATOR);
            return j + 1U;
        }
        if (c == ':') {
            uint32_t k = j + 1U;
            while (k < cx->n && cx->line.ptr[k] == ':') {
                k += 1U;
            }
            if (k < cx->n && cx->line.ptr[k] == '=') {
                make_name(cx, i, j, TOKEN_VARIABLE);
                lex_out_push(cx->out, j, k + 1U, TOKEN_OPERATOR);
                return k + 1U;
            }
            make_name(cx, i, j, TOKEN_FUNCTION);
            lex_out_push(cx->out, j, k, TOKEN_OPERATOR);
            return k;
        }
        j += 1U;
    }
    return 0;
}

/*
 * decodes the incoming record. a record that is malformed or does not belong to the language,
 * such as a triple quote mode for a language without triple quotes, decodes to plain text.
 */
static GenState decode_state(const LangSpec* spec, const StateTable* table, LineState in) {
    GenState plain = { .mode = GEN_MODE_NORMAL };
    ByteSlice rec = state_table_get(table, in);
    if (rec.len != GEN_RECORD_LEN || rec.ptr[0] == 0 || rec.ptr[0] > GEN_MODE_LAST
        || rec.ptr[2] != 0) {
        return plain;
    }
    GenState st = { .mode = (GenMode)rec.ptr[0], .arg = rec.ptr[1] };
    bool valid = false;
    switch (st.mode) {
    case GEN_MODE_NORMAL:
        break;
    case GEN_MODE_BLOCK:
        valid = spec->block_open != nullptr && st.arg >= 1U
                && st.arg <= (spec->nest_blocks ? GEN_DEPTH_MAX : 1U);
        break;
    case GEN_MODE_QUOTE:
        valid = find_rule(spec, st.arg) != nullptr;
        break;
    case GEN_MODE_TRIPLE:
        valid = has_char(spec->triples, st.arg);
        break;
    case GEN_MODE_LONG_COMMENT:
    case GEN_MODE_LONG_STRING:
        valid = spec->long_brackets && st.arg <= GEN_DEPTH_MAX;
        break;
    case GEN_MODE_RAW:
        valid = spec->hash_raw && st.arg <= GEN_DEPTH_MAX;
        break;
    case GEN_MODE_SCALAR:
        valid = spec->style == LANG_STYLE_YAML;
        break;
    }
    return valid ? st : plain;
}

/*
 * resumes a construct that began on an earlier line. returns the offset where ordinary lexing
 * starts, which is zero when the incoming state is plain text or the scalar ended.
 */
static uint32_t resume(GenCtx* cx, GenState in) {
    switch (in.mode) {
    case GEN_MODE_NORMAL:
        return 0;
    case GEN_MODE_BLOCK:
        return scan_block(cx, 0, 0, in.arg);
    case GEN_MODE_QUOTE:
        return scan_quote(cx, 0, 0, find_rule(cx->spec, in.arg));
    case GEN_MODE_TRIPLE:
        return scan_triple(cx, 0, 0, in.arg);
    case GEN_MODE_LONG_COMMENT:
        return scan_long(cx, 0, 0, in.arg, true);
    case GEN_MODE_LONG_STRING:
        return scan_long(cx, 0, 0, in.arg, false);
    case GEN_MODE_RAW:
        return scan_raw(cx, 0, 0, in.arg);
    case GEN_MODE_SCALAR:
        return scan_scalar(cx, in.arg);
    }
    return 0;
}

bool lex_generic_serves(LexerKind kind) {
    return lex_generic_spec(kind) != nullptr;
}

/*
 * lexes one line. the incoming record is decoded and any open construct is finished first. the
 * rest of the line is split into tokens one after another, with the line structure of yaml and
 * make styled up front. the outgoing state is interned from whatever construct is still open
 * at the end of the line.
 */
[[nodiscard]] ExecStatus lex_generic_line(
    LexerKind kind,
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    const LangSpec* spec = lex_generic_spec(kind);
    assert(spec != nullptr);
    uint32_t n = lex_content_len(line);
    GenCtx cx = {
        .spec = spec,
        .line = line,
        .n = n,
        .first = lex_skip_blanks(line, 0, n),
        .out = out,
        .state = { .mode = GEN_MODE_NORMAL },
    };
    uint32_t i = resume(&cx, decode_state(spec, table, in));
    bool fresh = cx.state.mode == GEN_MODE_NORMAL;
    if (i == 0 && fresh) {
        switch (spec->style) {
        case LANG_STYLE_CODE:
            break;
        case LANG_STYLE_YAML:
            i = yaml_prefix(&cx);
            break;
        case LANG_STYLE_MAKE:
            i = make_prefix(&cx);
            break;
        }
    }
    while (i < n) {
        i = lex_token(&cx, i);
    }
    out->state = LINE_STATE_DEFAULT;
    if (cx.state.mode == GEN_MODE_NORMAL) {
        return STATUS_OK;
    }
    const uint8_t record[GEN_RECORD_LEN] = { (uint8_t)cx.state.mode, cx.state.arg, 0 };
    return lex_intern_record(table, record, GEN_RECORD_LEN, &out->state);
}

/* true when the name is the base word followed only by digits and dots, like python3.12. */
static bool versioned(ByteSlice name, const char* base) {
    ByteSlice head = slice_from_cstr(base);
    if (!slice_starts_with(name, head)) {
        return false;
    }
    for (uint64_t i = head.len; i < name.len; i += 1U) {
        if (!lex_is_digit(name.ptr[i]) && name.ptr[i] != '.') {
            return false;
        }
    }
    return true;
}

/* maps an interpreter name from a "#!" line to a generic kind; unknown names stay plain. */
LexerKind lex_generic_from_interpreter(ByteSlice name) {
    if (versioned(name, "python") || versioned(name, "pypy")) {
        return LEXER_PYTHON;
    }
    if (versioned(name, "lua") || slice_eq(name, slice_from_cstr("luajit"))) {
        return LEXER_LUA;
    }
    if (slice_eq(name, slice_from_cstr("node")) || slice_eq(name, slice_from_cstr("nodejs"))
        || slice_eq(name, slice_from_cstr("deno")) || slice_eq(name, slice_from_cstr("bun"))) {
        return LEXER_JAVASCRIPT;
    }
    if (slice_eq(name, slice_from_cstr("ts-node")) || slice_eq(name, slice_from_cstr("tsx"))) {
        return LEXER_TYPESCRIPT;
    }
    return LEXER_PLAIN;
}
