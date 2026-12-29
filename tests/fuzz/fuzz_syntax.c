/*
 * author: Walter Linhares
 * created: 2026-11-16
 * modified: 2026-12-29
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

constexpr u32 FUZZ_SEEDS = 5;
constexpr u32 FUZZ_OPS = 500;
constexpr u32 FULL_CHECK_EVERY = 20;
constexpr u64 TEXT_SOFT_CAP = 40000;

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
    u32 count;
} FuzzTarget;

constexpr u32 C_SNIPPET_COUNT = static_cast(u32, sizeof(C_SNIPPETS) / sizeof(C_SNIPPETS[0]));
constexpr u32 SHELL_SNIPPET_COUNT =
    static_cast(u32, sizeof(SHELL_SNIPPETS) / sizeof(SHELL_SNIPPETS[0]));
constexpr u32 MARKDOWN_SNIPPET_COUNT =
    static_cast(u32, sizeof(MARKDOWN_SNIPPETS) / sizeof(MARKDOWN_SNIPPETS[0]));
constexpr u32 DIFF_SNIPPET_COUNT =
    static_cast(u32, sizeof(DIFF_SNIPPETS) / sizeof(DIFF_SNIPPETS[0]));
constexpr u32 JSON_SNIPPET_COUNT =
    static_cast(u32, sizeof(JSON_SNIPPETS) / sizeof(JSON_SNIPPETS[0]));
constexpr u32 TOML_SNIPPET_COUNT =
    static_cast(u32, sizeof(TOML_SNIPPETS) / sizeof(TOML_SNIPPETS[0]));
constexpr u32 GENERIC_SNIPPET_COUNT =
    static_cast(u32, sizeof(GENERIC_SNIPPETS) / sizeof(GENERIC_SNIPPETS[0]));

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

constexpr u32 TARGET_COUNT = static_cast(u32, sizeof(TARGETS) / sizeof(TARGETS[0]));

/**
 * advance a splitmix64 PRNG state and return the next pseudo-random word.
 *
 * @param state non-null generator state
 * @return next 64-bit pseudo-random value
 */
static u64 splitmix64(u64* state) {
    u64 value = (*state += 0x9E3779B97F4A7C15ULL);
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

/**
 * sample a uniform pseudo-random integer strictly below bound.
 *
 * @param rng non-null generator state
 * @param bound exclusive upper bound, or zero to return zero
 * @return sampled integer in [0, bound)
 */
static u64 rng_range(u64* rng, u64 bound) {
    if (bound == 0U) {
        return 0U;
    }
    return splitmix64(rng) % bound;
}

/**
 * populate out with pieces randomly drawn from target language snippets.
 *
 * @param target language snippet table
 * @param rng non-null generator state
 * @param pieces number of snippet pieces to append
 * @param out destination byte buffer terminated with a null byte
 */
static void random_text(const FuzzTarget* target, u64* rng, u32 pieces, ByteBuffer* out) {
    byte_buffer_clear(out);
    for (u32 index = 0U; index < pieces; index += 1U) {
        const char* snippet = target->items[rng_range(rng, target->count)];
        TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(snippet)) == STATUS_OK);
        if (rng_range(rng, 3U) != 0U) {
            TEST_ASSERT(byte_buffer_append(out, SLICE_LIT(" ")) == STATUS_OK);
        }
    }
    TEST_ASSERT(
        byte_buffer_append(out, slice_from_parts(reinterpret_cast(const u8*, ""), 1U)) == STATUS_OK
    );
}

/**
 * apply one randomized single-range edit to the syntax fixture.
 *
 * @param target language snippet table
 * @param fx syntax fixture under test
 * @param rng non-null generator state
 */
static void random_edit(const FuzzTarget* target, SynFx* fx, u64* rng) {
    u64 total = buffer_total_bytes(fx->buf);
    u64 offset = rng_range(rng, total + 1U);
    u64 del = 0U;
    if (rng_range(rng, 3U) == 0U) {
        del = rng_range(rng, 24U);
    }
    del = min_u64(del, total - offset);
    const char* ins = "";
    if (total <= TEXT_SOFT_CAP && rng_range(rng, 4U) != 0U) {
        ins = target->items[rng_range(rng, target->count)];
    }
    if (del == 0U && ins[0] == 0) {
        return;
    }
    syn_apply(fx, offset, del, ins);
}

/**
 * apply two to four non-overlapping randomized edits in a single transaction.
 *
 * @param target language snippet table
 * @param fx syntax fixture under test
 * @param rng non-null generator state
 */
static void random_multi_edit(const FuzzTarget* target, SynFx* fx, u64* rng) {
    SynEdit edits[4];
    u64 count = 2U + rng_range(rng, 3U);
    u64 total = buffer_total_bytes(fx->buf);
    u64 offset = 0U;
    u64 made = 0U;
    for (u64 index = 0U; index < count && offset <= total; index += 1U) {
        offset += rng_range(rng, 1U + total / (count + 1U));
        if (offset > total) {
            break;
        }
        u64 del = min_u64(rng_range(rng, 12U), total - offset);
        const char* ins = target->items[rng_range(rng, target->count)];
        edits[made] = (SynEdit){ .pos = offset, .del = del, .ins = slice_from_cstr(ins) };
        made += 1U;
        offset += del;
    }
    if (made == 0U) {
        return;
    }
    u64 shift = 0U;
    SynEdit current[4];
    for (u64 index = 0U; index < made; index += 1U) {
        current[index] = edits[index];
        current[index].pos = edits[index].pos + shift;
        shift += edits[index].ins.len;
        shift -= edits[index].del;
    }
    syn_apply_multi(fx, current, made);
}

/**
 * verify that collected syntax spans over a random line window are ordered and bounded.
 *
 * @param fx syntax fixture under test
 * @param ref full reference lex result
 * @param rng non-null generator state
 */
static void check_window_sane(SynFx* fx, const RefLex* ref, u64* rng) {
    u64 lines = ref_line_count(ref);
    u64 first = rng_range(rng, lines);
    u64 last = min_u64(lines, first + 1U + rng_range(rng, 60U));
    u64 top = ref_lines(ref)[first].start;
    u64 total = buffer_total_bytes(fx->buf);
    u64 bound = total + 1U;
    if (last < lines) {
        bound = ref_lines(ref)[last].start;
    }
    if (syntax_is_clean(fx->cache)) {
        syn_check_window(fx, ref, top, bound);
        return;
    }
    const SyntaxSpan* spans = nullptr;
    u64 count = 0U;
    SyntaxRangeSpec range = { .top = top, .bound = bound };
    TEST_ASSERT(syntax_collect(fx->cache, fx->buf, range, &spans, &count) == STATUS_OK);
    u64 prev_end = top;
    for (u64 index = 0U; index < count; index += 1U) {
        TEST_ASSERT(spans[index].start >= prev_end);
        TEST_ASSERT(spans[index].start < spans[index].end);
        TEST_ASSERT(spans[index].end <= total);
        prev_end = spans[index].end;
    }
}

/**
 * run one syntax incremental lexer fuzz seed for target language.
 *
 * @param target language snippet table
 * @param seed seed identifier
 * @param pieces initial snippet count
 */
static void run_seed(const FuzzTarget* target, u64 seed, u32 pieces) {
    u64 rng = seed * 0x1234567ULL + 99U + static_cast(u64, target->kind) * 0x9E3779B1ULL;
    ByteBuffer* initial = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &initial) == STATUS_OK);
    random_text(target, &rng, pieces, initial);
    SynFx fx = { 0 };
    syn_fx_init(&fx, target->kind, reinterpret_cast(const char*, byte_buffer_data(initial)));
    byte_buffer_destroy(initial);
    for (u32 op = 0U; op < FUZZ_OPS; op += 1U) {
        switch (rng_range(&rng, 10U)) {
        case 0:
        case 1:
        case 2:
            random_edit(target, &fx, &rng);
            break;
        case 3:
            random_multi_edit(target, &fx, &rng);
            break;
        case 4: {
            u64 steps = 1U + rng_range(&rng, 3U);
            for (u64 index = 0U; index < steps; index += 1U) {
                static_cast(void, syn_history(&fx, false));
            }
            break;
        }
        case 5: {
            u64 steps = 1U + rng_range(&rng, 3U);
            for (u64 index = 0U; index < steps; index += 1U) {
                static_cast(void, syn_history(&fx, true));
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
        SyntaxBudget budget = { .max_lines = 1U + rng_range(&rng, 40U), .deadline_ns = 0U };
        u64 advances = rng_range(&rng, 4U);
        for (u64 index = 0U; index < advances; index += 1U) {
            TEST_ASSERT(syntax_advance(fx.cache, fx.buf, budget) == STATUS_OK);
        }
        if (op % FULL_CHECK_EVERY == FULL_CHECK_EVERY - 1U) {
            syn_check_clean(&fx, 1U + rng_range(&rng, 9U));
            continue;
        }
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &text) == STATUS_OK);
        syn_read_all(&fx, text);
        RefLex ref = { 0 };
        ref_lex(target->kind, byte_buffer_data(text), byte_buffer_length(text), &ref);
        syn_check_exact_checkpoints(&fx, &ref);
        check_window_sane(&fx, &ref, &rng);
        ref_destroy(&ref);
        byte_buffer_destroy(text);
    }
    syn_check_clean(&fx, 1U);
    syn_fx_destroy(&fx);
}

/**
 * execute syntax lexer fuzzing across every supported language target and seed.
 *
 * @return exit status code
 */
int main(void) {
    for (u32 target_idx = 0U; target_idx < TARGET_COUNT; target_idx += 1U) {
        for (u64 seed = 1U; seed <= FUZZ_SEEDS; seed += 1U) {
            run_seed(&TARGETS[target_idx], seed, 20U + static_cast(u32, seed) * 40U);
        }
        run_seed(&TARGETS[target_idx], 100U, 4000U);
    }
    fprintf(stdout, "fuzz_syntax ok\n");
    return 0;
}
