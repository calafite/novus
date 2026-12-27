/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
 */
#include "lex_generic_spec.h"

#include "syntax/lex.h"

/* shared line comment openers. */
static const char* const HASH_COMMENT[] = { "#", nullptr };
static const char* const SLASH_COMMENT[] = { "//", nullptr };
static const char* const DASH_COMMENT[] = { "--", nullptr };

/* python */

static const char* const PY_KEYWORDS[] = {
    "and",    "as",   "assert", "async",  "await",    "break", "class", "continue", "def",
    "del",    "elif", "else",   "except", "finally",  "for",   "from",  "global",   "if",
    "import", "in",   "is",     "lambda", "nonlocal", "not",   "or",    "pass",     "raise",
    "return", "try",  "while",  "with",   "yield",    nullptr,
};
static const char* const PY_CONSTANTS[] = {
    "True", "False", "None", "Ellipsis", "NotImplemented", "__debug__", nullptr,
};
static const char* const PY_TYPES[] = {
    "int",   "float",     "str",    "bool",    "bytes",     "list", "dict",  "set",
    "tuple", "frozenset", "object", "complex", "bytearray", "type", nullptr,
};
static const char* const PY_BUILTINS[] = {
    "abs",     "all",        "any",        "bin",          "callable",  "chr",      "classmethod",
    "compile", "delattr",    "dir",        "divmod",       "enumerate", "eval",     "exec",
    "filter",  "format",     "getattr",    "globals",      "hasattr",   "hash",     "hex",
    "id",      "input",      "isinstance", "issubclass",   "iter",      "len",      "locals",
    "map",     "max",        "min",        "next",         "oct",       "open",     "ord",
    "pow",     "print",      "property",   "range",        "repr",      "reversed", "round",
    "setattr", "slice",      "sorted",     "staticmethod", "sum",       "super",    "vars",
    "zip",     "__import__", nullptr,
};
static const char* const PY_PREFIXES[] = {
    "r", "u", "b", "f", "br", "rb", "fr", "rf", nullptr,
};
static const QuoteRule PY_QUOTES[] = {
    { .quote = '"' },
    { .quote = '\'' },
    { .quote = 0 },
};

static const LangSpec SPEC_PYTHON = {
    .groups = {
        { PY_KEYWORDS, TOKEN_KEYWORD },
        { PY_CONSTANTS, TOKEN_CONSTANT },
        { PY_TYPES, TOKEN_TYPE },
        { PY_BUILTINS, TOKEN_FUNCTION },
    },
    .line_comments = HASH_COMMENT,
    .quotes = PY_QUOTES,
    .triples = "\"'",
    .prefixes = PY_PREFIXES,
    .decorator = '@',
    .decorator_line_start = true,
    .calls = true,
    .case_classes = true,
    .numbers = true,
};

/* rust */

static const char* const RS_KEYWORDS[] = {
    "as",     "async", "await",  "break",  "const",  "continue",    "crate", "dyn",
    "else",   "enum",  "extern", "fn",     "for",    "if",          "impl",  "in",
    "let",    "loop",  "match",  "mod",    "move",   "mut",         "pub",   "ref",
    "return", "self",  "Self",   "static", "struct", "super",       "trait", "type",
    "unsafe", "use",   "where",  "while",  "union",  "macro_rules", nullptr,
};
static const char* const RS_CONSTANTS[] = {
    "true", "false", "None", "Some", "Ok", "Err", nullptr,
};
static const char* const RS_TYPES[] = {
    "i8",  "i16",  "i32",   "i64", "i128", "isize", "u8",   "u16", "u32",
    "u64", "u128", "usize", "f32", "f64",  "bool",  "char", "str", nullptr,
};
static const char* const RS_PREFIXES[] = { "b", nullptr };
static const QuoteRule RS_QUOTES[] = {
    { .quote = '"', .multiline = true },
    { .quote = 0 },
};

static const LangSpec SPEC_RUST = {
    .groups = {
        { RS_KEYWORDS, TOKEN_KEYWORD },
        { RS_CONSTANTS, TOKEN_CONSTANT },
        { RS_TYPES, TOKEN_TYPE },
    },
    .line_comments = SLASH_COMMENT,
    .block_open = "/*",
    .block_close = "*/",
    .quotes = RS_QUOTES,
    .prefixes = RS_PREFIXES,
    .char_quote = '\'',
    .nest_blocks = true,
    .hash_raw = true,
    .attributes = true,
    .bang_calls = true,
    .calls = true,
    .case_classes = true,
    .numbers = true,
};

/* go */

static const char* const GO_KEYWORDS[] = {
    "break",  "case",        "chan", "const",   "continue", "default", "defer",
    "else",   "fallthrough", "for",  "func",    "go",       "goto",    "if",
    "import", "interface",   "map",  "package", "range",    "return",  "select",
    "struct", "switch",      "type", "var",     nullptr,
};
static const char* const GO_CONSTANTS[] = { "true", "false", "nil", "iota", nullptr };
static const char* const GO_TYPES[] = {
    "any",     "bool",  "byte",   "comparable", "complex64", "complex128", "error", "float32",
    "float64", "int",   "int8",   "int16",      "int32",     "int64",      "rune",  "string",
    "uint",    "uint8", "uint16", "uint32",     "uint64",    "uintptr",    nullptr,
};
static const char* const GO_BUILTINS[] = {
    "append", "cap", "clear", "close", "complex", "copy",    "delete", "imag",    "len",   "make",
    "max",    "min", "new",   "panic", "print",   "println", "real",   "recover", nullptr,
};
static const QuoteRule GO_QUOTES[] = {
    { .quote = '"' },
    { .quote = '`', .multiline = true, .raw = true },
    { .quote = 0 },
};

static const LangSpec SPEC_GO = {
    .groups = {
        { GO_KEYWORDS, TOKEN_KEYWORD },
        { GO_CONSTANTS, TOKEN_CONSTANT },
        { GO_TYPES, TOKEN_TYPE },
        { GO_BUILTINS, TOKEN_FUNCTION },
    },
    .line_comments = SLASH_COMMENT,
    .block_open = "/*",
    .block_close = "*/",
    .quotes = GO_QUOTES,
    .char_quote = '\'',
    .calls = true,
    .numbers = true,
};

/* javascript and typescript */

static const char* const JS_KEYWORDS[] = {
    "async",    "await",    "break",  "case",   "catch",  "class",      "const",   "continue",
    "debugger", "default",  "delete", "do",     "else",   "export",     "extends", "finally",
    "for",      "function", "if",     "import", "in",     "instanceof", "let",     "new",
    "of",       "return",   "static", "super",  "switch", "this",       "throw",   "try",
    "typeof",   "var",      "void",   "while",  "with",   "yield",      nullptr,
};
static const char* const JS_CONSTANTS[] = {
    "true", "false", "null", "undefined", "NaN", "Infinity", nullptr,
};
static const char* const JS_GLOBALS[] = {
    "arguments", "console", "document", "exports", "globalThis",
    "module",    "process", "require",  "window",  nullptr,
};
static const char* const JS_BUILTINS[] = {
    "clearInterval", "clearTimeout", "fetch",       "isFinite",   "isNaN",
    "parseFloat",    "parseInt",     "setInterval", "setTimeout", nullptr,
};
static const char* const TS_KEYWORDS[] = {
    "abstract",  "as",       "asserts",   "declare",   "enum",     "implements", "infer",
    "interface", "is",       "keyof",     "namespace", "override", "private",    "protected",
    "public",    "readonly", "satisfies", "type",      "unique",   nullptr,
};
static const char* const TS_TYPES[] = {
    "any", "bigint", "boolean", "never", "number", "object", "string", "symbol", "unknown", nullptr,
};
static const QuoteRule JS_QUOTES[] = {
    { .quote = '"' },
    { .quote = '\'' },
    { .quote = '`', .multiline = true },
    { .quote = 0 },
};

static const LangSpec SPEC_JAVASCRIPT = {
    .groups = {
        { JS_KEYWORDS, TOKEN_KEYWORD },
        { JS_CONSTANTS, TOKEN_CONSTANT },
        { JS_GLOBALS, TOKEN_VARIABLE },
        { JS_BUILTINS, TOKEN_FUNCTION },
    },
    .line_comments = SLASH_COMMENT,
    .block_open = "/*",
    .block_close = "*/",
    .quotes = JS_QUOTES,
    .decorator = '@',
    .calls = true,
    .case_classes = true,
    .numbers = true,
    .ident_dollar = true,
};

static const LangSpec SPEC_TYPESCRIPT = {
    .groups = {
        { JS_KEYWORDS, TOKEN_KEYWORD },
        { TS_KEYWORDS, TOKEN_KEYWORD },
        { JS_CONSTANTS, TOKEN_CONSTANT },
        { TS_TYPES, TOKEN_TYPE },
        { JS_GLOBALS, TOKEN_VARIABLE },
        { JS_BUILTINS, TOKEN_FUNCTION },
    },
    .line_comments = SLASH_COMMENT,
    .block_open = "/*",
    .block_close = "*/",
    .quotes = JS_QUOTES,
    .decorator = '@',
    .calls = true,
    .case_classes = true,
    .numbers = true,
    .ident_dollar = true,
};

/* yaml */

static const char* const YAML_CONSTANTS[] = {
    "true", "True", "TRUE", "false", "False", "FALSE", "null", "Null", "NULL", nullptr,
};
static const QuoteRule YAML_QUOTES[] = {
    { .quote = '"', .multiline = true },
    { .quote = '\'', .multiline = true, .raw = true },
    { .quote = 0 },
};

static const LangSpec SPEC_YAML = {
    .groups = {
        { YAML_CONSTANTS, TOKEN_CONSTANT },
    },
    .line_comments = HASH_COMMENT,
    .quotes = YAML_QUOTES,
    .style = LANG_STYLE_YAML,
    .numbers = true,
    .ident_dash = true,
    .comment_after_blank = true,
    .quotes_at_value = true,
};

/* lua */

static const char* const LUA_KEYWORDS[] = {
    "and", "break", "do",  "else", "elseif", "end",    "for",  "function", "goto",  "if",
    "in",  "local", "not", "or",   "repeat", "return", "then", "until",    "while", nullptr,
};
static const char* const LUA_CONSTANTS[] = { "true", "false", "nil", nullptr };
static const char* const LUA_TYPES[] = {
    "coroutine", "debug", "io", "math", "os", "package", "string", "table", "utf8", nullptr,
};
static const char* const LUA_BUILTINS[] = {
    "assert",       "collectgarbage", "dofile",   "error",  "getmetatable", "ipairs",
    "load",         "loadfile",       "next",     "pairs",  "pcall",        "print",
    "rawequal",     "rawget",         "rawlen",   "rawset", "require",      "select",
    "setmetatable", "tonumber",       "tostring", "type",   "xpcall",       nullptr,
};
static const QuoteRule LUA_QUOTES[] = {
    { .quote = '"' },
    { .quote = '\'' },
    { .quote = 0 },
};

static const LangSpec SPEC_LUA = {
    .groups = {
        { LUA_KEYWORDS, TOKEN_KEYWORD },
        { LUA_CONSTANTS, TOKEN_CONSTANT },
        { LUA_TYPES, TOKEN_TYPE },
        { LUA_BUILTINS, TOKEN_FUNCTION },
    },
    .line_comments = DASH_COMMENT,
    .quotes = LUA_QUOTES,
    .long_brackets = true,
    .calls = true,
    .numbers = true,
};

/* makefile */

static const char* const MAKE_DIRECTIVES[] = {
    "define",   "else",     "endef",    "endif",   "export",   "ifdef",
    "ifeq",     "ifndef",   "ifneq",    "include", "override", "private",
    "sinclude", "undefine", "unexport", "vpath",   nullptr,
};

static const LangSpec SPEC_MAKEFILE = {
    .groups = {
        { MAKE_DIRECTIVES, TOKEN_KEYWORD },
    },
    .line_comments = HASH_COMMENT,
    .style = LANG_STYLE_MAKE,
    .first_word_only = true,
};

/* sql */

static const char* const SQL_KEYWORDS[] = {
    "add",       "all",        "alter",    "analyze",   "and",       "as",          "asc",
    "begin",     "between",    "by",       "cascade",   "case",      "check",       "column",
    "commit",    "constraint", "create",   "cross",     "database",  "declare",     "default",
    "delete",    "desc",       "distinct", "drop",      "each",      "else",        "end",
    "execute",   "exists",     "explain",  "for",       "foreign",   "from",        "full",
    "function",  "grant",      "group",    "having",    "if",        "in",          "index",
    "inner",     "insert",     "into",     "is",        "join",      "key",         "left",
    "like",      "limit",      "natural",  "not",       "offset",    "on",          "or",
    "order",     "outer",      "primary",  "procedure", "recursive", "references",  "rename",
    "returning", "returns",    "revoke",   "right",     "rollback",  "row",         "schema",
    "select",    "set",        "table",    "then",      "to",        "transaction", "trigger",
    "truncate",  "union",      "unique",   "update",    "using",     "values",      "view",
    "when",      "where",      "with",     nullptr,
};
static const char* const SQL_CONSTANTS[] = { "null", "true", "false", nullptr };
static const char* const SQL_TYPES[] = {
    "bigint", "blob",  "bool",      "boolean", "bytea", "char",    "date",  "datetime", "decimal",
    "double", "float", "int",       "integer", "json",  "numeric", "real",  "serial",   "smallint",
    "text",   "time",  "timestamp", "tinyint", "uuid",  "varchar", nullptr,
};
static const char* const SQL_BUILTINS[] = {
    "abs", "avg",    "cast",  "coalesce", "concat",    "count", "length", "lower", "max",   "min",
    "now", "nullif", "round", "substr",   "substring", "sum",   "trim",   "upper", nullptr,
};
static const QuoteRule SQL_QUOTES[] = {
    { .quote = '\'', .multiline = true, .raw = true },
    { .quote = '"', .raw = true },
    { .quote = '`', .raw = true },
    { .quote = 0 },
};

static const LangSpec SPEC_SQL = {
    .groups = {
        { SQL_KEYWORDS, TOKEN_KEYWORD },
        { SQL_CONSTANTS, TOKEN_CONSTANT },
        { SQL_TYPES, TOKEN_TYPE },
        { SQL_BUILTINS, TOKEN_FUNCTION },
    },
    .line_comments = DASH_COMMENT,
    .block_open = "/*",
    .block_close = "*/",
    .quotes = SQL_QUOTES,
    .fold_case = true,
    .calls = true,
    .numbers = true,
};

/**
 * return the language specification table for a generic lexer kind.
 *
 * @param kind lexer language selector
 * @return pointer to the static specification, or nullptr when kind has a dedicated lexer or none
 */
[[nodiscard]] const LangSpec* lex_generic_spec(LexerKind kind) {
    switch (kind) {
    case LEXER_PYTHON:
        return &SPEC_PYTHON;
    case LEXER_RUST:
        return &SPEC_RUST;
    case LEXER_GO:
        return &SPEC_GO;
    case LEXER_JAVASCRIPT:
        return &SPEC_JAVASCRIPT;
    case LEXER_TYPESCRIPT:
        return &SPEC_TYPESCRIPT;
    case LEXER_YAML:
        return &SPEC_YAML;
    case LEXER_LUA:
        return &SPEC_LUA;
    case LEXER_MAKEFILE:
        return &SPEC_MAKEFILE;
    case LEXER_SQL:
        return &SPEC_SQL;
    case LEXER_PLAIN:
    case LEXER_C:
    case LEXER_SHELL:
    case LEXER_MARKDOWN:
    case LEXER_DIFF:
    case LEXER_JSON:
    case LEXER_TOML:
        return nullptr;
    }
    return nullptr;
}
