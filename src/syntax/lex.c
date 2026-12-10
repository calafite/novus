/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-10
 */
#include "syntax/lex.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex_c.h"
#include "syntax/lex_diff.h"
#include "syntax/lex_generic.h"
#include "syntax/lex_json.h"
#include "syntax/lex_markdown.h"
#include "syntax/lex_shell.h"
#include "syntax/lex_toml.h"
#include "syntax/state_table.h"

#include <assert.h>
#include <stdint.h>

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

constexpr uint32_t EXTENSION_COUNT = (uint32_t)(sizeof(EXTENSIONS) / sizeof(EXTENSIONS[0]));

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

constexpr uint32_t FILE_NAME_COUNT = (uint32_t)(sizeof(FILE_NAMES) / sizeof(FILE_NAMES[0]));

static const NameEntry ALIASES[] = {
    { "bash", LEXER_SHELL },    { "c++", LEXER_C },         { "cpp", LEXER_C },
    { "jsonc", LEXER_JSON },    { "ksh", LEXER_SHELL },     { "md", LEXER_MARKDOWN },
    { "patch", LEXER_DIFF },    { "sh", LEXER_SHELL },      { "zsh", LEXER_SHELL },
    { "js", LEXER_JAVASCRIPT }, { "make", LEXER_MAKEFILE }, { "py", LEXER_PYTHON },
    { "rs", LEXER_RUST },       { "ts", LEXER_TYPESCRIPT }, { "yml", LEXER_YAML },
};

constexpr uint32_t ALIAS_COUNT = (uint32_t)(sizeof(ALIASES) / sizeof(ALIASES[0]));

static const LexerKind SELECTABLE[] = {
    LEXER_PLAIN, LEXER_C,      LEXER_SHELL,    LEXER_MARKDOWN, LEXER_DIFF,       LEXER_JSON,
    LEXER_TOML,  LEXER_PYTHON, LEXER_RUST,     LEXER_GO,       LEXER_JAVASCRIPT, LEXER_TYPESCRIPT,
    LEXER_YAML,  LEXER_LUA,    LEXER_MAKEFILE, LEXER_SQL,
};

constexpr uint32_t SELECTABLE_COUNT = (uint32_t)(sizeof(SELECTABLE) / sizeof(SELECTABLE[0]));

void lex_out_push(LexOut* out, uint32_t start, uint32_t end, TokenKind kind) {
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

[[nodiscard]] ExecStatus lex_line(
    LexerKind kind,
    StateTable* table,
    LineState in,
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
        return lex_c_line(table, in, line, out);
    case LEXER_SHELL:
        return lex_shell_line(table, in, line, out);
    case LEXER_MARKDOWN:
        return lex_markdown_line(table, in, line, out);
    case LEXER_DIFF:
        return lex_diff_line(table, in, line, out);
    case LEXER_JSON:
        return lex_json_line(table, in, line, out);
    case LEXER_TOML:
        return lex_toml_line(table, in, line, out);
    case LEXER_PYTHON:
    case LEXER_RUST:
    case LEXER_GO:
    case LEXER_JAVASCRIPT:
    case LEXER_TYPESCRIPT:
    case LEXER_YAML:
    case LEXER_LUA:
    case LEXER_MAKEFILE:
    case LEXER_SQL:
        return lex_generic_line(kind, table, in, line, out);
    }
    return STATUS_OK;
}

static LexerKind detect_by_name(ByteSlice name) {
    for (uint32_t i = 0; i < FILE_NAME_COUNT; i += 1U) {
        if (slice_eq(name, slice_from_cstr(FILE_NAMES[i].name))) {
            return FILE_NAMES[i].kind;
        }
    }
    uint64_t dot = name.len;
    for (uint64_t i = 0; i < name.len; i += 1U) {
        if (name.ptr[i] == '.') {
            dot = i;
        }
    }
    if (dot == name.len || dot == 0) {
        return LEXER_PLAIN;
    }
    ByteSlice ext = slice_drop(name, dot + 1U);
    for (uint32_t i = 0; i < EXTENSION_COUNT; i += 1U) {
        if (slice_eq(ext, slice_from_cstr(EXTENSIONS[i].name))) {
            return EXTENSIONS[i].kind;
        }
    }
    return LEXER_PLAIN;
}

LexerKind lexer_detect(ByteSlice path, ByteSlice first_line) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    LexerKind kind = detect_by_name(slice_drop(path, base));
    if (kind != LEXER_PLAIN) {
        return kind;
    }
    if (lex_shell_is_interpreter(lex_shell_interpreter(first_line))) {
        return LEXER_SHELL;
    }
    return lex_generic_from_interpreter(lex_shell_interpreter(first_line));
}

ByteSlice lexer_name(LexerKind kind) {
    switch (kind) {
    case LEXER_PLAIN:
        return slice_from_cstr("plain");
    case LEXER_C:
        return slice_from_cstr("c");
    case LEXER_SHELL:
        return slice_from_cstr("shell");
    case LEXER_MARKDOWN:
        return slice_from_cstr("markdown");
    case LEXER_DIFF:
        return slice_from_cstr("diff");
    case LEXER_JSON:
        return slice_from_cstr("json");
    case LEXER_TOML:
        return slice_from_cstr("toml");
    case LEXER_PYTHON:
        return slice_from_cstr("python");
    case LEXER_RUST:
        return slice_from_cstr("rust");
    case LEXER_GO:
        return slice_from_cstr("go");
    case LEXER_JAVASCRIPT:
        return slice_from_cstr("javascript");
    case LEXER_TYPESCRIPT:
        return slice_from_cstr("typescript");
    case LEXER_YAML:
        return slice_from_cstr("yaml");
    case LEXER_LUA:
        return slice_from_cstr("lua");
    case LEXER_MAKEFILE:
        return slice_from_cstr("makefile");
    case LEXER_SQL:
        return slice_from_cstr("sql");
    }
    return slice_from_cstr("plain");
}

uint32_t lexer_selectable_count(void) {
    return SELECTABLE_COUNT;
}

LexerKind lexer_selectable(uint32_t index) {
    assert(index < SELECTABLE_COUNT);
    return SELECTABLE[index];
}

bool lexer_from_name(ByteSlice name, LexerKind* out) {
    assert(out != nullptr);
    for (uint32_t i = 0; i < ALIAS_COUNT; i += 1U) {
        if (slice_eq(name, slice_from_cstr(ALIASES[i].name))) {
            *out = ALIASES[i].kind;
            return true;
        }
    }
    for (uint32_t i = 0; i < SELECTABLE_COUNT; i += 1U) {
        if (slice_eq(name, lexer_name(SELECTABLE[i]))) {
            *out = SELECTABLE[i];
            return true;
        }
    }
    return false;
}
