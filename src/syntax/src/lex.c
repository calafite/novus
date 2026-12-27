/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#include "syntax/lex.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_c.h"
#include "lex_diff.h"
#include "lex_generic.h"
#include "lex_json.h"
#include "lex_markdown.h"
#include "lex_shell.h"
#include "lex_toml.h"

#include <assert.h>

typedef struct {
    const char* name;
    LexerKind kind;
} NameEntry;

static const NameEntry EXTENSIONS[] = {
    { "bash", LEXER_SHELL },
    { "c", LEXER_C },
    { "cc", LEXER_C },
    { "cpp", LEXER_C },
    { "cxx", LEXER_C },
    { "diff", LEXER_DIFF },
    { "h", LEXER_C },
    { "hh", LEXER_C },
    { "hpp", LEXER_C },
    { "hxx", LEXER_C },
    { "json", LEXER_JSON },
    { "jsonc", LEXER_JSON },
    { "ksh", LEXER_SHELL },
    { "markdown", LEXER_MARKDOWN },
    { "md", LEXER_MARKDOWN },
    { "patch", LEXER_DIFF },
    { "sh", LEXER_SHELL },
    { "toml", LEXER_TOML },
    { "zsh", LEXER_SHELL },
    { "cjs", LEXER_JAVASCRIPT },
    { "cts", LEXER_TYPESCRIPT },
    { "go", LEXER_GO },
    { "js", LEXER_JAVASCRIPT },
    { "jsx", LEXER_JAVASCRIPT },
    { "lua", LEXER_LUA },
    { "mak", LEXER_MAKEFILE },
    { "mjs", LEXER_JAVASCRIPT },
    { "mk", LEXER_MAKEFILE },
    { "mts", LEXER_TYPESCRIPT },
    { "py", LEXER_PYTHON },
    { "pyi", LEXER_PYTHON },
    { "pyw", LEXER_PYTHON },
    { "rs", LEXER_RUST },
    { "sql", LEXER_SQL },
    { "ts", LEXER_TYPESCRIPT },
    { "tsx", LEXER_TYPESCRIPT },
    { "yaml", LEXER_YAML },
    { "yml", LEXER_YAML },
};

constexpr u32 EXTENSION_COUNT = static_cast(u32, sizeof(EXTENSIONS) / sizeof(EXTENSIONS[0]));

static const NameEntry FILE_NAMES[] = {
    { ".bash_aliases", LEXER_SHELL },  { ".bash_login", LEXER_SHELL },
    { ".bash_logout", LEXER_SHELL },   { ".bash_profile", LEXER_SHELL },
    { ".bashrc", LEXER_SHELL },        { ".envrc", LEXER_SHELL },
    { ".kshrc", LEXER_SHELL },         { ".profile", LEXER_SHELL },
    { ".zlogin", LEXER_SHELL },        { ".zprofile", LEXER_SHELL },
    { ".zshenv", LEXER_SHELL },        { ".zshrc", LEXER_SHELL },
    { "APKBUILD", LEXER_SHELL },       { "PKGBUILD", LEXER_SHELL },
    { "GNUmakefile", LEXER_MAKEFILE }, { "Makefile", LEXER_MAKEFILE },
    { "SConscript", LEXER_PYTHON },    { "SConstruct", LEXER_PYTHON },
    { "makefile", LEXER_MAKEFILE },
};

constexpr u32 FILE_NAME_COUNT = static_cast(u32, sizeof(FILE_NAMES) / sizeof(FILE_NAMES[0]));

static const NameEntry ALIASES[] = {
    { "bash", LEXER_SHELL },    { "c++", LEXER_C },         { "cpp", LEXER_C },
    { "jsonc", LEXER_JSON },    { "ksh", LEXER_SHELL },     { "md", LEXER_MARKDOWN },
    { "patch", LEXER_DIFF },    { "sh", LEXER_SHELL },      { "zsh", LEXER_SHELL },
    { "js", LEXER_JAVASCRIPT }, { "make", LEXER_MAKEFILE }, { "py", LEXER_PYTHON },
    { "rs", LEXER_RUST },       { "ts", LEXER_TYPESCRIPT }, { "yml", LEXER_YAML },
};

constexpr u32 ALIAS_COUNT = static_cast(u32, sizeof(ALIASES) / sizeof(ALIASES[0]));

static const LexerKind SELECTABLE[] = {
    LEXER_PLAIN, LEXER_C,      LEXER_SHELL,    LEXER_MARKDOWN, LEXER_DIFF,       LEXER_JSON,
    LEXER_TOML,  LEXER_PYTHON, LEXER_RUST,     LEXER_GO,       LEXER_JAVASCRIPT, LEXER_TYPESCRIPT,
    LEXER_YAML,  LEXER_LUA,    LEXER_MAKEFILE, LEXER_SQL,
};

constexpr u32 SELECTABLE_COUNT = static_cast(u32, sizeof(SELECTABLE) / sizeof(SELECTABLE[0]));

/**
 * append a token span, merging with the previous span when adjacent and identical in kind.
 *
 * @param out non-null lex output buffer
 * @param start inclusive line-relative byte offset
 * @param end exclusive line-relative byte offset strictly greater than start
 * @param kind token classification for the span
 */
void lex_out_push(LexOut* out, u32 start, u32 end, TokenKind kind) {
    assert(out != nullptr);
    assert(start < end);
    if (out->count > 0) {
        TokenSpan* last = &out->spans[out->count - 1U];
        if (last->end == start && last->kind == kind) {
            last->end = end;
            return;
        }
    }
    if (out->count >= out->cap) {
        return;
    }
    out->spans[out->count] = (TokenSpan){ .start = start, .end = end, .kind = kind };
    out->count += 1U;
}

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
) {
    assert(table != nullptr);
    assert(out != nullptr);
    assert(line.len <= LEX_LINE_MAX);
    out->count = 0;
    out->state = LINE_STATE_DEFAULT;
    switch (kind) {
    case LEXER_PLAIN:
        return STATUS_OK;
    case LEXER_C:
        return lex_c_line(table, incoming, line, out);
    case LEXER_SHELL:
        return lex_shell_line(table, incoming, line, out);
    case LEXER_MARKDOWN:
        return lex_markdown_line(table, incoming, line, out);
    case LEXER_DIFF:
        return lex_diff_line(table, incoming, line, out);
    case LEXER_JSON:
        return lex_json_line(table, incoming, line, out);
    case LEXER_TOML:
        return lex_toml_line(table, incoming, line, out);
    case LEXER_PYTHON:
    case LEXER_RUST:
    case LEXER_GO:
    case LEXER_JAVASCRIPT:
    case LEXER_TYPESCRIPT:
    case LEXER_YAML:
    case LEXER_LUA:
    case LEXER_MAKEFILE:
    case LEXER_SQL:
        return lex_generic_line(kind, table, incoming, line, out);
    }
    return STATUS_OK;
}

/**
 * match a file basename against exact known names and then its final extension.
 *
 * @param name basename slice without directory separators
 * @return matched lexer kind, or LEXER_PLAIN when unrecognized
 */
[[nodiscard]] static LexerKind detect_by_name(ByteSlice name) {
    for (u32 index = 0; index < FILE_NAME_COUNT; index += 1U) {
        if (slice_eq(name, slice_from_cstr(FILE_NAMES[index].name))) {
            return FILE_NAMES[index].kind;
        }
    }
    u64 dot = name.len;
    for (u64 index = 0; index < name.len; index += 1U) {
        if (name.ptr[index] == '.') {
            dot = index;
        }
    }
    if (dot == name.len || dot == 0) {
        return LEXER_PLAIN;
    }
    ByteSlice extension = slice_drop(name, dot + 1U);
    for (u32 index = 0; index < EXTENSION_COUNT; index += 1U) {
        if (slice_eq(extension, slice_from_cstr(EXTENSIONS[index].name))) {
            return EXTENSIONS[index].kind;
        }
    }
    return LEXER_PLAIN;
}

/**
 * select a lexer from the file name and fallback interpreter shebang on the first line.
 *
 * @param path file path or basename slice
 * @param first_line first line of file content without terminating LF
 * @return detected lexer kind, or LEXER_PLAIN when unknown
 */
[[nodiscard]] LexerKind lexer_detect(ByteSlice path, ByteSlice first_line) {
    u64 base = 0;
    for (u64 index = 0; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    LexerKind kind = detect_by_name(slice_drop(path, base));
    if (kind != LEXER_PLAIN) {
        return kind;
    }
    ByteSlice interpreter = lex_shell_interpreter(first_line);
    if (lex_shell_is_interpreter(interpreter)) {
        return LEXER_SHELL;
    }
    return lex_generic_from_interpreter(interpreter);
}

/**
 * return the canonical lowercase name of kind.
 *
 * @param kind lexer kind to format
 * @return slice viewing the static name literal
 */
[[nodiscard]] ByteSlice lexer_name(LexerKind kind) {
    switch (kind) {
    case LEXER_PLAIN:
        return SLICE_LIT("plain");
    case LEXER_C:
        return SLICE_LIT("c");
    case LEXER_SHELL:
        return SLICE_LIT("shell");
    case LEXER_MARKDOWN:
        return SLICE_LIT("markdown");
    case LEXER_DIFF:
        return SLICE_LIT("diff");
    case LEXER_JSON:
        return SLICE_LIT("json");
    case LEXER_TOML:
        return SLICE_LIT("toml");
    case LEXER_PYTHON:
        return SLICE_LIT("python");
    case LEXER_RUST:
        return SLICE_LIT("rust");
    case LEXER_GO:
        return SLICE_LIT("go");
    case LEXER_JAVASCRIPT:
        return SLICE_LIT("javascript");
    case LEXER_TYPESCRIPT:
        return SLICE_LIT("typescript");
    case LEXER_YAML:
        return SLICE_LIT("yaml");
    case LEXER_LUA:
        return SLICE_LIT("lua");
    case LEXER_MAKEFILE:
        return SLICE_LIT("makefile");
    case LEXER_SQL:
        return SLICE_LIT("sql");
    }
    return SLICE_LIT("plain");
}

/**
 * return the number of user-selectable lexers in menu order.
 *
 * @return count of selectable lexers
 */
[[nodiscard]] u32 lexer_selectable_count(void) {
    return SELECTABLE_COUNT;
}

/**
 * return the user-selectable lexer at index.
 *
 * @param index zero-based index less than lexer_selectable_count()
 * @return lexer kind at the requested menu slot
 */
[[nodiscard]] LexerKind lexer_selectable(u32 index) {
    assert(index < SELECTABLE_COUNT);
    return SELECTABLE[index];
}

/**
 * resolve a lexer name or alias to its LexerKind.
 *
 * @param name candidate lexer name slice
 * @param out non-null output receiving the resolved kind on match
 * @return true when name matched a known lexer or alias
 */
[[nodiscard]] bool lexer_from_name(ByteSlice name, LexerKind* out) {
    assert(out != nullptr);
    for (u32 index = 0; index < ALIAS_COUNT; index += 1U) {
        if (slice_eq(name, slice_from_cstr(ALIASES[index].name))) {
            *out = ALIASES[index].kind;
            return true;
        }
    }
    for (u32 index = 0; index < SELECTABLE_COUNT; index += 1U) {
        if (slice_eq(name, lexer_name(SELECTABLE[index]))) {
            *out = SELECTABLE[index];
            return true;
        }
    }
    return false;
}
