/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-28
 */
#include "lex_shell.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "lex_util.h"
#include "state_table.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 HEREDOC_TERM_MAX = 32;
static constexpr u32 SH_HEADER_LEN = 2;
static constexpr u32 SH_NONE = UINT32_MAX;

typedef enum : u8 {
    SH_MODE_CODE = 0,
    SH_MODE_SQUOTE,
    SH_MODE_DQUOTE,
    SH_MODE_HEREDOC,
} ShMode;

static constexpr u8 SH_MODE_LAST = SH_MODE_HEREDOC;
static constexpr u8 SH_FLAG_STRIP_TABS = 1U << 0;
static constexpr u8 SH_FLAG_RAW = 1U << 1;

typedef struct {
    ShMode mode;
    u8 flags;
    u8 term_len;
    u8 term[HEREDOC_TERM_MAX];
} ShState;

typedef struct {
    ByteSlice line;
    u32 count;
    LexOut* out;
    ShState state;
    ShState pending;
    bool has_pending;
    bool cmd_pos;
    bool fn_name;
    bool decl;
    bool backtick;
    u8 in_wait;
    u32 arith;
    u32 assign_end;
} ShScanner;

typedef struct {
    u8 text[HEREDOC_TERM_MAX];
    u32 length;
    u32 end;
    bool quoted;
    bool too_long;
} Delim;

static const char* const KEYWORDS[] = {
    "!",        "case", "coproc", "do",   "done", "elif",  "else",  "esac", "fi", "for",
    "function", "if",   "select", "then", "time", "until", "while", "{",    "}",
};

static const char* const BUILTINS[] = {
    ".",       ":",         "[",        "[[",      "alias",   "bg",       "bind",     "break",
    "builtin", "caller",    "cd",       "command", "compgen", "complete", "continue", "declare",
    "dirs",    "disown",    "echo",     "enable",  "eval",    "exec",     "exit",     "export",
    "false",   "fc",        "fg",       "getopts", "hash",    "help",     "history",  "jobs",
    "kill",    "let",       "local",    "logout",  "popd",    "printf",   "pushd",    "pwd",
    "read",    "readarray", "readonly", "return",  "set",     "shift",    "shopt",    "source",
    "suspend", "test",      "times",    "trap",    "true",    "type",     "typeset",  "ulimit",
    "umask",   "unalias",   "unset",    "wait",
};

static const char* const DECLARATIONS[] = {
    "declare", "export", "local", "readonly", "typeset",
};

static const char* const INTERPRETERS[] = {
    "ash", "bash", "dash", "ksh", "mksh", "pdksh", "sh", "zsh",
};

static constexpr u32 KEYWORD_COUNT = static_cast(u32, sizeof(KEYWORDS) / sizeof(KEYWORDS[0]));
static constexpr u32 BUILTIN_COUNT = static_cast(u32, sizeof(BUILTINS) / sizeof(BUILTINS[0]));
static constexpr u32 DECLARATION_COUNT =
    static_cast(u32, sizeof(DECLARATIONS) / sizeof(DECLARATIONS[0]));
static constexpr u32 INTERPRETER_COUNT =
    static_cast(u32, sizeof(INTERPRETERS) / sizeof(INTERPRETERS[0]));

/**
 * test whether word appears in a fixed-length string table.
 *
 * @param table array of NUL-terminated word literals
 * @param count element count of table
 * @param word candidate byte slice
 * @return true when word matches any entry in table
 */
[[nodiscard]] static bool in_table(const char* const* table, u32 count, ByteSlice word) {
    for (u32 index = 0; index < count; index += 1U) {
        if (slice_eq(word, slice_from_cstr(table[index]))) {
            return true;
        }
    }
    return false;
}

/**
 * test whether byte is a shell metacharacter that separates words.
 *
 * @param byte byte value to classify
 * @return true for semicolon, ampersand, pipe, angle brackets, or parentheses
 */
[[nodiscard]] static bool is_meta(u8 byte) {
    switch (byte) {
    case ';':
    case '&':
    case '|':
    case '<':
    case '>':
    case '(':
    case ')':
        return true;
    default:
        return false;
    }
}

/**
 * test whether byte terminates an unquoted shell word.
 *
 * @param byte byte value to classify
 * @return true for blanks, metacharacters, quotes, backticks, or dollar signs
 */
[[nodiscard]] static bool is_word_stop(u8 byte) {
    return lex_is_blank(byte) || is_meta(byte) || byte == '\'' || byte == '"' || byte == '`'
           || byte == '$';
}

/**
 * test whether byte can start a shell variable name.
 *
 * @param byte byte value to classify
 * @return true for ASCII letters or underscore
 */
[[nodiscard]] static bool is_name_start(u8 byte) {
    return lex_is_alpha(byte) || byte == '_';
}

/**
 * test whether byte can continue a shell variable name.
 *
 * @param byte byte value to classify
 * @return true for name start bytes or ASCII digits
 */
[[nodiscard]] static bool is_name_char(u8 byte) {
    return is_name_start(byte) || lex_is_digit(byte);
}

/**
 * test whether byte is a single-character shell special parameter.
 *
 * @param byte byte value to classify
 * @return true for '@', '*', '#', '?', '$', '!', or '-'
 */
[[nodiscard]] static bool is_special_param(u8 byte) {
    switch (byte) {
    case '@':
    case '*':
    case '#':
    case '?':
    case '$':
    case '!':
    case '-':
        return true;
    default:
        return false;
    }
}

/**
 * decode the incoming shell line state record into a structured ShState.
 *
 * @param table non-null state table owning the record
 * @param incoming line state handle to decode
 * @return decoded shell state, defaulting to normal code mode on malformed records
 */
[[nodiscard]] static ShState decode_state(const StateTable* table, LineState incoming) {
    ShState state = { .mode = SH_MODE_CODE };
    ByteSlice record = state_table_get(table, incoming);
    if (record.len < SH_HEADER_LEN || record.ptr[0] > SH_MODE_LAST) {
        return state;
    }
    state.mode = static_cast(ShMode, record.ptr[0]);
    state.flags = record.ptr[1];
    if (state.mode != SH_MODE_HEREDOC) {
        return state;
    }
    ByteSlice payload = slice_drop(record, SH_HEADER_LEN);
    if (payload.len == 0 || payload.len > HEREDOC_TERM_MAX) {
        state.mode = SH_MODE_CODE;
        return state;
    }
    state.term_len = narrow_u8(payload.len);
    core_memcpy(state.term, payload.ptr, payload.len);
    return state;
}

/**
 * intern the outgoing shell lexer state into table.
 *
 * @param table non-null state table
 * @param state shell state to encode
 * @param out non-null output receiving the interned line state handle
 * @return execution status from state interning
 */
[[nodiscard]] static ExecStatus intern_state(
    StateTable* table,
    const ShState* state,
    LineState* out
) {
    *out = LINE_STATE_DEFAULT;
    if (state->mode == SH_MODE_CODE) {
        return STATUS_OK;
    }
    u8 record[SH_HEADER_LEN + HEREDOC_TERM_MAX];
    record[0] = state->mode;
    record[1] = 0;
    u64 length = SH_HEADER_LEN;
    if (state->mode == SH_MODE_HEREDOC) {
        record[1] = state->flags;
        core_memcpy(record + length, state->term, state->term_len);
        length += state->term_len;
    }
    return lex_intern_record(table, record, length, out);
}

typedef struct {
    u8 open;
    u8 close;
} DelimPair;

typedef struct {
    u32 start;
    u32 from;
} ScanSpan;

/**
 * find the exclusive offset past the delimiter matching an already opened pair.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param from inclusive offset after the opening delimiter
 * @param pair opening and closing delimiter bytes
 * @return offset immediately after the matching close, or count when unclosed
 */
[[nodiscard]] static u32 close_depth(ByteSlice line, u32 count, u32 from, DelimPair pair) {
    u32 depth = 1;
    u32 cursor = from;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        if (byte == '\\') {
            cursor += 2U;
            continue;
        }
        if (byte == pair.open) {
            depth += 1U;
        } else if (byte == pair.close) {
            depth -= 1U;
            if (depth == 0) {
                return cursor + 1U;
            }
        }
        cursor += 1U;
    }
    return count;
}

/**
 * compute the exclusive end offset of a parameter or command expansion starting at '$'.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset offset of the leading '$'
 * @return offset past the expansion, or offset when '$' stands alone
 */
[[nodiscard]] static u32 expansion_end(ByteSlice line, u32 count, u32 offset) {
    if (offset + 1U >= count) {
        return offset;
    }
    u8 next = line.ptr[offset + 1U];
    if (next == '{') {
        DelimPair pair = { .open = '{', .close = '}' };
        return close_depth(line, count, offset + 2U, pair);
    }
    if (next == '(') {
        DelimPair pair = { .open = '(', .close = ')' };
        return close_depth(line, count, offset + 2U, pair);
    }
    if (is_name_start(next)) {
        u32 cursor = offset + 2U;
        while (cursor < count && is_name_char(line.ptr[cursor])) {
            cursor += 1U;
        }
        return cursor;
    }
    if (lex_is_digit(next) || is_special_param(next)) {
        return offset + 2U;
    }
    return offset;
}

/**
 * find the exclusive end offset of a backtick command substitution starting at offset.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset offset of the opening backtick
 * @return offset immediately after the closing backtick, or count when unclosed
 */
[[nodiscard]] static u32 backtick_end(ByteSlice line, u32 count, u32 offset) {
    u32 cursor = offset + 1U;
    while (cursor < count) {
        if (line.ptr[cursor] == '\\') {
            cursor += 2U;
            continue;
        }
        if (line.ptr[cursor] == '`') {
            return cursor + 1U;
        }
        cursor += 1U;
    }
    return count;
}

/**
 * test whether offset starts a shell word following start-of-line, blank, or metacharacter.
 *
 * @param line line byte slice
 * @param offset byte offset to test
 * @return true when offset begins a new shell word
 */
[[nodiscard]] static bool at_word_start(ByteSlice line, u32 offset) {
    if (offset == 0) {
        return true;
    }
    u8 prev = line.ptr[offset - 1U];
    return lex_is_blank(prev) || is_meta(prev);
}

/**
 * advance shell parser context after consuming an ordinary word.
 *
 * @param scanner mutable shell scanner state
 */
static void note_word(ShScanner* scanner) {
    scanner->cmd_pos = false;
    if (scanner->in_wait == 1U) {
        scanner->in_wait = 2U;
    } else if (scanner->in_wait == 2U) {
        scanner->in_wait = 0;
    }
}

/**
 * reset shell parser context after consuming a command separator.
 *
 * @param scanner mutable shell scanner state
 */
static void note_separator(ShScanner* scanner) {
    scanner->cmd_pos = true;
    scanner->in_wait = 0;
    scanner->decl = false;
    scanner->fn_name = false;
}

/**
 * scan double-quoted or unquoted heredoc content, highlighting embedded expansions.
 *
 * @param scanner mutable shell scanner state
 * @param span inclusive segment start and search start offsets
 * @param quote closing quote byte, or zero for an expanding heredoc body
 * @param end non-null output receiving the exclusive end offset
 * @return true when a closing quote was matched
 */
[[nodiscard]] static bool lex_quoted_body(ShScanner* scanner, ScanSpan span, u8 quote, u32* end) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 segment = span.start;
    u32 cursor = span.from;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        if (byte == '\\') {
            cursor += 2U;
            continue;
        }
        if (quote != 0 && byte == quote) {
            lex_out_push(scanner->out, segment, cursor + 1U, TOKEN_STRING);
            *end = cursor + 1U;
            return true;
        }
        u32 expansion_to = cursor;
        if (byte == '$') {
            expansion_to = expansion_end(line, count, cursor);
        } else if (byte == '`') {
            expansion_to = backtick_end(line, count, cursor);
        }
        if (expansion_to > cursor) {
            if (segment < cursor) {
                lex_out_push(scanner->out, segment, cursor, TOKEN_STRING);
            }
            lex_out_push(scanner->out, cursor, expansion_to, TOKEN_VARIABLE);
            segment = expansion_to;
            cursor = expansion_to;
            continue;
        }
        cursor += 1U;
    }
    if (segment < count) {
        lex_out_push(scanner->out, segment, count, TOKEN_STRING);
    }
    *end = count;
    return false;
}

/**
 * scan a single-quoted shell string starting at from and emit its span from start.
 *
 * @param scanner mutable shell scanner state
 * @param start inclusive span start offset
 * @param from inclusive search start offset inside the string body
 * @return exclusive end offset of the emitted string span
 */
[[nodiscard]] static u32 lex_squote(ShScanner* scanner, u32 start, u32 from) {
    for (u32 cursor = from; cursor < scanner->count; cursor += 1U) {
        if (scanner->line.ptr[cursor] == '\'') {
            lex_out_push(scanner->out, start, cursor + 1U, TOKEN_STRING);
            scanner->state.mode = SH_MODE_CODE;
            note_word(scanner);
            return cursor + 1U;
        }
    }
    if (start < scanner->count) {
        lex_out_push(scanner->out, start, scanner->count, TOKEN_STRING);
    }
    scanner->state.mode = SH_MODE_SQUOTE;
    return scanner->count;
}

/**
 * scan a double-quoted shell string starting at from and emit its spans from start.
 *
 * @param scanner mutable shell scanner state
 * @param start inclusive span start offset
 * @param from inclusive search start offset inside the string body
 * @return exclusive end offset of the emitted string span
 */
[[nodiscard]] static u32 lex_dquote(ShScanner* scanner, u32 start, u32 from) {
    u32 end = scanner->count;
    ScanSpan span = { .start = start, .from = from };
    bool closed = lex_quoted_body(scanner, span, '"', &end);
    if (closed) {
        scanner->state.mode = SH_MODE_CODE;
        note_word(scanner);
    } else {
        scanner->state.mode = SH_MODE_DQUOTE;
    }
    return end;
}

/**
 * lex an arithmetic opener, command substitution, or variable expansion starting at '$'.
 *
 * @param scanner mutable shell scanner state
 * @param offset offset of the leading '$'
 * @return exclusive end offset of the consumed token
 */
[[nodiscard]] static u32 lex_dollar(ShScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    if (offset + 2U < count) {
        if (line.ptr[offset + 1U] == '(' && line.ptr[offset + 2U] == '(') {
            lex_out_push(scanner->out, offset, offset + 3U, TOKEN_OPERATOR);
            scanner->arith += 2U;
            scanner->cmd_pos = false;
            return offset + 3U;
        }
    }
    if (offset + 1U < count && line.ptr[offset + 1U] == '(') {
        lex_out_push(scanner->out, offset, offset + 2U, TOKEN_OPERATOR);
        if (scanner->arith > 0) {
            scanner->arith += 1U;
        }
        note_separator(scanner);
        return offset + 2U;
    }
    u32 end = expansion_end(line, count, offset);
    if (end > offset) {
        lex_out_push(scanner->out, offset, end, TOKEN_VARIABLE);
        note_word(scanner);
        return end;
    }
    note_word(scanner);
    return offset + 1U;
}

/**
 * append one decoded byte to a heredoc delimiter buffer, flagging overflow.
 *
 * @param delim mutable delimiter accumulator
 * @param byte literal delimiter byte to append
 */
static void delim_push(Delim* delim, u8 byte) {
    if (delim->length < HEREDOC_TERM_MAX) {
        delim->text[delim->length] = byte;
        delim->length += 1U;
    } else {
        delim->too_long = true;
    }
}

/**
 * parse a possibly quoted or escaped heredoc terminator starting at from.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param from inclusive start offset of the delimiter word
 * @return parsed terminator metadata
 */
[[nodiscard]] static Delim parse_delim(ByteSlice line, u32 count, u32 from) {
    Delim delim = { .end = from };
    u32 cursor = from;
    while (cursor < count) {
        u8 byte = line.ptr[cursor];
        if (lex_is_blank(byte) || is_meta(byte)) {
            break;
        }
        u8 literal = byte;
        if (byte == '\'' || byte == '"') {
            delim.quoted = true;
            cursor += 1U;
            while (cursor < count && line.ptr[cursor] != byte) {
                u8 inner = line.ptr[cursor];
                const bool escaped = byte == '"' && inner == '\\';
                if (escaped && cursor + 1U < count) {
                    cursor += 1U;
                    inner = line.ptr[cursor];
                }
                delim_push(&delim, inner);
                cursor += 1U;
            }
            if (cursor < count) {
                cursor += 1U;
            }
            continue;
        }
        if (byte == '\\') {
            delim.quoted = true;
            cursor += 1U;
            if (cursor >= count) {
                break;
            }
            literal = line.ptr[cursor];
        }
        delim_push(&delim, literal);
        cursor += 1U;
    }
    delim.end = cursor;
    return delim;
}

/**
 * lex a heredoc opener "<<" or "<<-" and schedule the first valid terminator for subsequent lines.
 *
 * @param scanner mutable shell scanner state
 * @param offset offset of the opening "<<"
 * @return offset immediately after the delimiter or operator
 */
[[nodiscard]] static u32 lex_heredoc_open(ShScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 op_end = offset + 2U;
    bool strip = false;
    if (op_end < count && line.ptr[op_end] == '-') {
        strip = true;
        op_end += 1U;
    }
    lex_out_push(scanner->out, offset, op_end, TOKEN_OPERATOR);
    u32 word_start = lex_skip_blanks(line, op_end, count);
    Delim delim = parse_delim(line, count, word_start);
    if (delim.end == word_start) {
        return op_end;
    }
    lex_out_push(scanner->out, word_start, delim.end, TOKEN_CONSTANT);
    const bool ready = !scanner->has_pending && !delim.too_long;
    if (ready && delim.length > 0) {
        u8 flags = 0;
        if (strip) {
            flags |= SH_FLAG_STRIP_TABS;
        }
        if (delim.quoted) {
            flags |= SH_FLAG_RAW;
        }
        scanner->has_pending = true;
        scanner->pending = (ShState){
            .mode = SH_MODE_HEREDOC,
            .flags = flags,
            .term_len = narrow_u8(delim.length),
        };
        core_memcpy(scanner->pending.term, delim.text, delim.length);
    }
    return delim.end;
}

/**
 * lex a '<' redirection, here-string, heredoc opener, or process substitution operator.
 *
 * @param scanner mutable shell scanner state
 * @param offset offset of the leading '<'
 * @param next following byte, or zero at end of line
 * @return offset immediately after the consumed operator
 */
[[nodiscard]] static u32 lex_lt_operator(ShScanner* scanner, u32 offset, u8 next) {
    if (next == '<') {
        if (offset + 2U < scanner->count && scanner->line.ptr[offset + 2U] == '<') {
            lex_out_push(scanner->out, offset, offset + 3U, TOKEN_OPERATOR);
            return offset + 3U;
        }
        if (scanner->arith == 0) {
            return lex_heredoc_open(scanner, offset);
        }
        lex_out_push(scanner->out, offset, offset + 2U, TOKEN_OPERATOR);
        return offset + 2U;
    }
    if (next == '(') {
        lex_out_push(scanner->out, offset, offset + 2U, TOKEN_OPERATOR);
        note_separator(scanner);
        return offset + 2U;
    }
    lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
    return offset + 1U;
}

/**
 * lex a shell metacharacter operator at offset and update arithmetic and command position state.
 *
 * @param scanner mutable shell scanner state
 * @param offset offset of the operator byte
 * @return offset immediately after the consumed operator
 */
[[nodiscard]] static u32 lex_operator(ShScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u8 byte = line.ptr[offset];
    u8 next = 0;
    if (offset + 1U < count) {
        next = line.ptr[offset + 1U];
    }
    switch (byte) {
    case '<':
        return lex_lt_operator(scanner, offset, next);
    case '>':
        if (next == '(') {
            lex_out_push(scanner->out, offset, offset + 2U, TOKEN_OPERATOR);
            note_separator(scanner);
            return offset + 2U;
        }
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        return offset + 1U;
    case '(':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        if (scanner->arith > 0) {
            scanner->arith += 1U;
        } else if (next == '(' && scanner->cmd_pos) {
            lex_out_push(scanner->out, offset + 1U, offset + 2U, TOKEN_OPERATOR);
            scanner->arith = 2U;
            scanner->cmd_pos = false;
            return offset + 2U;
        }
        note_separator(scanner);
        return offset + 1U;
    case ')':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        if (scanner->arith > 0) {
            scanner->arith -= 1U;
        }
        note_separator(scanner);
        return offset + 1U;
    case '&':
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        if (offset > 0) {
            const u8 prev = line.ptr[offset - 1U];
            if (prev == '>' || prev == '<') {
                return offset + 1U;
            }
        }
        note_separator(scanner);
        return offset + 1U;
    default:
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        note_separator(scanner);
        return offset + 1U;
    }
}

/**
 * scan an unquoted shell word respecting backslash escapes.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param offset starting byte offset of the word
 * @return exclusive end offset of the word
 */
[[nodiscard]] static u32 scan_word(ByteSlice line, u32 count, u32 offset) {
    u32 cursor = offset;
    while (cursor < count && !is_word_stop(line.ptr[cursor])) {
        if (line.ptr[cursor] == '\\') {
            cursor = min_u32(cursor + 2U, count);
        } else {
            cursor += 1U;
        }
    }
    return cursor;
}

/**
 * test whether word begins with a hexadecimal prefix 0x or 0X followed by digits.
 *
 * @param word candidate word slice
 * @return true when word starts with a hex prefix and has at least one more byte
 */
[[nodiscard]] static bool has_hex_prefix(ByteSlice word) {
    if (word.len <= 2U || word.ptr[0] != '0') {
        return false;
    }
    return word.ptr[1] == 'x' || word.ptr[1] == 'X';
}

/**
 * test whether word is an unsigned decimal or hexadecimal integer literal.
 *
 * @param word candidate word slice
 * @return true when all bytes form a valid integer token
 */
[[nodiscard]] static bool is_number_word(ByteSlice word) {
    if (word.len == 0) {
        return false;
    }
    if (has_hex_prefix(word)) {
        for (u64 index = 2; index < word.len; index += 1U) {
            if (!lex_is_hex_digit(word.ptr[index])) {
                return false;
            }
        }
        return true;
    }
    for (u64 index = 0; index < word.len; index += 1U) {
        if (!lex_is_digit(word.ptr[index])) {
            return false;
        }
    }
    return true;
}

/**
 * test whether word is non-empty and contains only ASCII decimal digits.
 *
 * @param word candidate word slice
 * @return true for pure decimal digit sequences
 */
[[nodiscard]] static bool is_all_digits(ByteSlice word) {
    for (u64 index = 0; index < word.len; index += 1U) {
        if (!lex_is_digit(word.ptr[index])) {
            return false;
        }
    }
    return word.len > 0;
}

/**
 * test whether the text after a word starts with an empty parameter list "()".
 *
 * @param scanner shell scanner state
 * @param after_word exclusive end offset of the candidate function name
 * @return true when optional blanks followed by "()" appear
 */
[[nodiscard]] static bool is_function_definition(const ShScanner* scanner, u32 after_word) {
    u32 cursor = lex_skip_blanks(scanner->line, after_word, scanner->count);
    if (cursor >= scanner->count || scanner->line.ptr[cursor] != '(') {
        return false;
    }
    cursor = lex_skip_blanks(scanner->line, cursor + 1U, scanner->count);
    return cursor < scanner->count && scanner->line.ptr[cursor] == ')';
}

/**
 * locate the '=' offset when a word slice begins with a variable assignment.
 *
 * @param line line byte slice
 * @param start inclusive start offset of the word
 * @param end exclusive end offset of the word
 * @return offset of '=', or zero when the word is not an assignment
 */
[[nodiscard]] static u32 assignment_eq(ByteSlice line, u32 start, u32 end) {
    if (!is_name_start(line.ptr[start])) {
        return 0;
    }
    u32 cursor = start + 1U;
    while (cursor < end && is_name_char(line.ptr[cursor])) {
        cursor += 1U;
    }
    if (cursor < end && line.ptr[cursor] == '+') {
        cursor += 1U;
    }
    if (cursor < end && line.ptr[cursor] == '=') {
        return cursor;
    }
    return 0;
}

/**
 * style a variable assignment prefix and record the start offset of its value.
 *
 * @param scanner mutable shell scanner state
 * @param start inclusive start offset of the variable name
 * @param eq_offset offset of '=' within the word
 * @return offset immediately after '='
 */
[[nodiscard]] static u32 lex_assignment(ShScanner* scanner, u32 start, u32 eq_offset) {
    u32 var_end = eq_offset;
    if (scanner->line.ptr[eq_offset - 1U] == '+') {
        var_end = eq_offset - 1U;
    }
    lex_out_push(scanner->out, start, var_end, TOKEN_VARIABLE);
    lex_out_push(scanner->out, var_end, eq_offset + 1U, TOKEN_OPERATOR);
    scanner->assign_end = eq_offset + 1U;
    return eq_offset + 1U;
}

/**
 * emit a shell keyword when word is valid in the current command or loop position.
 *
 * @param scanner mutable shell scanner state
 * @param start inclusive start offset of word
 * @param end exclusive end offset of word
 * @param word byte slice viewing the word
 * @return end when a keyword was matched, or zero otherwise
 */
[[nodiscard]] static u32 lex_keyword_or_builtin(
    ShScanner* scanner,
    u32 start,
    u32 end,
    ByteSlice word
) {
    if (scanner->in_wait == 2U && slice_eq(word, SLICE_LIT("in"))) {
        lex_out_push(scanner->out, start, end, TOKEN_KEYWORD);
        scanner->in_wait = 0;
        scanner->cmd_pos = false;
        return end;
    }
    if (scanner->cmd_pos && in_table(KEYWORDS, KEYWORD_COUNT, word)) {
        lex_out_push(scanner->out, start, end, TOKEN_KEYWORD);
        bool opens_name = slice_eq(word, SLICE_LIT("for")) || slice_eq(word, SLICE_LIT("select"))
                          || slice_eq(word, SLICE_LIT("case"));
        bool closes = slice_eq(word, SLICE_LIT("fi")) || slice_eq(word, SLICE_LIT("esac"))
                      || slice_eq(word, SLICE_LIT("done")) || slice_eq(word, SLICE_LIT("}"));
        if (opens_name) {
            scanner->in_wait = 1U;
        } else {
            scanner->in_wait = 0;
        }
        scanner->fn_name = slice_eq(word, SLICE_LIT("function"));
        scanner->cmd_pos = !(opens_name || closes || scanner->fn_name);
        return end;
    }
    return 0;
}

/**
 * test whether end points at a shell redirection operator '<' or '>'.
 *
 * @param line line byte slice
 * @param count content length excluding trailing CR
 * @param end offset immediately after a numeric word
 * @return true when end is in bounds and holds a redirection operator
 */
[[nodiscard]] static bool is_redir_byte(ByteSlice line, u32 count, u32 end) {
    if (end >= count) {
        return false;
    }
    return line.ptr[end] == '<' || line.ptr[end] == '>';
}

/**
 * lex one unquoted shell word beginning at offset.
 *
 * @param scanner mutable shell scanner state
 * @param offset inclusive start offset of the word
 * @return exclusive end offset of the consumed token
 */
[[nodiscard]] static u32 lex_word(ShScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u32 end = scan_word(line, scanner->count, offset);
    ByteSlice word = slice_sub(line, offset, end);
    bool value_of_assignment = offset == scanner->assign_end;
    const bool can_assign = scanner->cmd_pos || scanner->decl;
    if (!value_of_assignment && can_assign) {
        u32 eq_offset = assignment_eq(line, offset, end);
        if (eq_offset > 0) {
            return lex_assignment(scanner, offset, eq_offset);
        }
    }
    if (scanner->fn_name) {
        lex_out_push(scanner->out, offset, end, TOKEN_FUNCTION);
        scanner->fn_name = false;
        scanner->cmd_pos = true;
        return end;
    }
    if (value_of_assignment) {
        if (is_number_word(word)) {
            lex_out_push(scanner->out, offset, end, TOKEN_NUMBER);
        }
        return end;
    }
    if (is_all_digits(word) && is_redir_byte(line, scanner->count, end)) {
        lex_out_push(scanner->out, offset, end, TOKEN_OPERATOR);
        return end;
    }
    u32 keyword_end = lex_keyword_or_builtin(scanner, offset, end, word);
    if (keyword_end != 0) {
        return keyword_end;
    }
    if (scanner->cmd_pos && is_function_definition(scanner, end)) {
        lex_out_push(scanner->out, offset, end, TOKEN_FUNCTION);
        scanner->cmd_pos = false;
        return end;
    }
    if (scanner->cmd_pos && in_table(BUILTINS, BUILTIN_COUNT, word)) {
        lex_out_push(scanner->out, offset, end, TOKEN_FUNCTION);
        scanner->decl = in_table(DECLARATIONS, DECLARATION_COUNT, word);
        note_word(scanner);
        return end;
    }
    if (slice_eq(word, SLICE_LIT("]")) || slice_eq(word, SLICE_LIT("]]"))) {
        lex_out_push(scanner->out, offset, end, TOKEN_FUNCTION);
    } else if (is_number_word(word)) {
        lex_out_push(scanner->out, offset, end, TOKEN_NUMBER);
    }
    note_word(scanner);
    return end;
}

/**
 * lex one shell token in normal code mode at offset.
 *
 * @param scanner mutable shell scanner state
 * @param offset current byte offset strictly less than scanner->count
 * @return advanced byte offset strictly greater than offset
 */
[[nodiscard]] static u32 lex_code_token(ShScanner* scanner, u32 offset) {
    ByteSlice line = scanner->line;
    u8 byte = line.ptr[offset];
    bool after_assignment = offset == scanner->assign_end;
    u32 next = offset + 1U;
    if (lex_is_blank(byte)) {
        return next;
    }
    if (byte == '#' && at_word_start(line, offset)) {
        lex_out_push(scanner->out, offset, scanner->count, TOKEN_COMMENT);
        return scanner->count;
    }
    if (byte == '\'') {
        next = lex_squote(scanner, offset, offset + 1U);
    } else if (byte == '"') {
        next = lex_dquote(scanner, offset, offset + 1U);
    } else if (byte == '$') {
        next = lex_dollar(scanner, offset);
    } else if (byte == '`') {
        lex_out_push(scanner->out, offset, offset + 1U, TOKEN_OPERATOR);
        scanner->backtick = !scanner->backtick;
        if (scanner->backtick) {
            note_separator(scanner);
        } else {
            note_word(scanner);
        }
    } else if (is_meta(byte)) {
        next = lex_operator(scanner, offset);
    } else {
        next = lex_word(scanner, offset);
    }
    if (after_assignment && next > offset) {
        scanner->cmd_pos = true;
    }
    return next;
}

/**
 * lex one line inside an open heredoc body, closing when the terminator matches.
 *
 * @param scanner mutable shell scanner state
 */
static void lex_heredoc_line(ShScanner* scanner) {
    ByteSlice line = scanner->line;
    u32 count = scanner->count;
    u32 cursor = 0;
    if ((scanner->state.flags & SH_FLAG_STRIP_TABS) != 0) {
        while (cursor < count && line.ptr[cursor] == '\t') {
            cursor += 1U;
        }
    }
    ByteSlice term = slice_from_parts(scanner->state.term, scanner->state.term_len);
    if (slice_eq(slice_sub(line, cursor, count), term)) {
        lex_out_push(scanner->out, cursor, count, TOKEN_CONSTANT);
        scanner->state.mode = SH_MODE_CODE;
        return;
    }
    if (count == 0) {
        return;
    }
    if ((scanner->state.flags & SH_FLAG_RAW) != 0) {
        lex_out_push(scanner->out, 0, count, TOKEN_STRING);
        return;
    }
    u32 end = count;
    ScanSpan span = { .start = 0, .from = 0 };
    static_cast(void, lex_quoted_body(scanner, span, 0, &end));
}

/**
 * lex one line of shell script tracking quoted strings and single active heredoc bodies.
 *
 * @param table non-null state table for decoding incoming and interning outgoing states
 * @param incoming state handle at the start of the line
 * @param line byte slice without terminating LF
 * @param out non-null output receiving token spans and the outgoing line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM when interning fails
 */
[[nodiscard]] ExecStatus lex_shell_line(
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    ShScanner scanner = {
        .line = line,
        .count = lex_content_len(line),
        .out = out,
        .state = decode_state(table, incoming),
        .cmd_pos = true,
        .assign_end = SH_NONE,
    };
    if (scanner.state.mode == SH_MODE_HEREDOC) {
        lex_heredoc_line(&scanner);
    } else {
        u32 offset = 0;
        while (offset < scanner.count) {
            switch (scanner.state.mode) {
            case SH_MODE_CODE:
                offset = lex_code_token(&scanner, offset);
                break;
            case SH_MODE_SQUOTE:
                offset = lex_squote(&scanner, offset, offset);
                break;
            case SH_MODE_DQUOTE:
                offset = lex_dquote(&scanner, offset, offset);
                break;
            case SH_MODE_HEREDOC:
                offset = scanner.count;
                break;
            }
        }
        if (scanner.state.mode == SH_MODE_CODE && scanner.has_pending) {
            scanner.state = scanner.pending;
        }
    }
    return intern_state(table, &scanner.state, &out->state);
}

/**
 * extract the next whitespace-delimited word from text starting at *offset.
 *
 * @param text source byte slice
 * @param offset in-out byte offset advanced past the returned word
 * @return slice viewing the next word, or an empty slice at end of text
 */
[[nodiscard]] static ByteSlice word_at(ByteSlice text, u64* offset) {
    u64 cursor = *offset;
    while (cursor < text.len) {
        const u8 byte = text.ptr[cursor];
        if (byte != ' ' && byte != '\t') {
            break;
        }
        cursor += 1U;
    }
    u64 start = cursor;
    while (cursor < text.len) {
        const u8 byte = text.ptr[cursor];
        const bool is_space = byte == ' ' || byte == '\t';
        if (is_space || byte == '\r') {
            break;
        }
        cursor += 1U;
    }
    *offset = cursor;
    return slice_sub(text, start, cursor);
}

/**
 * return the basename portion of path after its final forward slash.
 *
 * @param path path byte slice
 * @return basename slice
 */
[[nodiscard]] static ByteSlice base_name(ByteSlice path) {
    u64 base = 0;
    for (u64 index = 0; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    return slice_drop(path, base);
}

/**
 * test whether name matches a known POSIX or common shell interpreter.
 *
 * @param name candidate interpreter basename slice
 * @return true when name belongs to the shell interpreter table
 */
[[nodiscard]] bool lex_shell_is_interpreter(ByteSlice name) {
    return in_table(INTERPRETERS, INTERPRETER_COUNT, name);
}

/**
 * extract the interpreter basename after any env wrapper from a shebang first line.
 *
 * @param first_line first line of file content without terminating LF
 * @return interpreter basename slice, or an empty slice when absent
 */
[[nodiscard]] ByteSlice lex_shell_interpreter(ByteSlice first_line) {
    if (first_line.len < 3U) {
        return slice_empty();
    }
    if (first_line.ptr[0] != '#' || first_line.ptr[1] != '!') {
        return slice_empty();
    }
    u64 offset = 2;
    ByteSlice program = base_name(word_at(first_line, &offset));
    if (!slice_eq(program, SLICE_LIT("env"))) {
        return program;
    }
    for (;;) {
        ByteSlice option = word_at(first_line, &offset);
        if (option.len == 0) {
            return slice_empty();
        }
        bool is_option = option.ptr[0] == '-';
        bool is_assignment = false;
        for (u64 index = 0; index < option.len; index += 1U) {
            if (option.ptr[index] == '=') {
                is_assignment = index > 0;
                break;
            }
        }
        if (!is_option && !is_assignment) {
            return base_name(option);
        }
    }
}
