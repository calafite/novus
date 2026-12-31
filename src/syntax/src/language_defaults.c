/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-31
 */
#include "syntax/language_defaults.h"

#include "core/slice.h"
#include "core/types.h"
#include "lex_shell.h"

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
      .extensions = { .values = C_EXT, .count = static_cast(u8, sizeof(C_EXT) / sizeof(C_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_C },
    { .name = "java",
      .extensions = { .values = JAVA_EXT,
                      .count = static_cast(u8, sizeof(JAVA_EXT) / sizeof(JAVA_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    ",
      .grammar = "java" },
    { .name = "csharp",
      .extensions = { .values = CS_EXT,
                      .count = static_cast(u8, sizeof(CS_EXT) / sizeof(CS_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "kotlin",
      .extensions = { .values = KOTLIN_EXT,
                      .count = static_cast(u8, sizeof(KOTLIN_EXT) / sizeof(KOTLIN_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "swift",
      .extensions = { .values = SWIFT_EXT,
                      .count = static_cast(u8, sizeof(SWIFT_EXT) / sizeof(SWIFT_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "zig",
      .extensions = { .values = ZIG_EXT,
                      .count = static_cast(u8, sizeof(ZIG_EXT) / sizeof(ZIG_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_ZIG },
    { .name = "odin",
      .extensions = { .values = ODIN_EXT,
                      .count = static_cast(u8, sizeof(ODIN_EXT) / sizeof(ODIN_EXT[0])) },
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "\t",
      .lexer = LEXER_ODIN },
    { .name = "gleam",
      .extensions = { .values = GLEAM_EXT,
                      .count = static_cast(u8, sizeof(GLEAM_EXT) / sizeof(GLEAM_EXT[0])) },
      .line_comment = "//",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_GLEAM },
    { .name = "pascal",
      .extensions = { .values = PASCAL_EXT,
                      .count = static_cast(u8, sizeof(PASCAL_EXT) / sizeof(PASCAL_EXT[0])) },
      .line_comment = "//",
      .block_open = "{",
      .block_close = "}",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_PASCAL },
    { .name = "agda",
      .extensions = { .values = AGDA_EXT,
                      .count = static_cast(u8, sizeof(AGDA_EXT) / sizeof(AGDA_EXT[0])) },
      .line_comment = "--",
      .block_open = "{-",
      .block_close = "-}",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_AGDA },
    { .name = "ada",
      .extensions = { .values = ADA_EXT,
                      .count = static_cast(u8, sizeof(ADA_EXT) / sizeof(ADA_EXT[0])) },
      .line_comment = "--",
      .tab_width = 3,
      .indent_unit = "   ",
      .lexer = LEXER_ADA },
    { .name = "fortran",
      .extensions = { .values = FORTRAN_EXT,
                      .count = static_cast(u8, sizeof(FORTRAN_EXT) / sizeof(FORTRAN_EXT[0])) },
      .line_comment = "!",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_FORTRAN },
    { .name = "scheme",
      .extensions = { .values = SCHEME_EXT,
                      .count = static_cast(u8, sizeof(SCHEME_EXT) / sizeof(SCHEME_EXT[0])) },
      .interpreters = { .values = SCHEME_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(SCHEME_INTERPRETERS) / sizeof(SCHEME_INTERPRETERS[0])
                        ) },
      .line_comment = ";",
      .block_open = "#|",
      .block_close = "|#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_SCHEME },
    { .name = "ruby",
      .extensions = { .values = RUBY_EXT,
                      .count = static_cast(u8, sizeof(RUBY_EXT) / sizeof(RUBY_EXT[0])) },
      .filenames = { .values = RUBY_FILES,
                     .count = static_cast(u8, sizeof(RUBY_FILES) / sizeof(RUBY_FILES[0])) },
      .interpreters = { .values = RUBY_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(RUBY_INTERPRETERS) / sizeof(RUBY_INTERPRETERS[0])
                        ) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .grammar = "ruby" },
    { .name = "php",
      .extensions = { .values = PHP_EXT,
                      .count = static_cast(u8, sizeof(PHP_EXT) / sizeof(PHP_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "haskell",
      .extensions = { .values = HASKELL_EXT,
                      .count = static_cast(u8, sizeof(HASKELL_EXT) / sizeof(HASKELL_EXT[0])) },
      .line_comment = "--",
      .block_open = "{-",
      .block_close = "-}",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "ocaml",
      .extensions = { .values = OCAML_EXT,
                      .count = static_cast(u8, sizeof(OCAML_EXT) / sizeof(OCAML_EXT[0])) },
      .block_open = "(*",
      .block_close = "*)",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "elixir",
      .extensions = { .values = ELIXIR_EXT,
                      .count = static_cast(u8, sizeof(ELIXIR_EXT) / sizeof(ELIXIR_EXT[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "scala",
      .extensions = { .values = SCALA_EXT,
                      .count = static_cast(u8, sizeof(SCALA_EXT) / sizeof(SCALA_EXT[0])) },
      .line_comment = "//",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "dart",
      .extensions = { .values = DART_EXT,
                      .count = static_cast(u8, sizeof(DART_EXT) / sizeof(DART_EXT[0])) },
      .line_comment = "//",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "lua",
      .extensions = { .values = LUA_EXT,
                      .count = static_cast(u8, sizeof(LUA_EXT) / sizeof(LUA_EXT[0])) },
      .interpreters = { .values = LUA_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(LUA_INTERPRETERS) / sizeof(LUA_INTERPRETERS[0])
                        ) },
      .line_comment = "--",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_LUA,
      .grammar = "lua" },
    { .name = "python",
      .extensions = { .values = PYTHON_EXT,
                      .count = static_cast(u8, sizeof(PYTHON_EXT) / sizeof(PYTHON_EXT[0])) },
      .filenames = { .values = PYTHON_FILES,
                     .count = static_cast(u8, sizeof(PYTHON_FILES) / sizeof(PYTHON_FILES[0])) },
      .interpreters = { .values = PYTHON_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(PYTHON_INTERPRETERS) / sizeof(PYTHON_INTERPRETERS[0])
                        ) },
      .line_comment = "#",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_PYTHON,
      .grammar = "python" },
    { .name = "rust",
      .extensions = { .values = RUST_EXT,
                      .count = static_cast(u8, sizeof(RUST_EXT) / sizeof(RUST_EXT[0])) },
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_RUST,
      .grammar = "rust" },
    { .name = "go",
      .extensions = { .values = GO_EXT,
                      .count = static_cast(u8, sizeof(GO_EXT) / sizeof(GO_EXT[0])) },
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "\t",
      .lexer = LEXER_GO,
      .grammar = "go" },
    { .name = "javascript",
      .extensions = { .values = JS_EXT,
                      .count = static_cast(u8, sizeof(JS_EXT) / sizeof(JS_EXT[0])) },
      .interpreters = { .values = JS_INTERPRETERS,
                        .count =
                            static_cast(u8, sizeof(JS_INTERPRETERS) / sizeof(JS_INTERPRETERS[0])) },
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_JAVASCRIPT,
      .grammar = "javascript" },
    { .name = "typescript",
      .extensions = { .values = TS_EXT,
                      .count = static_cast(u8, sizeof(TS_EXT) / sizeof(TS_EXT[0])) },
      .interpreters = { .values = TS_INTERPRETERS,
                        .count =
                            static_cast(u8, sizeof(TS_INTERPRETERS) / sizeof(TS_INTERPRETERS[0])) },
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_TYPESCRIPT,
      .grammar = "typescript" },
    { .name = "html",
      .extensions = { .values = HTML_EXT,
                      .count = static_cast(u8, sizeof(HTML_EXT) / sizeof(HTML_EXT[0])) },
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  ",
      .grammar = "html" },
    { .name = "css",
      .extensions = { .values = CSS_EXT,
                      .count = static_cast(u8, sizeof(CSS_EXT) / sizeof(CSS_EXT[0])) },
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  ",
      .grammar = "css" },
    { .name = "scss",
      .extensions = { .values = SCSS_EXT,
                      .count = static_cast(u8, sizeof(SCSS_EXT) / sizeof(SCSS_EXT[0])) },
      .line_comment = "//",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "vue",
      .extensions = { .values = VUE_EXT,
                      .count = static_cast(u8, sizeof(VUE_EXT) / sizeof(VUE_EXT[0])) },
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "svelte",
      .extensions = { .values = SVELTE_EXT,
                      .count = static_cast(u8, sizeof(SVELTE_EXT) / sizeof(SVELTE_EXT[0])) },
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "sql",
      .extensions = { .values = SQL_EXT,
                      .count = static_cast(u8, sizeof(SQL_EXT) / sizeof(SQL_EXT[0])) },
      .line_comment = "--",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_SQL },
    { .name = "shell",
      .extensions = { .values = SHELL_EXT,
                      .count = static_cast(u8, sizeof(SHELL_EXT) / sizeof(SHELL_EXT[0])) },
      .filenames = { .values = SHELL_FILES,
                     .count = static_cast(u8, sizeof(SHELL_FILES) / sizeof(SHELL_FILES[0])) },
      .interpreters = { .values = SHELL_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(SHELL_INTERPRETERS) / sizeof(SHELL_INTERPRETERS[0])
                        ) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_SHELL },
    { .name = "fish",
      .extensions = { .values = FISH_EXT,
                      .count = static_cast(u8, sizeof(FISH_EXT) / sizeof(FISH_EXT[0])) },
      .interpreters = { .values = FISH_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(FISH_INTERPRETERS) / sizeof(FISH_INTERPRETERS[0])
                        ) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "nix",
      .extensions = { .values = NIX_EXT,
                      .count = static_cast(u8, sizeof(NIX_EXT) / sizeof(NIX_EXT[0])) },
      .line_comment = "#",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "dockerfile",
      .extensions = { .values = DOCKER_EXT,
                      .count = static_cast(u8, sizeof(DOCKER_EXT) / sizeof(DOCKER_EXT[0])) },
      .filenames = { .values = DOCKER_FILES,
                     .count = static_cast(u8, sizeof(DOCKER_FILES) / sizeof(DOCKER_FILES[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "cmake",
      .extensions = { .values = CMAKE_EXT,
                      .count = static_cast(u8, sizeof(CMAKE_EXT) / sizeof(CMAKE_EXT[0])) },
      .filenames = { .values = CMAKE_FILES,
                     .count = static_cast(u8, sizeof(CMAKE_FILES) / sizeof(CMAKE_FILES[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_CMAKE },
    { .name = "meson",
      .extensions = { .values = MESON_EXT,
                      .count = static_cast(u8, sizeof(MESON_EXT) / sizeof(MESON_EXT[0])) },
      .filenames = { .values = MESON_FILES,
                     .count = static_cast(u8, sizeof(MESON_FILES) / sizeof(MESON_FILES[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "toml",
      .extensions = { .values = TOML_EXT,
                      .count = static_cast(u8, sizeof(TOML_EXT) / sizeof(TOML_EXT[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_TOML },
    { .name = "yaml",
      .extensions = { .values = YAML_EXT,
                      .count = static_cast(u8, sizeof(YAML_EXT) / sizeof(YAML_EXT[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_YAML,
      .grammar = "yaml" },
    { .name = "json",
      .extensions = { .values = JSON_EXT,
                      .count = static_cast(u8, sizeof(JSON_EXT) / sizeof(JSON_EXT[0])) },
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_JSON },
    { .name = "xml",
      .extensions = { .values = XML_EXT,
                      .count = static_cast(u8, sizeof(XML_EXT) / sizeof(XML_EXT[0])) },
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "latex",
      .extensions = { .values = LATEX_EXT,
                      .count = static_cast(u8, sizeof(LATEX_EXT) / sizeof(LATEX_EXT[0])) },
      .line_comment = "%",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "markdown",
      .extensions = { .values = MARKDOWN_EXT,
                      .count = static_cast(u8, sizeof(MARKDOWN_EXT) / sizeof(MARKDOWN_EXT[0])) },
      .block_open = "<!--",
      .block_close = "-->",
      .tab_width = 2,
      .indent_unit = "  ",
      .lexer = LEXER_MARKDOWN },
    { .name = "protobuf",
      .extensions = { .values = PROTO_EXT,
                      .count = static_cast(u8, sizeof(PROTO_EXT) / sizeof(PROTO_EXT[0])) },
      .line_comment = "//",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "terraform",
      .extensions = { .values = TERRAFORM_EXT,
                      .count = static_cast(u8, sizeof(TERRAFORM_EXT) / sizeof(TERRAFORM_EXT[0])) },
      .line_comment = "#",
      .block_open = "/*",
      .block_close = "*/",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "graphql",
      .extensions = { .values = GRAPHQL_EXT,
                      .count = static_cast(u8, sizeof(GRAPHQL_EXT) / sizeof(GRAPHQL_EXT[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "perl",
      .extensions = { .values = PERL_EXT,
                      .count = static_cast(u8, sizeof(PERL_EXT) / sizeof(PERL_EXT[0])) },
      .interpreters = { .values = PERL_INTERPRETERS,
                        .count = static_cast(
                            u8,
                            sizeof(PERL_INTERPRETERS) / sizeof(PERL_INTERPRETERS[0])
                        ) },
      .line_comment = "#",
      .tab_width = 4,
      .indent_unit = "    " },
    { .name = "r",
      .extensions = { .values = R_EXT, .count = static_cast(u8, sizeof(R_EXT) / sizeof(R_EXT[0])) },
      .line_comment = "#",
      .tab_width = 2,
      .indent_unit = "  " },
    { .name = "julia",
      .extensions = { .values = JULIA_EXT,
                      .count = static_cast(u8, sizeof(JULIA_EXT) / sizeof(JULIA_EXT[0])) },
      .line_comment = "#",
      .block_open = "#=",
      .block_close = "=#",
      .tab_width = 4,
      .indent_unit = "    ",
      .lexer = LEXER_JULIA },
    { .name = "makefile",
      .extensions = { .values = MAKE_EXT,
                      .count = static_cast(u8, sizeof(MAKE_EXT) / sizeof(MAKE_EXT[0])) },
      .filenames = { .values = MAKE_FILES,
                     .count = static_cast(u8, sizeof(MAKE_FILES) / sizeof(MAKE_FILES[0])) },
      .line_comment = "#",
      .tab_width = 4,
      .indent_unit = "\t",
      .lexer = LEXER_MAKEFILE },
    { .name = "diff",
      .extensions = { .values = DIFF_EXT,
                      .count = static_cast(u8, sizeof(DIFF_EXT) / sizeof(DIFF_EXT[0])) },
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
