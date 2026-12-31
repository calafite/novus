/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-30
 */
#include "syntax/language_defaults.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_shell.h"

#define NAMES(items) \
    { .values = (items), .count = static_cast(u8, sizeof(items) / sizeof((items)[0])) }
#define EMPTY_NAMES { .values = nullptr, .count = 0 }

static const char* const C_EXT[] = { "c", "h", "cc", "cpp", "cxx", "hh", "hpp", "hxx" };
static const char* const JAVA_EXT[] = { "java" };
static const char* const CS_EXT[] = { "cs" };
static const char* const KOTLIN_EXT[] = { "kt", "kts" };
static const char* const SWIFT_EXT[] = { "swift" };
static const char* const ZIG_EXT[] = { "zig" };
static const char* const ODIN_EXT[] = { "odin" };
static const char* const GLEAM_EXT[] = { "gleam" };
static const char* const PASCAL_EXT[] = { "pas", "pp", "lpr", "dpr" };
static const char* const AGDA_EXT[] = { "agda" };
static const char* const ADA_EXT[] = { "adb", "ads" };
static const char* const FORTRAN_EXT[] = { "f90", "f95", "f03", "f08", "f", "for" };
static const char* const SCHEME_EXT[] = { "scm", "ss", "sld" };
static const char* const SCHEME_INTERPRETERS[] = { "guile", "chibi-scheme" };
static const char* const RUBY_EXT[] = { "rb", "rake", "gemspec" };
static const char* const RUBY_FILES[] = { "Gemfile", "Rakefile" };
static const char* const RUBY_INTERPRETERS[] = { "ruby*" };
static const char* const PHP_EXT[] = { "php", "phtml" };
static const char* const HASKELL_EXT[] = { "hs", "lhs" };
static const char* const OCAML_EXT[] = { "ml", "mli" };
static const char* const ELIXIR_EXT[] = { "ex", "exs" };
static const char* const SCALA_EXT[] = { "scala", "sc" };
static const char* const DART_EXT[] = { "dart" };
static const char* const LUA_EXT[] = { "lua" };
static const char* const PYTHON_EXT[] = { "py", "pyi", "pyw" };
static const char* const RUST_EXT[] = { "rs" };
static const char* const GO_EXT[] = { "go" };
static const char* const JS_EXT[] = { "js", "mjs", "cjs", "jsx" };
static const char* const TS_EXT[] = { "ts", "mts", "cts", "tsx" };
static const char* const HTML_EXT[] = { "html", "htm" };
static const char* const CSS_EXT[] = { "css" };
static const char* const SCSS_EXT[] = { "scss", "sass" };
static const char* const VUE_EXT[] = { "vue" };
static const char* const SVELTE_EXT[] = { "svelte" };
static const char* const SQL_EXT[] = { "sql" };
static const char* const SHELL_EXT[] = { "sh", "bash", "ksh", "zsh" };
static const char* const FISH_EXT[] = { "fish" };
static const char* const NIX_EXT[] = { "nix" };
static const char* const DOCKER_EXT[] = { "dockerfile" };
static const char* const CMAKE_EXT[] = { "cmake" };
static const char* const TOML_EXT[] = { "toml" };
static const char* const YAML_EXT[] = { "yaml", "yml" };
static const char* const JSON_EXT[] = { "json", "jsonc" };
static const char* const XML_EXT[] = { "xml", "xsd", "xsl", "xslt" };
static const char* const LATEX_EXT[] = { "tex", "latex" };
static const char* const MARKDOWN_EXT[] = { "md", "markdown" };
static const char* const PROTO_EXT[] = { "proto" };
static const char* const TERRAFORM_EXT[] = { "tf", "tfvars" };
static const char* const GRAPHQL_EXT[] = { "graphql", "gql" };
static const char* const PERL_EXT[] = { "pl", "pm" };
static const char* const PERL_INTERPRETERS[] = { "perl*" };
static const char* const R_EXT[] = { "r", "R" };
static const char* const JULIA_EXT[] = { "jl" };
static const char* const MAKE_EXT[] = { "mk", "mak" };
static const char* const DIFF_EXT[] = { "diff", "patch" };
static const char* const PYTHON_FILES[] = { "SConstruct", "SConscript" };
static const char* const SHELL_FILES[] = {
    ".bash_aliases", ".bash_login", ".bash_logout", ".bash_profile", ".bashrc",
    ".envrc",        ".kshrc",      ".profile",     ".zlogin",       ".zprofile",
    ".zshenv",       ".zshrc",      "APKBUILD",     "PKGBUILD",
};
static const char* const MAKE_FILES[] = { "GNUmakefile", "Makefile", "makefile" };
static const char* const DOCKER_FILES[] = { "Dockerfile", "Containerfile" };
static const char* const CMAKE_FILES[] = { "CMakeLists.txt" };
static const char* const MESON_FILES[] = { "meson.build", "meson.options", "meson_options.txt" };
static const char* const MESON_EXT[] = { "build", "wrap" };
static const char* const LUA_INTERPRETERS[] = { "lua*", "luajit" };
static const char* const PYTHON_INTERPRETERS[] = { "python*", "pypy*" };
static const char* const JS_INTERPRETERS[] = { "node", "nodejs", "deno", "bun" };
static const char* const TS_INTERPRETERS[] = { "ts-node", "tsx" };
static const char* const SHELL_INTERPRETERS[] = {
    "sh", "bash", "dash", "ksh", "zsh", "ash", "mksh", "pdksh",
};
static const char* const FISH_INTERPRETERS[] = { "fish" };

static const BuiltinLanguage LANGUAGES[] = {
    { .name = "c",
      .extensions = NAMES(C_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_C },
    { .name = "java",
      .extensions = NAMES(JAVA_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    ",
      .grammar = "java" },
    { .name = "csharp",
      .extensions = NAMES(CS_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "kotlin",
      .extensions = NAMES(KOTLIN_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "swift",
      .extensions = NAMES(SWIFT_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "zig",
      .extensions = NAMES(ZIG_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_ZIG },
    { .name = "odin",
      .extensions = NAMES(ODIN_EXT),
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "\t",
      .lexer = LEXER_ODIN },
    { .name = "gleam",
      .extensions = NAMES(GLEAM_EXT),
      .line_comment = "//",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_GLEAM },
    { .name = "pascal",
      .extensions = NAMES(PASCAL_EXT),
      .line_comment = "//",
      .block_open = "{",
      .block_close = "}",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_PASCAL },
    { .name = "agda",
      .extensions = NAMES(AGDA_EXT),
      .line_comment = "--",
      .block_open = "{-",
      .block_close = "-}",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_AGDA },
    { .name = "ada",
      .extensions = NAMES(ADA_EXT),
      .line_comment = "--",
      .tab_width = 3,
      .indent_unit = "   ",
      .lexer = LEXER_ADA },
    { .name = "fortran",
      .extensions = NAMES(FORTRAN_EXT),
      .line_comment = "!",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_FORTRAN },
    { .name = "scheme",
      .extensions = NAMES(SCHEME_EXT),
      .interpreters = NAMES(SCHEME_INTERPRETERS),
      .line_comment = ";",
      .block_open = "#|",
      .block_close = "|#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_SCHEME },
    { .name = "ruby",
      .extensions = NAMES(RUBY_EXT),
      .filenames = NAMES(RUBY_FILES),
      .interpreters = NAMES(RUBY_INTERPRETERS),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .grammar = "ruby" },
    { .name = "php",
      .extensions = NAMES(PHP_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "haskell",
      .extensions = NAMES(HASKELL_EXT),
      .line_comment = "--",
      .block_open = "{-",
      .block_close = "-}",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "ocaml",
      .extensions = NAMES(OCAML_EXT),
      .block_open = "(*",
      .block_close = "*)",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "elixir",
      .extensions = NAMES(ELIXIR_EXT),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "scala",
      .extensions = NAMES(SCALA_EXT),
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "dart",
      .extensions = NAMES(DART_EXT),
      .line_comment = "//",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "lua",
      .extensions = NAMES(LUA_EXT),
      .interpreters = NAMES(LUA_INTERPRETERS),
      .line_comment = "--",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_LUA,
      .grammar = "lua" },
    { .name = "python",
      .extensions = NAMES(PYTHON_EXT),
      .filenames = NAMES(PYTHON_FILES),
      .interpreters = NAMES(PYTHON_INTERPRETERS),
      .line_comment = "#",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_PYTHON,
      .grammar = "python" },
    { .name = "rust",
      .extensions = NAMES(RUST_EXT),
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_RUST,
      .grammar = "rust" },
    { .name = "go",
      .extensions = NAMES(GO_EXT),
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "\t",
      .lexer = LEXER_GO,
      .grammar = "go" },
    { .name = "javascript",
      .extensions = NAMES(JS_EXT),
      .interpreters = NAMES(JS_INTERPRETERS),
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_JAVASCRIPT,
      .grammar = "javascript" },
    { .name = "typescript",
      .extensions = NAMES(TS_EXT),
      .interpreters = NAMES(TS_INTERPRETERS),
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_TYPESCRIPT,
      .grammar = "typescript" },
    { .name = "html",
      .extensions = NAMES(HTML_EXT),
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  ",
      .grammar = "html" },
    { .name = "css",
      .extensions = NAMES(CSS_EXT),
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  ",
      .grammar = "css" },
    { .name = "scss",
      .extensions = NAMES(SCSS_EXT),
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "vue",
      .extensions = NAMES(VUE_EXT),
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "svelte",
      .extensions = NAMES(SVELTE_EXT),
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "sql",
      .extensions = NAMES(SQL_EXT),
      .line_comment = "--",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_SQL },
    { .name = "shell",
      .extensions = NAMES(SHELL_EXT),
      .filenames = NAMES(SHELL_FILES),
      .interpreters = NAMES(SHELL_INTERPRETERS),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_SHELL },
    { .name = "fish",
      .extensions = NAMES(FISH_EXT),
      .interpreters = NAMES(FISH_INTERPRETERS),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "nix",
      .extensions = NAMES(NIX_EXT),
      .line_comment = "#",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "dockerfile",
      .extensions = NAMES(DOCKER_EXT),
      .filenames = NAMES(DOCKER_FILES),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "cmake",
      .extensions = NAMES(CMAKE_EXT),
      .filenames = NAMES(CMAKE_FILES),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_CMAKE },
    { .name = "meson",
      .extensions = NAMES(MESON_EXT),
      .filenames = NAMES(MESON_FILES),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "toml",
      .extensions = NAMES(TOML_EXT),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_TOML },
    { .name = "yaml",
      .extensions = NAMES(YAML_EXT),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_YAML,
      .grammar = "yaml" },
    { .name = "json",
      .extensions = NAMES(JSON_EXT),
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_JSON },
    { .name = "xml",
      .extensions = NAMES(XML_EXT),
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "latex",
      .extensions = NAMES(LATEX_EXT),
      .line_comment = "%",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "markdown",
      .extensions = NAMES(MARKDOWN_EXT),
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_MARKDOWN },
    { .name = "protobuf",
      .extensions = NAMES(PROTO_EXT),
      .line_comment = "//",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "terraform",
      .extensions = NAMES(TERRAFORM_EXT),
      .line_comment = "#",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "graphql",
      .extensions = NAMES(GRAPHQL_EXT),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "perl",
      .extensions = NAMES(PERL_EXT),
      .interpreters = NAMES(PERL_INTERPRETERS),
      .line_comment = "#",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "r",
      .extensions = NAMES(R_EXT),
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "julia",
      .extensions = NAMES(JULIA_EXT),
      .line_comment = "#",
      .block_open = "#=",
      .block_close = "=#",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_JULIA },
    { .name = "makefile",
      .extensions = NAMES(MAKE_EXT),
      .filenames = NAMES(MAKE_FILES),
      .line_comment = "#",
      .tab_width = 4,
      .indent_unit = "\t",
      .lexer = LEXER_MAKEFILE },
    { .name = "diff",
      .extensions = NAMES(DIFF_EXT),
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_DIFF },
};

/**
 * return the number of immutable built-in language records.
 */
[[nodiscard]] u32 language_defaults_count(void) {
    return static_cast(u32, sizeof(LANGUAGES) / sizeof(LANGUAGES[0]));
}

/**
 * return the built-in record at index, or null when index is out of range.
 */
[[nodiscard]] const BuiltinLanguage* language_defaults_at(u32 index) {
    if (index >= language_defaults_count()) {
        return nullptr;
    }
    return &LANGUAGES[index];
}

/**
 * find a built-in record by canonical name, or return null when absent.
 */
[[nodiscard]] const BuiltinLanguage* language_defaults_find(ByteSlice name) {
    for (u32 index = 0; index < language_defaults_count(); index += 1U) {
        if (slice_eq(name, slice_from_cstr(LANGUAGES[index].name))) {
            return &LANGUAGES[index];
        }
    }
    return nullptr;
}

/**
 * return the built-in line-comment prefix for a canonical language name.
 */
[[nodiscard]] ByteSlice language_comment(ByteSlice name) {
    const BuiltinLanguage* language = language_defaults_find(name);
    if (language == nullptr || language->line_comment == nullptr) {
        return slice_empty();
    }
    return slice_from_cstr(language->line_comment);
}

/**
 * return the built-in indent unit for a canonical language name.
 */
[[nodiscard]] ByteSlice language_indent(ByteSlice name) {
    const BuiltinLanguage* language = language_defaults_find(name);
    if (language == nullptr || language->indent_unit == nullptr) {
        return slice_empty();
    }
    return slice_from_cstr(language->indent_unit);
}

/**
 * test whether an interpreter matches an exact or versioned table name.
 */
[[nodiscard]] bool language_interpreter_matches(ByteSlice name, ByteSlice rule) {
    if (rule.len == 0U || rule.ptr[rule.len - 1U] != '*') {
        return slice_eq(name, rule);
    }
    ByteSlice prefix = slice_take(rule, rule.len - 1U);
    bool has_version = name.len >= prefix.len;
    if (!slice_starts_with(name, prefix) || !has_version) {
        return false;
    }
    for (u64 index = prefix.len; index < name.len; index += 1U) {
        bool digit = name.ptr[index] >= '0' && name.ptr[index] <= '9';
        bool period = name.ptr[index] == '.';
        if (!digit && !period) {
            return false;
        }
    }
    return true;
}

/**
 * find a language row that owns the detected interpreter.
 */
[[nodiscard]] static const BuiltinLanguage* detect_interpreter(ByteSlice line) {
    ByteSlice interpreter = lex_shell_interpreter(line);
    for (u32 language_index = 0; language_index < language_defaults_count(); language_index += 1U) {
        const BuiltinLanguage* language = &LANGUAGES[language_index];
        for (u32 rule_index = 0; rule_index < language->interpreters.count; rule_index += 1U) {
            ByteSlice rule = slice_from_cstr(language->interpreters.values[rule_index]);
            if (language_interpreter_matches(interpreter, rule)) {
                return language;
            }
        }
    }
    return nullptr;
}

/**
 * detect built-in language metadata using basename, extension, then shebang.
 */
[[nodiscard]] const BuiltinLanguage* language_defaults_detect(
    ByteSlice path,
    ByteSlice first_line
) {
    u64 base = 0;
    for (u64 index = 0; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    ByteSlice name = slice_drop(path, base);
    for (u32 language_index = 0; language_index < language_defaults_count(); language_index += 1U) {
        const BuiltinLanguage* language = &LANGUAGES[language_index];
        for (u32 file_index = 0; file_index < language->filenames.count; file_index += 1U) {
            if (slice_eq(name, slice_from_cstr(language->filenames.values[file_index]))) {
                return language;
            }
        }
    }
    u64 dot = name.len;
    for (u64 index = 0; index < name.len; index += 1U) {
        if (name.ptr[index] == '.') {
            dot = index;
        }
    }
    if (dot > 0U && dot < name.len) {
        ByteSlice extension = slice_drop(name, dot + 1U);
        for (u32 language_index = 0; language_index < language_defaults_count();
             language_index += 1U) {
            const BuiltinLanguage* language = &LANGUAGES[language_index];
            for (u32 ext_index = 0; ext_index < language->extensions.count; ext_index += 1U) {
                if (slice_eq(extension, slice_from_cstr(language->extensions.values[ext_index]))) {
                    return language;
                }
            }
        }
    }
    return detect_interpreter(first_line);
}

/**
 * test whether a byte continues an Agda name, so "--" before it is no comment.
 *
 * @param byte first byte after the run of dashes.
 * @return true for name characters, including every non-ASCII byte.
 */
bool language_agda_name(u8 byte) {
    if (byte <= ' ' || byte == 0x7fU) {
        return false;
    }
    return !slice_contains_byte(SLICE_LIT("(){};.\"@"), byte);
}
