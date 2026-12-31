/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-30
 */
#include "lex_generic_spec.h"

#include "syntax/lex.h"

static const char* const HASH_COMMENT[] = { "#", nullptr };
static const char* const SLASH_COMMENT[] = { "//", nullptr };
static const char* const DASH_COMMENT[] = { "--", nullptr };
static const char* const BANG_COMMENT[] = { "!", nullptr };
static const char* const SEMI_COMMENT[] = { ";", nullptr };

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

static const char* const ZIG_KEYWORDS[] = {
    "addrspace",   "align",    "allowzero", "and",      "anyframe",    "anytype",   "asm",
    "break",       "callconv", "catch",     "comptime", "const",       "continue",  "defer",
    "else",        "enum",     "errdefer",  "error",    "export",      "extern",    "fn",
    "for",         "if",       "inline",    "noalias",  "noinline",    "nosuspend", "opaque",
    "or",          "orelse",   "packed",    "pub",      "resume",      "return",    "linksection",
    "struct",      "suspend",  "switch",    "test",     "threadlocal", "try",       "union",
    "unreachable", "var",      "volatile",  "while",    "bitpack",     nullptr,
};
static const QuoteRule ZIG_QUOTES[] = { { .quote = '"' }, { .quote = 0 } };
static const LangSpec SPEC_ZIG = {
    .groups = { { ZIG_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = SLASH_COMMENT,
    .quotes = ZIG_QUOTES,
    .char_quote = '\'',
    .decorator = '@',
    .calls = true,
    .numbers = true,
    .zig_lines = true,
};

static const char* const ODIN_KEYWORDS[] = {
    "align",  "as",      "asm",         "auto_cast", "bit_field", "break",   "case",
    "cast",   "context", "continue",    "defer",     "distinct",  "do",      "dynamic",
    "else",   "enum",    "fallthrough", "for",       "foreign",   "if",      "in",
    "map",    "matrix",  "not_in",      "or_else",   "or_return", "package", "proc",
    "return", "struct",  "switch",      "transmute", "typeid",    "union",   "using",
    "when",   nullptr,
};
static const QuoteRule CODE_QUOTES[] = {
    { .quote = '"', .multiline = true },
    { .quote = '`', .multiline = true, .raw = true },
    { .quote = 0 },
};
static const LangSpec SPEC_ODIN = {
    .groups = { { ODIN_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = SLASH_COMMENT,
    .block_open = "/*",
    .block_close = "*/",
    .quotes = CODE_QUOTES,
    .char_quote = '\'',
    .nest_blocks = true,
    .calls = true,
    .numbers = true,
};

static const char* const GLEAM_KEYWORDS[] = {
    "as",     "assert", "case", "const", "fn",   "if",  "import", "let",
    "opaque", "panic",  "pub",  "todo",  "type", "use", nullptr,
};
static const QuoteRule DOUBLE_QUOTES[] = { { .quote = '"' }, { .quote = 0 } };
static const QuoteRule FORTRAN_QUOTES[] = { { .quote = '"' },
                                            { .quote = '\'', .raw = true },
                                            { .quote = 0 } };
static const LangSpec SPEC_GLEAM = {
    .groups = { { GLEAM_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = SLASH_COMMENT,
    .quotes = DOUBLE_QUOTES,
    .numbers = true,
    .calls = true,
};

static const char* const CMAKE_KEYWORDS[] = {
    "if",
    "elseif",
    "else",
    "endif",
    "foreach",
    "endforeach",
    "while",
    "endwhile",
    "function",
    "endfunction",
    "macro",
    "endmacro",
    "return",
    "break",
    "continue",
    "set",
    "unset",
    "list",
    "string",
    "file",
    "include",
    "find_package",
    "add_executable",
    "add_library",
    "project",
    "cmake_minimum_required",
    "target_link_libraries",
    "target_include_directories",
    nullptr,
};
static const QuoteRule CMAKE_QUOTES[] = { { .quote = '"' },
                                          { .quote = '\'', .raw = true },
                                          { .quote = 0 } };
static const LangSpec SPEC_CMAKE = {
    .groups = { { CMAKE_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = HASH_COMMENT,
    .long_brackets = true,
    .quotes = CMAKE_QUOTES,
    .fold_case = true,
    .calls = true,
    .numbers = true,
};

static const char* const JULIA_KEYWORDS[] = {
    "baremodule", "begin",     "break",    "catch",  "const",   "continue", "do",
    "else",       "elseif",    "end",      "export", "finally", "for",      "function",
    "global",     "if",        "import",   "let",    "local",   "macro",    "module",
    "mutable",    "primitive", "quote",    "return", "struct",  "try",      "using",
    "while",      "where",     "abstract", "type",   nullptr,
};
static const LangSpec SPEC_JULIA = {
    .groups = { { JULIA_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = HASH_COMMENT,
    .block_open = "#=",
    .block_close = "=#",
    .quotes = DOUBLE_QUOTES,
    .nest_blocks = true,
    .numbers = true,
    .calls = true,
};

static const char* const PASCAL_KEYWORDS[] = {
    "and",         "array",      "begin",   "case",     "class",  "const",
    "constructor", "destructor", "div",     "do",       "downto", "else",
    "end",         "except",     "for",     "function", "if",     "implementation",
    "in",          "interface",  "is",      "mod",      "not",    "of",
    "or",          "procedure",  "program", "record",   "repeat", "then",
    "to",          "type",       "unit",    "until",    "uses",   "var",
    "while",       "with",       nullptr,
};
static const QuoteRule PASCAL_QUOTES[] = { { .quote = '\'', .raw = true },
                                           { .quote = '"', .raw = true },
                                           { .quote = 0 } };
static const LangSpec SPEC_PASCAL = {
    .groups = { { PASCAL_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = SLASH_COMMENT,
    .block_open = "{",
    .block_close = "}",
    .quotes = PASCAL_QUOTES,
    .fold_case = true,
    .numbers = true,
    .calls = true,
    .nest_blocks = true,
    .pascal_paren_comments = true,
};

static const char* const AGDA_KEYWORDS[] = {
    "Set",       "Prop",    "Setω",     "data",    "record",   "module",  "where",
    "open",      "import",  "let",      "in",      "with",     "rewrite", "using",
    "renaming",  "hiding",  "public",   "private", "abstract", "mutual",  "postulate",
    "primitive", "pattern", "instance", "macro",   nullptr,
};
static const LangSpec SPEC_AGDA = {
    .groups = { { AGDA_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = DASH_COMMENT,
    .agda_line_comment = true,
    .block_open = "{-",
    .block_close = "-}",
    .quotes = DOUBLE_QUOTES,
    .nest_blocks = true,
    .numbers = true,
};

static const char* const ADA_KEYWORDS[] = {
    "abort",   "abs",     "abstract", "accept",  "access", "aliased",  "all",       "and",
    "array",   "at",      "begin",    "body",    "case",   "constant", "declare",   "delay",
    "delta",   "digits",  "do",       "else",    "elsif",  "end",      "entry",     "exception",
    "exit",    "for",     "function", "generic", "goto",   "if",       "in",        "interface",
    "is",      "limited", "loop",     "mod",     "new",    "not",      "null",      "of",
    "or",      "others",  "out",      "package", "pragma", "private",  "procedure", "protected",
    "raise",   "range",   "record",   "renames", "return", "reverse",  "select",    "separate",
    "subtype", "task",    "then",     "type",    "use",    "when",     "while",     "with",
    "xor",     nullptr,
};
static const QuoteRule ADA_QUOTES[] = { { .quote = '"' }, { .quote = 0 } };
static const LangSpec SPEC_ADA = {
    .groups = { { ADA_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = DASH_COMMENT,
    .quotes = ADA_QUOTES,
    .char_quote = '\'',
    .char_quote_exact = true,
    .fold_case = true,
    .numbers = true,
    .calls = true,
};

static const char* const FORTRAN_KEYWORDS[] = {
    "allocate",   "allocatable", "assignment", "associate", "block",     "call",     "case",
    "character",  "class",       "close",      "contains",  "continue",  "cycle",    "data",
    "deallocate", "do",          "else",       "elseif",    "end",       "enddo",    "endif",
    "entry",      "exit",        "external",   "function",  "if",        "implicit", "include",
    "inquire",    "integer",     "interface",  "intent",    "logical",   "module",   "namelist",
    "none",       "open",        "operator",   "optional",  "parameter", "print",    "private",
    "procedure",  "program",     "public",     "read",      "real",      "return",   "save",
    "select",     "stop",        "subroutine", "then",      "type",      "use",      "where",
    "write",      nullptr,
};
static const LangSpec SPEC_FORTRAN = {
    .groups = { { FORTRAN_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = BANG_COMMENT,
    .quotes = FORTRAN_QUOTES,
    .fold_case = true,
    .numbers = true,
    .calls = true,
};

static const char* const SCHEME_KEYWORDS[] = {
    "define",  "define-syntax", "lambda", "let",    "let*",   "letrec",
    "if",      "cond",          "case",   "begin",  "set!",   "and",
    "or",      "when",          "unless", "do",     "delay",  "quasiquote",
    "unquote", "syntax-rules",  "module", "import", "export", "define-library",
    nullptr,
};
static const QuoteRule SCHEME_QUOTES[] = { { .quote = '"' }, { .quote = 0 } };
static const LangSpec SPEC_SCHEME = {
    .groups = { { SCHEME_KEYWORDS, TOKEN_KEYWORD } },
    .line_comments = SEMI_COMMENT,
    .block_open = "#|",
    .block_close = "|#",
    .quotes = SCHEME_QUOTES,
    .nest_blocks = true,
    .numbers = true,
    .ident_dash = true,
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
    case LEXER_ZIG:
        return &SPEC_ZIG;
    case LEXER_ODIN:
        return &SPEC_ODIN;
    case LEXER_CMAKE:
        return &SPEC_CMAKE;
    case LEXER_GLEAM:
        return &SPEC_GLEAM;
    case LEXER_JULIA:
        return &SPEC_JULIA;
    case LEXER_PASCAL:
        return &SPEC_PASCAL;
    case LEXER_AGDA:
        return &SPEC_AGDA;
    case LEXER_ADA:
        return &SPEC_ADA;
    case LEXER_FORTRAN:
        return &SPEC_FORTRAN;
    case LEXER_SCHEME:
        return &SPEC_SCHEME;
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
