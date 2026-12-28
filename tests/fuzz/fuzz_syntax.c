/*
 * author: Walter Linhares
 * created: 2026-11-16
 * modified: 2026-12-28
 */
#include "../unit/syntax_test_util.h"
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"

#include <stdint.h>

constexpr uint32_t FUZZ_SEEDS = 5;
constexpr uint32_t FUZZ_OPS = 500;
constexpr uint32_t FULL_CHECK_EVERY = 20;
constexpr uint64_t TEXT_SOFT_CAP = 40000;

static const char* const C_SNIPPETS[] = {
    "int x = 1;",
    "/*",
    "*/",
    "/* c */",
    "// line",
    "// cont \\",
    "R\"d(",
    ")d\"",
    "R\"(x)\"",
    "R\"e(",
    ")e\"",
    "\"str\"",
    "\"open \\",
    "'c'",
    "'",
    "\"",
    "#define A \\",
    "#include <a.h>",
    "# if X",
    "foo(1)",
    "0x1F 1'000 3.5e+2f",
    "\\",
    "\r",
    "\xC3\xA9",
    "\xE5\xA4\x89",
    "\xFF\x80",
    "return NULL;",
    "u8\"w\"",
    "{ }",
    "a->b",
    "\n",
    "\n",
    "\n",
    "\n\n",
    " ",
    "\t",
    "static size_t n",
};

static const char* const SHELL_SNIPPETS[] = {
    "\n",
    "\n",
    "\n",
    "\n\n",
    " ",
    "\t",
    "\r",
    "\xC3\xA9",
    "\xE5\xA4\x89",
    "\xFF\x80",
    "echo hi",
    "cat <<EOF",
    "cat <<-EOF",
    "cat <<'E'",
    "cat <<\"Q\"",
    "EOF",
    "E",
    "Q",
    "\tEOF",
    "\"",
    "'",
    "`",
    "$x",
    "${y:-z}",
    "$(cmd)",
    "$((1<<2))",
    "# c",
    "if true; then",
    "fi",
    "for i in 1 2; do",
    "done",
    "case $x in a) ;; esac",
    "f() { :; }",
    "A=1",
    ">&2",
    "|",
    "&&",
    ";",
    "\\",
    "<<<s",
    "x=\"a b\"",
};

static const char* const MARKDOWN_SNIPPETS[] = {
    "\n",          "\n",           "\n",        "\n\n",         " ",      "\t",     "\r",
    "\xC3\xA9",    "\xE5\xA4\x89", "\xFF\x80",  "# H",          "## sub", "```c",   "```sh",
    "```json",     "```toml",      "```diff",   "```",          "~~~",    "~~~~sh", "```unknown",
    "int x; /* c", "*/",           "cat <<EOF", "EOF",          "*em*",   "**st**", "`code`",
    "[l](u)",      "[r]: u",       "<!--",      "-->",          "> q",    "- item", "1. n",
    "---",         "***",          "===",       "<http://a.b>", "_u_",    "\\*",    "/* a",
    "\"s",         "{ \"k\": 1",   "[t]",       "@@ -1 +1 @@",
};

static const char* const DIFF_SNIPPETS[] = {
    "\n",
    "\n",
    "\n",
    "\n\n",
    " ",
    "\t",
    "\r",
    "\xC3\xA9",
    "\xE5\xA4\x89",
    "\xFF\x80",
    "diff --git a b",
    "--- a/f",
    "+++ b/f",
    "@@ -1,3 +1,3 @@",
    "@@ -1 +1 @@",
    "@@ -0,0 +1,2 @@ ctx",
    "@@@ -1 -1 +1 @@@",
    " ctx",
    "-del",
    "+add",
    "--- x",
    "+++ y",
    "\\ No newline at end of file",
    "index 1..2",
    "Binary files a and b differ",
    "commit abc",
    "@@ -99999999999,9999999999 +1 @@",
    "@@ garbage",
    "-- x",
};

static const char* const JSON_SNIPPETS[] = {
    "\n",
    "\n",
    "\n",
    "\n\n",
    " ",
    "\t",
    "\r",
    "\xC3\xA9",
    "\xE5\xA4\x89",
    "\xFF\x80",
    "{",
    "}",
    "[",
    "]",
    ",",
    ":",
    "\"k\"",
    "\"v\\\"x\"",
    "\"open",
    "12",
    "-1.5e+3",
    "true",
    "false",
    "null",
    "// c",
    "/*",
    "*/",
    "/* c */",
    "\\",
    "nul",
    "\"a\": [1, {\"b\": null}]",
};

static const char* const TOML_SNIPPETS[] = {
    "\n",
    "\n",
    "\n",
    "\n\n",
    " ",
    "\t",
    "\r",
    "\xC3\xA9",
    "\xE5\xA4\x89",
    "\xFF\x80",
    "[table]",
    "[[arr]]",
    "[a.\"b c\".d]",
    "key = 1",
    "k = \"v\"",
    "k = 'lit'",
    "s = \"\"\"",
    "\"\"\"",
    "l = '''",
    "'''",
    "a = [",
    "b = {",
    "x = [1, 2,",
    "{ k = 1 }",
    "],",
    "]",
    "}",
    "# c",
    "1979-05-27 07:32:00Z",
    "0xDEAD_beef",
    "inf",
    "nan",
    "true",
    "\"q\\\"",
    "\\",
    "=",
    ",",
    ".",
};

static const char* const GENERIC_SNIPPETS[] = {
    "\n",          "\n",
    "\n",          "\n\n",
    " ",           "    ",
    "\t",          "\r",
    "\xC3\xA9",    "\xE5\xA4\x89",
    "\xFF\x80",    "x = 1",
    "name: value", "- item",
    "key: |",      "key: >-",
    "&a *a !!str", "---",
    "# c",         "// c",
    "-- c",        "/*",
    "*/",          "/* /*",
    "\"\"\"",      "'''",
    "\"",          "'",
    "`",           "\\",
    "r#\"",        "\"#",
    "[[",          "]]",
    "[==[",        "]==]",
    "--[[",        "#[derive(X)]",
    "@decor",      "$(VAR)",
    "$@",          "all: dep",
    "A := b",      "\tcmd",
    "'a'",         "'\\n'",
    "0x1F",        "1_000.5e-3",
    "fn f() {}",   "def f():",
    "select 1;",   ".",
    ",",           ":",
};

typedef struct {
    LexerKind kind;
    const char* const* items;
    uint32_t count;
} FuzzTarget;

constexpr uint32_t C_SNIPPET_COUNT = (uint32_t)(sizeof(C_SNIPPETS) / sizeof(C_SNIPPETS[0]));
constexpr uint32_t SHELL_SNIPPET_COUNT =
    (uint32_t)(sizeof(SHELL_SNIPPETS) / sizeof(SHELL_SNIPPETS[0]));
constexpr uint32_t MARKDOWN_SNIPPET_COUNT =
    (uint32_t)(sizeof(MARKDOWN_SNIPPETS) / sizeof(MARKDOWN_SNIPPETS[0]));
constexpr uint32_t DIFF_SNIPPET_COUNT =
    (uint32_t)(sizeof(DIFF_SNIPPETS) / sizeof(DIFF_SNIPPETS[0]));
constexpr uint32_t JSON_SNIPPET_COUNT =
    (uint32_t)(sizeof(JSON_SNIPPETS) / sizeof(JSON_SNIPPETS[0]));
constexpr uint32_t TOML_SNIPPET_COUNT =
    (uint32_t)(sizeof(TOML_SNIPPETS) / sizeof(TOML_SNIPPETS[0]));

constexpr uint32_t GENERIC_SNIPPET_COUNT =
    (uint32_t)(sizeof(GENERIC_SNIPPETS) / sizeof(GENERIC_SNIPPETS[0]));

static const FuzzTarget TARGETS[] = {
    { LEXER_C, C_SNIPPETS, C_SNIPPET_COUNT },
    { LEXER_SHELL, SHELL_SNIPPETS, SHELL_SNIPPET_COUNT },
    { LEXER_MARKDOWN, MARKDOWN_SNIPPETS, MARKDOWN_SNIPPET_COUNT },
    { LEXER_DIFF, DIFF_SNIPPETS, DIFF_SNIPPET_COUNT },
    { LEXER_JSON, JSON_SNIPPETS, JSON_SNIPPET_COUNT },
    { LEXER_TOML, TOML_SNIPPETS, TOML_SNIPPET_COUNT },
    { LEXER_PYTHON, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_RUST, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_GO, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_JAVASCRIPT, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_TYPESCRIPT, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_YAML, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_LUA, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_MAKEFILE, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
    { LEXER_SQL, GENERIC_SNIPPETS, GENERIC_SNIPPET_COUNT },
};

constexpr uint32_t TARGET_COUNT = (uint32_t)(sizeof(TARGETS) / sizeof(TARGETS[0]));

static uint64_t splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t rng_range(uint64_t* rng, uint64_t bound) {
    return bound == 0 ? 0 : splitmix64(rng) % bound;
}

static void random_text(const FuzzTarget* target, uint64_t* rng, uint32_t pieces, ByteBuffer* out) {
    byte_buffer_clear(out);
    for (uint32_t i = 0; i < pieces; i += 1U) {
        const char* snippet = target->items[rng_range(rng, target->count)];
        TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(snippet)) == STATUS_OK);
        if (rng_range(rng, 3) != 0) {
            TEST_ASSERT(byte_buffer_append(out, SLICE_LIT(" ")) == STATUS_OK);
        }
    }
    TEST_ASSERT(byte_buffer_append(out, slice_from_parts((const u8*)"", 1)) == STATUS_OK);
}

static void random_edit(const FuzzTarget* target, SynFx* fx, uint64_t* rng) {
    uint64_t total = buffer_total_bytes(fx->buf);
    uint64_t pos = rng_range(rng, total + 1U);
    uint64_t del = rng_range(rng, 3) == 0 ? rng_range(rng, 24) : 0;
    del = min_u64(del, total - pos);
    const char* ins = total > TEXT_SOFT_CAP || rng_range(rng, 4) == 0
                          ? ""
                          : target->items[rng_range(rng, target->count)];
    if (del == 0 && ins[0] == 0) {
        return;
    }
    syn_apply(fx, pos, del, ins);
}

static void random_multi_edit(const FuzzTarget* target, SynFx* fx, uint64_t* rng) {
    SynEdit edits[4];
    uint64_t count = 2U + rng_range(rng, 3);
    uint64_t total = buffer_total_bytes(fx->buf);
    uint64_t pos = 0;
    uint64_t made = 0;
    for (uint64_t i = 0; i < count && pos <= total; i += 1U) {
        pos += rng_range(rng, 1 + total / (count + 1U));
        if (pos > total) {
            break;
        }
        uint64_t del = min_u64(rng_range(rng, 12), total - pos);
        const char* ins = target->items[rng_range(rng, target->count)];
        edits[made] = (SynEdit){ .pos = pos, .del = del, .ins = slice_from_cstr(ins) };
        made += 1U;
        pos += del;
    }
    if (made == 0) {
        return;
    }
    uint64_t shift = 0;
    SynEdit current[4];
    for (uint64_t i = 0; i < made; i += 1U) {
        current[i] = edits[i];
        current[i].pos = edits[i].pos + shift;
        shift += edits[i].ins.len;
        shift -= edits[i].del;
    }
    syn_apply_multi(fx, current, made);
}

static void check_window_sane(SynFx* fx, const RefLex* ref, uint64_t* rng) {
    uint64_t lines = ref_line_count(ref);
    uint64_t first = rng_range(rng, lines);
    uint64_t last = min_u64(lines, first + 1U + rng_range(rng, 60));
    uint64_t top = ref_lines(ref)[first].start;
    uint64_t total = buffer_total_bytes(fx->buf);
    uint64_t bound = last < lines ? ref_lines(ref)[last].start : total + 1U;
    if (syntax_is_clean(fx->cache)) {
        syn_check_window(fx, ref, top, bound);
        return;
    }
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 0;
    SyntaxRangeSpec range = { .top = top, .bound = bound };
    TEST_ASSERT(syntax_collect(fx->cache, fx->buf, range, &spans, &count) == STATUS_OK);
    uint64_t prev_end = top;
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(spans[i].start >= prev_end);
        TEST_ASSERT(spans[i].start < spans[i].end);
        TEST_ASSERT(spans[i].end <= total);
        prev_end = spans[i].end;
    }
}

static void run_seed(const FuzzTarget* target, uint64_t seed, uint32_t pieces) {
    uint64_t rng = seed * 0x1234567ULL + 99U + (uint64_t)target->kind * 0x9E3779B1ULL;
    ByteBuffer* initial = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &initial) == STATUS_OK);
    random_text(target, &rng, pieces, initial);
    SynFx fx = { 0 };
    syn_fx_init(&fx, target->kind, (const char*)byte_buffer_data(initial));
    byte_buffer_destroy(initial);
    for (uint32_t op = 0; op < FUZZ_OPS; op += 1U) {
        switch (rng_range(&rng, 10)) {
        case 0:
        case 1:
        case 2:
            random_edit(target, &fx, &rng);
            break;
        case 3:
            random_multi_edit(target, &fx, &rng);
            break;
        case 4: {
            uint64_t n = 1U + rng_range(&rng, 3);
            for (uint64_t i = 0; i < n; i += 1U) {
                (void)syn_history(&fx, false);
            }
            break;
        }
        case 5: {
            uint64_t n = 1U + rng_range(&rng, 3);
            for (uint64_t i = 0; i < n; i += 1U) {
                (void)syn_history(&fx, true);
            }
            break;
        }
        case 6:
            syntax_want(fx.cache, rng_range(&rng, buffer_total_bytes(fx.buf) + 2U));
            break;
        case 7:
            syntax_want_all(fx.cache);
            break;
        default:
            break;
        }
        SyntaxBudget budget = { .max_lines = 1U + rng_range(&rng, 40), .deadline_ns = 0 };
        uint64_t advances = rng_range(&rng, 4);
        for (uint64_t i = 0; i < advances; i += 1U) {
            TEST_ASSERT(syntax_advance(fx.cache, fx.buf, budget) == STATUS_OK);
        }
        if (op % FULL_CHECK_EVERY == FULL_CHECK_EVERY - 1U) {
            syn_check_clean(&fx, 1U + rng_range(&rng, 9));
            continue;
        }
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
        syn_read_all(&fx, text);
        RefLex ref = { 0 };
        ref_lex(target->kind, byte_buffer_data(text), byte_buffer_length(text), &ref);
        syn_check_exact_checkpoints(&fx, &ref);
        check_window_sane(&fx, &ref, &rng);
        ref_destroy(&ref);
        byte_buffer_destroy(text);
    }
    syn_check_clean(&fx, 1);
    syn_fx_destroy(&fx);
}

int main(void) {
    for (uint32_t t = 0; t < TARGET_COUNT; t += 1U) {
        for (uint64_t seed = 1; seed <= FUZZ_SEEDS; seed += 1U) {
            run_seed(&TARGETS[t], seed, 20U + (uint32_t)seed * 40U);
        }
        run_seed(&TARGETS[t], 100, 4000);
    }
    fprintf(stdout, "fuzz_syntax ok\n");
    return 0;
}
