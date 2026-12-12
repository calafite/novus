/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-12
 */
#include "grammar/catalog.h"

#include "core/slice.h"

#include <assert.h>
#include <stdint.h>

static const char* const CSS_EXTS[] = { "css" };
static const char* const GO_EXTS[] = { "go" };
static const char* const HTML_EXTS[] = { "html", "htm" };
static const char* const JAVA_EXTS[] = { "java" };
static const char* const JS_EXTS[] = { "js", "mjs", "cjs", "jsx" };
static const char* const JS_SHEBANGS[] = { "node" };
static const char* const LUA_EXTS[] = { "lua" };
static const char* const LUA_SHEBANGS[] = { "lua" };
static const char* const PYTHON_EXTS[] = { "py", "pyi" };
static const char* const PYTHON_SHEBANGS[] = { "python", "python3" };
static const char* const RUBY_EXTS[] = { "rb" };
static const char* const RUBY_SHEBANGS[] = { "ruby" };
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
        .ext_count = (uint32_t)(sizeof(CSS_EXTS) / sizeof(CSS_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(GO_EXTS) / sizeof(GO_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(HTML_EXTS) / sizeof(HTML_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(JAVA_EXTS) / sizeof(JAVA_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(JS_EXTS) / sizeof(JS_EXTS[0])),
        .shebangs = JS_SHEBANGS,
        .shebang_count = (uint32_t)(sizeof(JS_SHEBANGS) / sizeof(JS_SHEBANGS[0])),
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
        .ext_count = (uint32_t)(sizeof(LUA_EXTS) / sizeof(LUA_EXTS[0])),
        .shebangs = LUA_SHEBANGS,
        .shebang_count = (uint32_t)(sizeof(LUA_SHEBANGS) / sizeof(LUA_SHEBANGS[0])),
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
        .ext_count = (uint32_t)(sizeof(PYTHON_EXTS) / sizeof(PYTHON_EXTS[0])),
        .shebangs = PYTHON_SHEBANGS,
        .shebang_count = (uint32_t)(sizeof(PYTHON_SHEBANGS) / sizeof(PYTHON_SHEBANGS[0])),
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
        .ext_count = (uint32_t)(sizeof(RUBY_EXTS) / sizeof(RUBY_EXTS[0])),
        .shebangs = RUBY_SHEBANGS,
        .shebang_count = (uint32_t)(sizeof(RUBY_SHEBANGS) / sizeof(RUBY_SHEBANGS[0])),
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
        .ext_count = (uint32_t)(sizeof(RUST_EXTS) / sizeof(RUST_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(TSX_EXTS) / sizeof(TSX_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(TS_EXTS) / sizeof(TS_EXTS[0])),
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
        .ext_count = (uint32_t)(sizeof(YAML_EXTS) / sizeof(YAML_EXTS[0])),
    },
};

constexpr uint32_t CATALOG_COUNT = (uint32_t)(sizeof(CATALOG) / sizeof(CATALOG[0]));

/**
 * returns the number of pinned grammar specifications.
 *
 * the catalog is immutable and sorted by name.
 *
 * returns the catalog entry count.
 */
uint32_t grammar_catalog_count(void) {
    return CATALOG_COUNT;
}

/**
 * returns a catalog entry by its sorted index.
 *
 * requires an index smaller than the catalog count.
 *
 * params: index is the zero-based catalog position.
 * returns a pointer to the immutable specification.
 */
const GrammarSpec* grammar_catalog_at(uint32_t index) {
    assert(index < CATALOG_COUNT);
    return &CATALOG[index];
}

/**
 * finds a catalog entry by its exact language name.
 *
 * scans the small immutable catalog in name order.
 *
 * params: name is the requested language name.
 * returns the matching specification, or null when absent.
 */
const GrammarSpec* grammar_catalog_find(ByteSlice name) {
    for (uint32_t i = 0; i < CATALOG_COUNT; i += 1U) {
        if (slice_eq(slice_from_cstr(CATALOG[i].name), name)) {
            return &CATALOG[i];
        }
    }
    return nullptr;
}

/**
 * returns the portion of a path after its final separator.
 *
 * scans once and preserves the original slice storage.
 *
 * params: path is a possibly empty path slice.
 * returns the basename slice.
 */
static ByteSlice base_name(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    return slice_drop(path, base);
}

/**
 * reads the next shebang word and advances the cursor.
 *
 * skips spaces and tabs, then stops at whitespace or line ending.
 *
 * params: text is the source line and pos is the mutable cursor.
 * returns the next word, or an empty slice at end of input.
 */
static ByteSlice next_word(ByteSlice text, uint64_t* pos) {
    while (*pos < text.len && (text.ptr[*pos] == ' ' || text.ptr[*pos] == '\t')) {
        *pos += 1U;
    }
    uint64_t start = *pos;
    while (*pos < text.len && text.ptr[*pos] != ' ' && text.ptr[*pos] != '\t'
           && text.ptr[*pos] != '\r') {
        *pos += 1U;
    }
    return slice_sub(text, start, *pos);
}

/**
 * extracts a direct or env-based interpreter from a shebang line.
 *
 * removes path prefixes and skips env options before selecting its command.
 *
 * params: line is the first line of a file.
 * returns the interpreter basename, or an empty slice when unavailable.
 */
static ByteSlice shebang_interpreter(ByteSlice line) {
    if (line.len < 2U || line.ptr[0] != '#' || line.ptr[1] != '!') {
        return slice_empty();
    }
    uint64_t pos = 2;
    ByteSlice word = base_name(next_word(line, &pos));
    if (!slice_eq(word, slice_from_cstr("env"))) {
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
 * matches a file using catalog extensions before interpreter names.
 *
 * checks the final extension first to preserve established precedence, then
 * checks a direct or env-based shebang against declared interpreter names.
 *
 * params: path is the file path and first_line is its first line.
 * returns the matching specification, or null when no rule matches.
 */
const GrammarSpec* grammar_catalog_match(ByteSlice path, ByteSlice first_line) {
    ByteSlice name = base_name(path);
    uint64_t dot = name.len;
    for (uint64_t i = 0; i < name.len; i += 1U) {
        if (name.ptr[i] == '.') {
            dot = i;
        }
    }
    if (dot < name.len && dot > 0) {
        ByteSlice ext = slice_drop(name, dot + 1U);
        for (uint32_t i = 0; i < CATALOG_COUNT; i += 1U) {
            for (uint32_t j = 0; j < CATALOG[i].ext_count; j += 1U) {
                if (slice_eq(ext, slice_from_cstr(CATALOG[i].exts[j]))) {
                    return &CATALOG[i];
                }
            }
        }
    }
    ByteSlice interp = shebang_interpreter(first_line);
    if (interp.len == 0) {
        return nullptr;
    }
    for (uint32_t i = 0; i < CATALOG_COUNT; i += 1U) {
        for (uint32_t j = 0; j < CATALOG[i].shebang_count; j += 1U) {
            if (slice_eq(interp, slice_from_cstr(CATALOG[i].shebangs[j]))) {
                return &CATALOG[i];
            }
        }
    }
    return nullptr;
}
