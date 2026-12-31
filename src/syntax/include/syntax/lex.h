/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-30
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct StateTable StateTable;

/**
 * opaque handle into a StateTable where handle zero represents the empty initial record.
 */
typedef struct {
    u32 raw;
} LineState;

constexpr LineState LINE_STATE_DEFAULT = { .raw = 0 };

/**
 * compare two line state handles for equality.
 *
 * @param first first line state handle
 * @param second second line state handle
 * @return true when both handles refer to the same interned state
 */
[[nodiscard]] static inline bool line_state_eq(LineState first, LineState second) {
    return first.raw == second.raw;
}

constexpr u32 LEX_LINE_MAX = 16384;
constexpr u32 LEX_SPANS_MAX = 4096;

typedef enum : u8 {
    LEXER_PLAIN = 0,
    LEXER_C,
    LEXER_SHELL,
    LEXER_MARKDOWN,
    LEXER_DIFF,
    LEXER_JSON,
    LEXER_TOML,
    LEXER_PYTHON,
    LEXER_RUST,
    LEXER_GO,
    LEXER_JAVASCRIPT,
    LEXER_TYPESCRIPT,
    LEXER_YAML,
    LEXER_LUA,
    LEXER_MAKEFILE,
    LEXER_SQL,
    LEXER_ODIN,
    LEXER_CMAKE,
    LEXER_GLEAM,
    LEXER_JULIA,
    LEXER_PASCAL,
    LEXER_AGDA,
    LEXER_ADA,
    LEXER_FORTRAN,
    LEXER_SCHEME,
    LEXER_ZIG,
} LexerKind;

constexpr u8 LEXER_KIND_LAST = LEXER_ZIG;

typedef enum : u8 {
    TOKEN_PLAIN = 0,
    TOKEN_KEYWORD,
    TOKEN_TYPE,
    TOKEN_FUNCTION,
    TOKEN_STRING,
    TOKEN_NUMBER,
    TOKEN_COMMENT,
    TOKEN_OPERATOR,
    TOKEN_CONSTANT,
    TOKEN_VARIABLE,
    TOKEN_PROPERTY,
    TOKEN_HEADING,
    TOKEN_EMPHASIS,
    TOKEN_STRONG,
    TOKEN_LINK,
    TOKEN_CODE,
    TOKEN_DIFF_ADD,
    TOKEN_DIFF_DEL,
    TOKEN_DIFF_HUNK,
    TOKEN_DIFF_HEADER,
} TokenKind;

typedef struct {
    u32 start;
    u32 end;
    TokenKind kind;
} TokenSpan;

typedef struct {
    TokenSpan* spans;
    u32 cap;
    u32 count;
    LineState state;
} LexOut;

/**
 * allocate an empty opaque state table backed by allocator.
 *
 * @param allocator valid allocator owning the handle and backing storage
 * @param out_table non-null output receiving the created state table handle
 * @return execution status; STATUS_OK on success, or an allocation or argument error
 */
[[nodiscard]] ExecStatus syntax_state_table_create(Allocator allocator, StateTable** out_table);

/**
 * release a state table and all backing buffers.
 *
 * safely ignores a null pointer.
 *
 * @param table state table handle to destroy, or null for a no-op
 */
void syntax_state_table_destroy(StateTable* table);

/**
 * discard all interned line states while retaining backing storage capacity.
 *
 * @param table state table handle to reset, or null for a no-op
 */
void syntax_state_table_reset(StateTable* table);

/**
 * lex one line without its terminating LF, emitting spans and the outgoing line state.
 *
 * @param kind lexer language selector
 * @param table non-null state table used to decode incoming and intern outgoing states
 * @param incoming state at the start of the line
 * @param line byte slice bounded by LEX_LINE_MAX
 * @param out non-null output receiving spans and the resulting line state
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM if state interning cannot
 * allocate
 */
[[nodiscard]] ExecStatus lex_line(
    LexerKind kind,
    StateTable* table,
    LineState incoming,
    ByteSlice line,
    LexOut* out
);

/**
 * append a token span, merging with the previous span when adjacent and identical in kind.
 *
 * @param out non-null lex output buffer
 * @param start inclusive line-relative byte offset
 * @param end exclusive line-relative byte offset strictly greater than start
 * @param kind token classification for the span
 */
void lex_out_push(LexOut* out, u32 start, u32 end, TokenKind kind);

/**
 * select a lexer from the file name and fallback interpreter shebang on the first line.
 *
 * @param path file path or basename slice
 * @param first_line first line of file content without terminating LF
 * @return detected lexer kind, or LEXER_PLAIN when unknown
 */
[[nodiscard]] LexerKind lexer_detect(ByteSlice path, ByteSlice first_line);

/**
 * return the number of user-selectable lexers in menu order.
 *
 * @return count of selectable lexers
 */
[[nodiscard]] u32 lexer_selectable_count(void);

/**
 * return the user-selectable lexer at index.
 *
 * @param index zero-based index less than lexer_selectable_count()
 * @return lexer kind at the requested menu slot
 */
[[nodiscard]] LexerKind lexer_selectable(u32 index);

/**
 * resolve a lexer name or alias to its LexerKind.
 *
 * @param name candidate lexer name slice
 * @param out non-null output receiving the resolved kind on match
 * @return true when name matched a known lexer or alias
 */
[[nodiscard]] bool lexer_from_name(ByteSlice name, LexerKind* out);

/**
 * return the canonical lowercase name of kind.
 *
 * @param kind lexer kind to format
 * @return slice viewing the static name literal
 */
[[nodiscard]] ByteSlice lexer_name(LexerKind kind);
