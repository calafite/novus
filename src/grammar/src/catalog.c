/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-30
 */
#include "grammar/catalog.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/language_defaults.h"

#include <assert.h>

static const char* const CSS_EXTS[] = { "css" };
static const char* const GO_EXTS[] = { "go" };
static const char* const HTML_EXTS[] = { "html", "htm" };
static const char* const JAVA_EXTS[] = { "java" };
static const char* const JS_EXTS[] = { "js", "mjs", "cjs", "jsx" };
static const char* const JS_SHEBANGS[] = { "node" };
static const char* const LUA_EXTS[] = { "lua" };
static const char* const LUA_SHEBANGS[] = { "lua*" };
static const char* const PYTHON_EXTS[] = { "py", "pyi" };
static const char* const PYTHON_SHEBANGS[] = { "python*" };
static const char* const RUBY_EXTS[] = { "rb" };
static const char* const RUBY_SHEBANGS[] = { "ruby*" };
static const char* const RUST_EXTS[] = { "rs" };
static const char* const TSX_EXTS[] = { "tsx" };
static const char* const TS_EXTS[] = { "ts", "mts", "cts" };
static const char* const YAML_EXTS[] = { "yml", "yaml" };

static const GrammarSpec CATALOG[] = {
    {
        .name = "css",
        .version = "v0.25.0",
        .url = "https://github.com/tree-sitter/tree-sitter-css/archive/refs/tags/"
               "v0.25.0.tar.gz",
        .sha256 = "03965344d8c0435dc54fb45b281578420bb7db8b99df4d34e7e74105a274cb79",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = CSS_EXTS,
        .ext_count = static_cast(u32, sizeof(CSS_EXTS) / sizeof(CSS_EXTS[0])),
    },
    {
        .name = "go",
        .version = "v0.25.0",
        .url = "https://github.com/tree-sitter/tree-sitter-go/archive/refs/tags/"
               "v0.25.0.tar.gz",
        .sha256 = "2dc241b97872c53195e01b86542b411a3c1a6201d9c946c78d5c60c063bba1ef",
        .src_dir = "src",
        .has_scanner = false,
        .highlights_rel = "queries/highlights.scm",
        .exts = GO_EXTS,
        .ext_count = static_cast(u32, sizeof(GO_EXTS) / sizeof(GO_EXTS[0])),
    },
    {
        .name = "html",
        .version = "v0.23.2",
        .url = "https://github.com/tree-sitter/tree-sitter-html/archive/refs/tags/"
               "v0.23.2.tar.gz",
        .sha256 = "21fa4f2d4dcb890ef12d09f4979a0007814f67f1c7294a9b17b0108a09e45ef7",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = HTML_EXTS,
        .ext_count = static_cast(u32, sizeof(HTML_EXTS) / sizeof(HTML_EXTS[0])),
    },
    {
        .name = "java",
        .version = "v0.23.5",
        .url = "https://github.com/tree-sitter/tree-sitter-java/archive/"
               "94703d5a6bed02b98e438d7cad1136c01a60ba2c.tar.gz",
        .sha256 = "39dea56cc3bb5fb1658f79b195a92b6f08885886bca636adf2dc6243af641c47",
        .src_dir = "src",
        .has_scanner = false,
        .highlights_rel = "queries/highlights.scm",
        .exts = JAVA_EXTS,
        .ext_count = static_cast(u32, sizeof(JAVA_EXTS) / sizeof(JAVA_EXTS[0])),
    },
    {
        .name = "javascript",
        .version = "v0.25.0",
        .url = "https://github.com/tree-sitter/tree-sitter-javascript/archive/refs/tags/"
               "v0.25.0.tar.gz",
        .sha256 = "9712fc283d3dc01d996d20b6392143445d05867a7aad76fdd723824468428b86",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = JS_EXTS,
        .ext_count = static_cast(u32, sizeof(JS_EXTS) / sizeof(JS_EXTS[0])),
        .shebangs = JS_SHEBANGS,
        .shebang_count = static_cast(u32, sizeof(JS_SHEBANGS) / sizeof(JS_SHEBANGS[0])),
    },
    {
        .name = "lua",
        .version = "v0.5.0",
        .url = "https://github.com/tree-sitter-grammars/tree-sitter-lua/archive/refs/tags/"
               "v0.5.0.tar.gz",
        .sha256 = "cf01b93f4b61b96a6d27942cf28eeda4cbce7d503c3bef773a8930b3d778a2d9",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = LUA_EXTS,
        .ext_count = static_cast(u32, sizeof(LUA_EXTS) / sizeof(LUA_EXTS[0])),
        .shebangs = LUA_SHEBANGS,
        .shebang_count = static_cast(u32, sizeof(LUA_SHEBANGS) / sizeof(LUA_SHEBANGS[0])),
    },
    {
        .name = "python",
        .version = "v0.25.0",
        .url = "https://github.com/tree-sitter/tree-sitter-python/archive/refs/tags/"
               "v0.25.0.tar.gz",
        .sha256 = "4609a3665a620e117acf795ff01b9e965880f81745f287a16336f4ca86cf270c",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = PYTHON_EXTS,
        .ext_count = static_cast(u32, sizeof(PYTHON_EXTS) / sizeof(PYTHON_EXTS[0])),
        .shebangs = PYTHON_SHEBANGS,
        .shebang_count = static_cast(u32, sizeof(PYTHON_SHEBANGS) / sizeof(PYTHON_SHEBANGS[0])),
    },
    {
        .name = "ruby",
        .version = "v0.23.1",
        .url = "https://github.com/tree-sitter/tree-sitter-ruby/archive/"
               "71bd32fb7607035768799732addba884a37a6210.tar.gz",
        .sha256 = "e520d4cda2805db82b5a44ec84ba048e30d91770851b4a173490e0d45e4cb555",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = RUBY_EXTS,
        .ext_count = static_cast(u32, sizeof(RUBY_EXTS) / sizeof(RUBY_EXTS[0])),
        .shebangs = RUBY_SHEBANGS,
        .shebang_count = static_cast(u32, sizeof(RUBY_SHEBANGS) / sizeof(RUBY_SHEBANGS[0])),
    },
    {
        .name = "rust",
        .version = "v0.24.2",
        .url = "https://github.com/tree-sitter/tree-sitter-rust/archive/refs/tags/"
               "v0.24.2.tar.gz",
        .sha256 = "061e90a539a55a6aa65dceb0ad6425c50ab1a6e3e6d4ba430e2795ed4550f10e",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = RUST_EXTS,
        .ext_count = static_cast(u32, sizeof(RUST_EXTS) / sizeof(RUST_EXTS[0])),
    },
    {
        .name = "tsx",
        .version = "v0.23.2",
        .url = "https://github.com/tree-sitter/tree-sitter-typescript/archive/refs/tags/"
               "v0.23.2.tar.gz",
        .sha256 = "2c4ce711ae8d1218a3b2f899189298159d672870b5b34dff5d937bed2f3e8983",
        .src_dir = "tsx/src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = TSX_EXTS,
        .ext_count = static_cast(u32, sizeof(TSX_EXTS) / sizeof(TSX_EXTS[0])),
    },
    {
        .name = "typescript",
        .version = "v0.23.2",
        .url = "https://github.com/tree-sitter/tree-sitter-typescript/archive/refs/tags/"
               "v0.23.2.tar.gz",
        .sha256 = "2c4ce711ae8d1218a3b2f899189298159d672870b5b34dff5d937bed2f3e8983",
        .src_dir = "typescript/src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = TS_EXTS,
        .ext_count = static_cast(u32, sizeof(TS_EXTS) / sizeof(TS_EXTS[0])),
    },
    {
        .name = "yaml",
        .version = "v0.7.2",
        .url = "https://github.com/tree-sitter-grammars/tree-sitter-yaml/archive/refs/tags/"
               "v0.7.2.tar.gz",
        .sha256 = "aeaff5731bb8b66c7054c8aed33cd5edea5f4cd2ac71654f3f6c2ba2073d8fac",
        .src_dir = "src",
        .has_scanner = true,
        .highlights_rel = "queries/highlights.scm",
        .exts = YAML_EXTS,
        .ext_count = static_cast(u32, sizeof(YAML_EXTS) / sizeof(YAML_EXTS[0])),
    },
};

static constexpr u32 CATALOG_COUNT = static_cast(u32, sizeof(CATALOG) / sizeof(CATALOG[0]));

/**
 * return the number of pinned grammar specifications in the built-in catalog.
 *
 * @return total catalog entry count
 */
[[nodiscard]] u32 grammar_catalog_count(void) {
    return CATALOG_COUNT;
}

/**
 * return the immutable catalog entry at the given zero-based index.
 *
 * @param index zero-based index strictly less than grammar_catalog_count()
 * @return pointer to the catalog entry specification
 */
[[nodiscard]] const GrammarSpec* grammar_catalog_at(u32 index) {
    assert(index < CATALOG_COUNT);
    return &CATALOG[index];
}

/**
 * look up a catalog entry by exact language name.
 *
 * @param name byte slice holding the language name
 * @return matching specification pointer, or null when absent
 */
[[nodiscard]] const GrammarSpec* grammar_catalog_find(ByteSlice name) {
    for (u32 index = 0; index < CATALOG_COUNT; index += 1U) {
        if (slice_eq(slice_from_cstr(CATALOG[index].name), name)) {
            return &CATALOG[index];
        }
    }
    return nullptr;
}

/**
 * return the slice following the final slash separator in path.
 *
 * @param path path slice to inspect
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
 * read the next whitespace-delimited word from text and advance cursor.
 *
 * @param text source line slice
 * @param cursor mutable byte offset cursor
 * @return next word slice, or empty at end of text
 */
[[nodiscard]] static ByteSlice next_word(ByteSlice text, u64* cursor) {
    while (*cursor < text.len) {
        const u8 ch = text.ptr[*cursor];
        if (ch != ' ' && ch != '\t') {
            break;
        }
        *cursor += 1U;
    }
    u64 start = *cursor;
    while (*cursor < text.len) {
        const u8 ch = text.ptr[*cursor];
        const bool is_space = ch == ' ' || ch == '\t';
        if (is_space || ch == '\r') {
            break;
        }
        *cursor += 1U;
    }
    return slice_sub(text, start, *cursor);
}

/**
 * extract the direct or env-dispatched interpreter basename from a shebang line.
 *
 * @param line first line slice of a file
 * @return interpreter basename slice, or empty when absent
 */
[[nodiscard]] static ByteSlice shebang_interpreter(ByteSlice line) {
    if (line.len < 2U) {
        return slice_empty();
    }
    if (line.ptr[0] != '#' || line.ptr[1] != '!') {
        return slice_empty();
    }
    u64 pos = 2U;
    ByteSlice word = base_name(next_word(line, &pos));
    if (!slice_eq(word, SLICE_LIT("env"))) {
        return word;
    }
    for (;;) {
        word = next_word(line, &pos);
        if (word.len == 0 || word.ptr[0] != '-') {
            return base_name(word);
        }
    }
}

/**
 * match a basename extension against the catalog entries.
 *
 * @param name basename slice of the file
 * @return matching catalog specification, or null when no extension matches
 */
[[nodiscard]] static const GrammarSpec* match_extension(ByteSlice name) {
    u64 dot = name.len;
    for (u64 index = 0; index < name.len; index += 1U) {
        if (name.ptr[index] == '.') {
            dot = index;
        }
    }
    if (dot >= name.len || dot == 0) {
        return nullptr;
    }
    ByteSlice extension = slice_drop(name, dot + 1U);
    for (u32 index = 0; index < CATALOG_COUNT; index += 1U) {
        for (u32 ext_index = 0; ext_index < CATALOG[index].ext_count; ext_index += 1U) {
            if (slice_eq(extension, slice_from_cstr(CATALOG[index].exts[ext_index]))) {
                return &CATALOG[index];
            }
        }
    }
    return nullptr;
}

/**
 * match a shebang interpreter name against the catalog entries.
 *
 * @param interpreter interpreter basename slice
 * @return matching catalog specification, or null when no shebang matches
 */
[[nodiscard]] static const GrammarSpec* match_shebang(ByteSlice interpreter) {
    if (interpreter.len == 0) {
        return nullptr;
    }
    for (u32 index = 0; index < CATALOG_COUNT; index += 1U) {
        for (u32 sb_index = 0; sb_index < CATALOG[index].shebang_count; sb_index += 1U) {
            if (language_interpreter_matches(
                    interpreter, slice_from_cstr(CATALOG[index].shebangs[sb_index])
                )) {
                return &CATALOG[index];
            }
        }
    }
    return nullptr;
}

/**
 * match a file path and optional first line against catalog extensions and shebangs.
 *
 * @param path file path or basename slice
 * @param first_line first line of the file for shebang inspection
 * @return matching specification pointer, or null when no entry matches
 */
[[nodiscard]] const GrammarSpec* grammar_catalog_match(ByteSlice path, ByteSlice first_line) {
    const GrammarSpec* found = match_extension(base_name(path));
    if (found != nullptr) {
        return found;
    }
    return match_shebang(shebang_interpreter(first_line));
}
