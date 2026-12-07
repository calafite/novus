#include "grammar/catalog.h"

#include "core/slice.h"

#include <assert.h>
#include <stdint.h>

static const char* const CSS_EXTS[] = { "css" };
static const char* const GO_EXTS[] = { "go" };
static const char* const HTML_EXTS[] = { "html", "htm" };
static const char* const JS_EXTS[] = { "js", "mjs", "cjs", "jsx" };
static const char* const JS_SHEBANGS[] = { "node" };
static const char* const LUA_EXTS[] = { "lua" };
static const char* const LUA_SHEBANGS[] = { "lua" };
static const char* const PYTHON_EXTS[] = { "py", "pyi" };
static const char* const PYTHON_SHEBANGS[] = { "python", "python3" };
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

uint32_t grammar_catalog_count(void) {
    return CATALOG_COUNT;
}

const GrammarSpec* grammar_catalog_at(uint32_t index) {
    assert(index < CATALOG_COUNT);
    return &CATALOG[index];
}

const GrammarSpec* grammar_catalog_find(ByteSlice name) {
    for (uint32_t i = 0; i < CATALOG_COUNT; i += 1U) {
        if (slice_eq(slice_from_cstr(CATALOG[i].name), name)) {
            return &CATALOG[i];
        }
    }
    return nullptr;
}
