/*
 * author: Walter Linhares
 * created: 2026-11-16
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "syntax/lex.h"
#include "lex_c.h"
#include "state_table.h"
#include "syntax_internal.h"
#include "contract_test_util.h"
#include "syntax/syntax.h"
#include "editor_test_util.h"
#include "lex_test_util.h"
#include "syntax_test_util.h"
#include "test_harness.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint32_t BIG_LINES = 20000;

static void test_state_table_interning(void) {
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(allocator_heap(), &table) == STATUS_OK);
    LineState empty = { .raw = 7 };
    TEST_ASSERT(state_table_intern(table, slice_empty(), &empty) == STATUS_OK);
    TEST_ASSERT(line_state_eq(empty, LINE_STATE_DEFAULT));
    TEST_ASSERT(state_table_get(table, empty).len == 0);

    LineState a1 = LINE_STATE_DEFAULT;
    LineState a2 = LINE_STATE_DEFAULT;
    LineState b = LINE_STATE_DEFAULT;
    TEST_ASSERT(state_table_intern(table, slice_from_cstr("alpha"), &a1) == STATUS_OK);
    TEST_ASSERT(state_table_intern(table, slice_from_cstr("beta"), &b) == STATUS_OK);
    TEST_ASSERT(state_table_intern(table, slice_from_cstr("alpha"), &a2) == STATUS_OK);
    TEST_ASSERT(a1.raw != 0 && b.raw != 0);
    TEST_ASSERT(line_state_eq(a1, a2));
    TEST_ASSERT(!line_state_eq(a1, b));
    TEST_ASSERT(state_table_count(table) == 2);
    TEST_ASSERT(slice_eq(state_table_get(table, a1), slice_from_cstr("alpha")));
    TEST_ASSERT(slice_eq(state_table_get(table, b), slice_from_cstr("beta")));

    uint8_t nul_a[] = { 'x', 0, 'y' };
    uint8_t nul_b[] = { 'x', 0, 'z' };
    LineState na = LINE_STATE_DEFAULT;
    LineState nb = LINE_STATE_DEFAULT;
    TEST_ASSERT(state_table_intern(table, slice_from_parts(nul_a, 3), &na) == STATUS_OK);
    TEST_ASSERT(state_table_intern(table, slice_from_parts(nul_b, 3), &nb) == STATUS_OK);
    TEST_ASSERT(!line_state_eq(na, nb));
    syntax_state_table_destroy(table);
}

static void test_state_table_growth_and_limits(void) {
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(allocator_heap(), &table) == STATUS_OK);
    LineState first[2000];
    for (uint32_t i = 0; i < 2000U; i += 1U) {
        char text[24];
        int32_t len = snprintf(text, sizeof(text), "record-%u", i);
        TEST_ASSERT(len > 0);
        TEST_ASSERT(
            state_table_intern(
                table, slice_from_parts((const uint8_t*)text, (uint64_t)len), &first[i]
            )
            == STATUS_OK
        );
    }
    TEST_ASSERT(state_table_count(table) == 2000);
    for (uint32_t i = 0; i < 2000U; i += 1U) {
        char text[24];
        int32_t len = snprintf(text, sizeof(text), "record-%u", i);
        LineState again = LINE_STATE_DEFAULT;
        TEST_ASSERT(
            state_table_intern(table, slice_from_parts((const uint8_t*)text, (uint64_t)len), &again)
            == STATUS_OK
        );
        TEST_ASSERT(line_state_eq(again, first[i]));
        TEST_ASSERT(slice_eq(
            state_table_get(table, again), slice_from_parts((const uint8_t*)text, (uint64_t)len)
        ));
    }
    uint8_t too_long[STATE_RECORD_MAX + 1U];
    core_memset(too_long, 'q', sizeof(too_long));
    LineState over = { .raw = 9 };
    TEST_ASSERT(
        state_table_intern(table, slice_from_parts(too_long, sizeof(too_long)), &over)
        == STATUS_ERR_OVERFLOW
    );
    TEST_ASSERT(line_state_eq(over, LINE_STATE_DEFAULT));
    state_table_clear(table);
    TEST_ASSERT(state_table_count(table) == 0);
    LineState fresh = LINE_STATE_DEFAULT;
    TEST_ASSERT(state_table_intern(table, slice_from_cstr("record-5"), &fresh) == STATUS_OK);
    TEST_ASSERT(fresh.raw == 1);
    syntax_state_table_destroy(table);
}

static void test_lexer_detection_and_names(void) {
    TEST_ASSERT(lexer_detect(slice_from_cstr("main.c"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("/a/b/x.h"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("x.cc"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("x.cpp"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("x.cxx"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("x.hpp"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("x.hh"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(slice_from_cstr("x.txt"), slice_empty()) == LEXER_PLAIN);
    TEST_ASSERT(lexer_detect(slice_from_cstr("Makefile"), slice_empty()) == LEXER_MAKEFILE);
    TEST_ASSERT(lexer_detect(slice_from_cstr("LICENSE"), slice_empty()) == LEXER_PLAIN);
    TEST_ASSERT(lexer_detect(slice_from_cstr(".c"), slice_empty()) == LEXER_PLAIN);
    TEST_ASSERT(lexer_detect(slice_from_cstr("dir.c/readme"), slice_empty()) == LEXER_PLAIN);
    TEST_ASSERT(lexer_detect(slice_empty(), slice_empty()) == LEXER_PLAIN);
    LexerKind kind = LEXER_PLAIN;
    TEST_ASSERT(lexer_from_name(slice_from_cstr("c"), &kind) && kind == LEXER_C);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("cpp"), &kind) && kind == LEXER_C);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("plain"), &kind) && kind == LEXER_PLAIN);
    TEST_ASSERT(!lexer_from_name(slice_from_cstr("cobol"), &kind));
}

static void test_c_words(void) {
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("alignas")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("while")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("constexpr")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("static_assert")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("namespace")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("_Thread_local")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("__typeof__")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("_Alignas")) == TOKEN_KEYWORD);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("char")) == TOKEN_TYPE);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("void")) == TOKEN_TYPE);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("unsigned")) == TOKEN_TYPE);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("char32_t")) == TOKEN_TYPE);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("__int128")) == TOKEN_TYPE);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("true")) == TOKEN_CONSTANT);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("nullptr")) == TOKEN_CONSTANT);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("NULL")) == TOKEN_CONSTANT);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("whil")) == TOKEN_PLAIN);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("whilee")) == TOKEN_PLAIN);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("a")) == TOKEN_PLAIN);
    TEST_ASSERT(lex_c_word_kind(slice_from_cstr("zzz")) == TOKEN_PLAIN);
    TEST_ASSERT(lex_c_word_kind(slice_empty()) == TOKEN_PLAIN);
}

static void test_c_basic_tokens(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "int main(void) { return 0; }", "T0-3 F4-8 T9-13 K17-23 N24-25");
    EXPECT_LINE(&fx, "if (x) foo(1);", "K0-2 F7-10 N11-12");
    EXPECT_LINE(&fx, "NULL", "X0-4");
    EXPECT_LINE(&fx, "MAX_LEN", "X0-7");
    EXPECT_LINE(&fx, "A", "");
    EXPECT_LINE(&fx, "foo (1)", "F0-3 N5-6");
    EXPECT_LINE(&fx, "size_t x", "T0-6");
    EXPECT_LINE(&fx, "a_t", "T0-3");
    EXPECT_LINE(&fx, "a->b += 1", "O1-3 O5-7 N8-9");
    EXPECT_LINE(&fx, "x = a ? b : c;", "O2-3 O6-7 O10-11");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "   \t ", "");
    EXPECT_LINE(&fx, "template<typename T>", "K0-8 O8-9 K9-17 O19-20");
    EXPECT_LINE(&fx, "uint32_t(3)", "T0-8 N9-10");
    EXPECT_LINE(&fx, "sizeof(int)", "K0-6 T7-10");
    EXPECT_LINE(&fx, "nullptr", "X0-7");
    EXPECT_LINE(&fx, "$id _x9", "");
    lexfx_destroy(&fx);
}

static void test_c_numbers(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(
        &fx, "0x1F 0b101 1'000 3.14e-2f 1e+5 .5 42ull",
        "N0-4 N5-10 N11-16 N17-25 N26-30 N31-33 N34-39"
    );
    EXPECT_LINE(&fx, "0x1.8p+3 0XFFu 077 1'0.0'1", "N0-8 N9-14 N15-18 N19-26");
    EXPECT_LINE(&fx, "a[0].b", "N2-3");
    EXPECT_LINE(&fx, "x = 5'", "O2-3 N4-5 S5-6");
    lexfx_destroy(&fx);
}

static void test_c_strings_and_chars(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "\"a\\\"b\" 'c' L\"w\" u8\"x\"", "S0-6 S7-10 S11-15 S16-21");
    EXPECT_LINE(&fx, "'\\'' '\\\\' U'y' u\"z\"", "S0-4 S5-9 S10-14 S15-19");
    EXPECT_LINE(&fx, "\"unterminated", "S0-13");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "x = \"a // not comment\" + 1", "O2-3 S4-22 O23-24 N25-26");
    EXPECT_LINE(&fx, "\"\" ''", "S0-2 S3-5");
    lexfx_destroy(&fx);
}

static void test_c_comments(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "x // c", "C2-6");
    EXPECT_LINE(&fx, "/* a */ y", "C0-7");
    EXPECT_LINE(&fx, "a /* b */ c /* d */ e", "C2-9 C12-19");
    EXPECT_LINE(&fx, "/**/ /*/ x */", "C0-4 C5-13");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "x /* // */ y", "C2-10");
    EXPECT_LINE(&fx, "// /* not block", "C0-15");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    lexfx_destroy(&fx);
}

static void test_c_block_comment_spans_lines(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "a /* start", "C2-10");
    LineState inside = fx.state;
    TEST_ASSERT(!line_state_eq(inside, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "middle int x", "C0-12");
    TEST_ASSERT(line_state_eq(fx.state, inside));
    EXPECT_LINE(&fx, "", "");
    TEST_ASSERT(line_state_eq(fx.state, inside));
    EXPECT_LINE(&fx, "end */ b()", "C0-6 F7-8");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "/* open */ /* again", "C0-10 C11-19");
    TEST_ASSERT(line_state_eq(fx.state, inside));
    lexfx_destroy(&fx);
}

static void test_c_raw_strings(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "R\"(a)\" + 1", "S0-6 O7-8 N9-10");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "x = R\"x(hello", "O2-3 S4-13");
    LineState raw_x = fx.state;
    TEST_ASSERT(!line_state_eq(raw_x, LINE_STATE_DEFAULT));
    uint32_t records = state_table_count(fx.table);
    EXPECT_LINE(&fx, "stuff )y\" )x\" tail", "S0-13");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));

    fx.state = LINE_STATE_DEFAULT;
    EXPECT_LINE(&fx, "u8R\"x(again", "S0-11");
    TEST_ASSERT(line_state_eq(fx.state, raw_x));
    TEST_ASSERT(state_table_count(fx.table) == records);
    EXPECT_LINE(&fx, "// not a comment here", "S0-21");
    TEST_ASSERT(line_state_eq(fx.state, raw_x));

    fx.state = LINE_STATE_DEFAULT;
    EXPECT_LINE(&fx, "R\"long_delim(open", "S0-17");
    LineState raw_long = fx.state;
    TEST_ASSERT(!line_state_eq(raw_long, raw_x));
    EXPECT_LINE(&fx, ")x\" still inside", "S0-16");
    TEST_ASSERT(line_state_eq(fx.state, raw_long));
    EXPECT_LINE(&fx, ")long_delim\" out", "S0-12");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));

    EXPECT_LINE(&fx, "R\"a b(x\"", "S0-8");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "R\"0123456789abcdefg(x", "S0-21");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    lexfx_destroy(&fx);
}

static void test_c_preprocessor_and_continuations(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "#include <stdio.h>", "K0-8 S9-18");
    EXPECT_LINE(&fx, "#include \"a.h\"", "K0-8 S9-14");
    EXPECT_LINE(&fx, "# define X 1", "K0-8 N11-12");
    EXPECT_LINE(&fx, "  #if defined(A) && B", "K2-5 K6-13 O17-19");
    EXPECT_LINE(&fx, "x # y", "O2-3");
    EXPECT_LINE(&fx, "#", "K0-1");
    EXPECT_LINE(&fx, "#include <broken", "K0-8 O9-10");

    EXPECT_LINE(&fx, "#define A \\", "K0-7");
    LineState cont = fx.state;
    TEST_ASSERT(!line_state_eq(cont, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "  #x \\", "O2-3");
    TEST_ASSERT(line_state_eq(fx.state, cont));
    EXPECT_LINE(&fx, "  #x", "O2-3");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "  #define B", "K2-9");

    EXPECT_LINE(&fx, "// comment \\", "C0-12");
    TEST_ASSERT(!line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "int still comment", "C0-17");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "int x", "T0-3");

    EXPECT_LINE(&fx, "\"abc \\", "S0-6");
    TEST_ASSERT(!line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "def\" x", "S0-4");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));

    EXPECT_LINE(&fx, "#define C /* open", "K0-7 C10-17");
    LineState block_in_directive = fx.state;
    TEST_ASSERT(!line_state_eq(block_in_directive, cont));
    EXPECT_LINE(&fx, "close */ #x", "C0-8 O9-10");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    lexfx_destroy(&fx);
}

static void test_c_crlf_and_binary(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_C);
    EXPECT_LINE(&fx, "int x; // c\r", "T0-3 C7-12");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "#define A \\\r", "K0-7");
    TEST_ASSERT(!line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "x\r", "");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));
    EXPECT_LINE(&fx, "/* a\r", "C0-5");
    EXPECT_LINE(&fx, "b */\r", "C0-4");
    TEST_ASSERT(line_state_eq(fx.state, LINE_STATE_DEFAULT));

    const uint8_t junk[] = { 0xFF, 0xFE, ' ', 'x', ' ', '"',  0x80, '"', ' ',
                             0xC3, 0xA9, '=', ' ', '1', 0x00, 0x01, '/', '*' };
    const char* got = lexfx_line_bytes(&fx, slice_from_parts(junk, sizeof(junk)));
    TEST_ASSERT(got[0] != 0);
    TEST_ASSERT(!line_state_eq(fx.state, LINE_STATE_DEFAULT));
    lexfx_destroy(&fx);
}

static void test_c_spans_never_split_multibyte(void) {
    const char* text =
        "\xC3\xA9 = \"\xC3\xBC\" /* \xC3\xB1 */ \xE5\xA4\x89\xE6\x95\xB0(1) '\xF0\x9F\x98\x80'";
    ByteSlice line = slice_from_cstr(text);
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(allocator_heap(), &table) == STATUS_OK);
    TokenSpan spans[64];
    LexOut out = { .spans = spans, .cap = 64 };
    TEST_ASSERT(lex_line(LEXER_C, table, LINE_STATE_DEFAULT, line, &out) == STATUS_OK);
    TEST_ASSERT(out.count > 0);
    for (uint32_t i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(spans[i].start == 0 || (line.ptr[spans[i].start] & 0xC0U) != 0x80U);
        TEST_ASSERT(spans[i].end >= line.len || (line.ptr[spans[i].end] & 0xC0U) != 0x80U);
    }
    syntax_state_table_destroy(table);
}

static void test_c_span_capacity_is_bounded(void) {
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(allocator_heap(), &table) == STATUS_OK);
    uint8_t line[200];
    for (uint32_t i = 0; i < sizeof(line); i += 1U) {
        line[i] = i % 2U == 0 ? '1' : ' ';
    }
    TokenSpan spans[4];
    LexOut out = { .spans = spans, .cap = 4 };
    TEST_ASSERT(
        lex_line(LEXER_C, table, LINE_STATE_DEFAULT, slice_from_parts(line, sizeof(line)), &out)
        == STATUS_OK
    );
    TEST_ASSERT(out.count == 4);
    syntax_state_table_destroy(table);
}

static void append_lines(ByteBuffer* text, uint32_t count, const char* format) {
    for (uint32_t i = 0; i < count; i += 1U) {
        char num[16];
        int32_t num_len = snprintf(num, sizeof(num), "%u", i);
        TEST_ASSERT(num_len > 0);
        ByteSlice num_slice = slice_from_parts((const u8*)num, (uint64_t)num_len);
        const char* cur = format;
        for (;;) {
            const char* ph = strstr(cur, "%u");
            if (ph == nullptr) {
                TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(cur)) == STATUS_OK);
                break;
            }
            ByteSlice prefix = slice_from_parts((const u8*)cur, (uint64_t)(ph - cur));
            TEST_ASSERT(byte_buffer_append(text, prefix) == STATUS_OK);
            TEST_ASSERT(byte_buffer_append(text, num_slice) == STATUS_OK);
            cur = ph + 2;
        }
    }
}

static void fx_init_lines(SynFx* fx, uint32_t count, const char* format) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    append_lines(text, count, format);
    TEST_ASSERT(byte_buffer_append(text, slice_from_parts((const u8*)"", 1)) == STATUS_OK);
    syn_fx_init(fx, LEXER_C, (const char*)byte_buffer_data(text));
    byte_buffer_destroy(text);
}

static uint64_t line_start_of(const SynFx* fx, uint64_t line) {
    uint64_t start = 0;
    TEST_ASSERT(buffer_line_start(fx->buf, line, &start) == STATUS_OK);
    return start;
}

static uint64_t cp_total(const SynFx* fx) {
    return syntax_cache_checkpoint_count(fx->cache);
}

static SyntaxCheckpoint cp_at(const SynFx* fx, uint64_t i) {
    return syntax_cache_checkpoint_at(fx->cache, i);
}

static void test_engine_matches_reference_on_mixed_text(void) {
    const char* text = "#include <stdio.h>\n"
                       "#define M(x) \\\n"
                       "    ((x) + 1)\n"
                       "/* block\n"
                       "   comment */ int a = 0x1F;\n"
                       "const char* s = R\"d(raw\n"
                       "text)\" \"d\" + 1;\n"
                       "// line \\\n"
                       "continued\n"
                       "static inline void f(void) { return; }\r\n"
                       "last line no newline";
    SynFx fx = { 0 };
    syn_fx_init(&fx, LEXER_C, text);
    syn_check_clean(&fx, 1);
    syn_fx_destroy(&fx);
}

static void test_engine_edge_texts(void) {
    const char* texts[] = { "", "int x", "int x\n", "\n\n", "\n", "/*", "/*\n", "R\"(\n" };
    for (uint32_t i = 0; i < 8U; i += 1U) {
        SynFx fx = { 0 };
        syn_fx_init(&fx, LEXER_C, texts[i]);
        syn_check_clean(&fx, 1);
        syn_fx_destroy(&fx);
    }
}

static void test_engine_plain_kind_is_inert(void) {
    SynFx fx = { 0 };
    syn_fx_init(&fx, LEXER_PLAIN, "int x; /* c */\n");
    TEST_ASSERT(syntax_is_clean(fx.cache));
    syntax_want_all(fx.cache);
    TEST_ASSERT(!syntax_has_work(fx.cache));
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 7;
    TEST_ASSERT(
        syntax_collect(fx.cache, fx.buf, (SyntaxRangeSpec){ .top = 0, .bound = 10 }, &spans, &count)
        == STATUS_OK
    );
    TEST_ASSERT(count == 0);
    syn_apply(&fx, 0, 0, "x");
    TEST_ASSERT(syntax_is_clean(fx.cache));
    syn_fx_destroy(&fx);
}

static void test_engine_checkpoints_every_64_lines(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 1000, "int a%u = %u;\n");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) == 1001);
    TEST_ASSERT(cp_total(&fx) == 15);
    for (uint64_t i = 0; i < cp_total(&fx); i += 1U) {
        TEST_ASSERT(cp_at(&fx, i).byte == line_start_of(&fx, (i + 1U) * SYNTAX_CHECKPOINT_LINES));
        TEST_ASSERT(line_state_eq(cp_at(&fx, i).state, LINE_STATE_DEFAULT));
    }
    syn_check_against_reference(&fx, 17);
    syn_fx_destroy(&fx);
}

static void test_engine_lazy_lex_covers_only_requested_lines(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 1000, "int a%u = %u;\n");
    syntax_want(fx.cache, line_start_of(&fx, 200));
    SyntaxBudget unlimited = { .max_lines = SYNTAX_LINES_UNLIMITED, .deadline_ns = 0 };
    TEST_ASSERT(syntax_has_work(fx.cache));
    TEST_ASSERT(syntax_advance(fx.cache, fx.buf, unlimited) == STATUS_OK);
    TEST_ASSERT(!syntax_has_work(fx.cache));
    TEST_ASSERT(!syntax_is_clean(fx.cache));
    TEST_ASSERT(
        syntax_cache_lines_lexed(fx.cache) >= 200 && syntax_cache_lines_lexed(fx.cache) <= 205
    );
    TEST_ASSERT(cp_total(&fx) >= 3);
    syn_check_clean(&fx, 25);
    syn_fx_destroy(&fx);
}

static void test_engine_budget_steps_make_progress(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 500, "int a%u = %u;\n");
    syntax_want_all(fx.cache);
    SyntaxBudget tiny = { .max_lines = 1, .deadline_ns = 0 };
    uint32_t steps = 0;
    while (!syntax_is_clean(fx.cache)) {
        TEST_ASSERT(syntax_advance(fx.cache, fx.buf, tiny) == STATUS_OK);
        steps += 1U;
        TEST_ASSERT(steps < 5000);
    }
    TEST_ASSERT(steps >= 400);
    syn_check_against_reference(&fx, 13);
    syn_fx_destroy(&fx);
}

static void test_engine_convergence_stops_at_next_checkpoint(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 1000, "int a%u = %u;\n");
    syn_finish(&fx);
    uint64_t before = syntax_cache_lines_lexed(fx.cache);
    uint64_t at = line_start_of(&fx, 300) + 4;
    syn_apply(&fx, at, 0, "zz");
    TEST_ASSERT(syntax_has_work(fx.cache));
    syn_finish(&fx);
    uint64_t relexed = syntax_cache_lines_lexed(fx.cache) - before;
    TEST_ASSERT(relexed >= 1);
    TEST_ASSERT(relexed <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 29);

    before = syntax_cache_lines_lexed(fx.cache);
    syn_apply(&fx, line_start_of(&fx, 10), 0, "/* tame */ ");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 29);
    syn_fx_destroy(&fx);
}

static void test_engine_checkpoints_shift_with_line_delta(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 400, "int a%u = %u;\n");
    syn_finish(&fx);
    uint64_t count = cp_total(&fx);
    uint64_t old_bytes[8];
    TEST_ASSERT(count >= 6 && count <= 8);
    for (uint64_t i = 0; i < count; i += 1U) {
        old_bytes[i] = cp_at(&fx, i).byte;
    }
    syn_apply(&fx, 0, 0, "int p;\nint q;\nint r;\n");
    TEST_ASSERT(cp_total(&fx) == count);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(cp_at(&fx, i).byte == old_bytes[i] + 21U);
    }
    TEST_ASSERT(syntax_cache_dirty(fx.cache) == 0);
    syn_check_clean(&fx, 31);

    uint64_t cut_from = line_start_of(&fx, 100);
    uint64_t cut_to = line_start_of(&fx, 150);
    uint64_t kept_before = cp_total(&fx);
    syn_apply(&fx, cut_from, cut_to - cut_from, "");
    TEST_ASSERT(cp_total(&fx) < kept_before);
    TEST_ASSERT(syntax_cache_dirty(fx.cache) == cut_from);
    syn_check_clean(&fx, 31);
    syn_fx_destroy(&fx);
}

static void test_engine_edit_merging_lines_drops_checkpoint(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 200, "int a%u = %u;\n");
    syn_finish(&fx);
    uint64_t second_cp = cp_at(&fx, 1).byte;
    syn_apply(&fx, second_cp - 1U, 1, "");
    for (uint64_t i = 0; i < cp_total(&fx); i += 1U) {
        TEST_ASSERT(cp_at(&fx, i).byte != second_cp - 1U);
    }
    syn_check_clean(&fx, 7);
    syn_fx_destroy(&fx);
}

static void test_engine_comment_opened_at_top_of_large_buffer(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, BIG_LINES, "int value%u = %u; // note\n");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) == BIG_LINES + 1U);
    uint64_t checkpoints = cp_total(&fx);
    TEST_ASSERT(checkpoints == (BIG_LINES - 1U) / SYNTAX_CHECKPOINT_LINES);

    syn_apply(&fx, 0, 0, "/*\n");
    TEST_ASSERT(syntax_has_work(fx.cache));
    TEST_ASSERT(!syntax_is_clean(fx.cache));
    uint64_t before = syntax_cache_lines_lexed(fx.cache);
    SyntaxBudget step = { .max_lines = 500, .deadline_ns = 0 };
    uint32_t steps = 0;
    while (!syntax_is_clean(fx.cache)) {
        TEST_ASSERT(syntax_advance(fx.cache, fx.buf, step) == STATUS_OK);
        steps += 1U;
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
        syn_read_all(&fx, text);
        RefLex ref = { 0 };
        ref_lex(LEXER_C, byte_buffer_data(text), byte_buffer_length(text), &ref);
        syn_check_exact_checkpoints(&fx, &ref);
        ref_destroy(&ref);
        byte_buffer_destroy(text);
        TEST_ASSERT(steps < 1000);
    }
    TEST_ASSERT(steps >= BIG_LINES / 500U);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) - before >= BIG_LINES);
    syn_check_against_reference(&fx, 997);

    syn_apply(&fx, 0, 3, "");
    syn_finish(&fx);
    syn_check_against_reference(&fx, 997);
    syn_fx_destroy(&fx);
}

static void test_engine_stale_viewport_still_renders(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 3000, "int value%u = %u;\n");
    syn_finish(&fx);
    syn_apply(&fx, 0, 0, "/*\n");
    uint64_t top = line_start_of(&fx, 2000);
    uint64_t bound = line_start_of(&fx, 2030);
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 0;
    TEST_ASSERT(
        syntax_collect(
            fx.cache, fx.buf, (SyntaxRangeSpec){ .top = top, .bound = bound }, &spans, &count
        )
        == STATUS_OK
    );
    TEST_ASSERT(count > 0);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(spans[i].start >= top && spans[i].end <= bound);
        TEST_ASSERT(spans[i].start < spans[i].end);
        TEST_ASSERT(spans[i].kind != TOKEN_COMMENT);
    }
    syn_finish(&fx);
    TEST_ASSERT(
        syntax_collect(
            fx.cache, fx.buf, (SyntaxRangeSpec){ .top = top, .bound = bound }, &spans, &count
        )
        == STATUS_OK
    );
    TEST_ASSERT(count == 30);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(spans[i].kind == TOKEN_COMMENT);
    }
    syn_fx_destroy(&fx);
}

static void test_engine_viewport_far_from_checkpoints_is_unstyled(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 3000, "int value%u = %u;\n");
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 1;
    TEST_ASSERT(
        syntax_collect(
            fx.cache, fx.buf,
            (SyntaxRangeSpec){ .top = line_start_of(&fx, 2500), .bound = line_start_of(&fx, 2510) },
            &spans, &count
        )
        == STATUS_OK
    );
    TEST_ASSERT(count == 0);
    syn_fx_destroy(&fx);
}

static void test_engine_undo_redo_keep_states_correct(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 600, "int a%u = %u;\n");
    syn_finish(&fx);
    syn_apply(&fx, line_start_of(&fx, 5), 0, "/* open\n");
    syn_apply(&fx, line_start_of(&fx, 400), 0, "close */\n");
    syn_apply(&fx, line_start_of(&fx, 450), 0, "/*\n");
    syn_check_clean(&fx, 23);

    for (uint32_t i = 0; i < 3U; i += 1U) {
        TEST_ASSERT(syn_history(&fx, false));
        syn_check_clean(&fx, 23);
    }
    TEST_ASSERT(buffer_total_bytes(fx.buf) > 0);
    TEST_ASSERT(syn_history(&fx, false));
    syn_check_clean(&fx, 23);
    TEST_ASSERT(buffer_total_bytes(fx.buf) == 0);
    TEST_ASSERT(!syn_history(&fx, false));

    for (uint32_t i = 0; i < 4U; i += 1U) {
        TEST_ASSERT(syn_history(&fx, true));
        syn_check_clean(&fx, 23);
    }
    TEST_ASSERT(!syn_history(&fx, true));

    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syn_history(&fx, true));
    syn_check_clean(&fx, 23);
    syn_fx_destroy(&fx);
}

static void test_engine_undo_before_relex_finishes(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 2000, "int a%u = %u;\n");
    syn_finish(&fx);
    syn_apply(&fx, 0, 0, "/*\n");
    SyntaxBudget step = { .max_lines = 300, .deadline_ns = 0 };
    syntax_want_all(fx.cache);
    TEST_ASSERT(syntax_advance(fx.cache, fx.buf, step) == STATUS_OK);
    TEST_ASSERT(!syntax_is_clean(fx.cache));
    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syntax_advance(fx.cache, fx.buf, step) == STATUS_OK);
    syn_check_clean(&fx, 41);
    TEST_ASSERT(syn_history(&fx, true));
    TEST_ASSERT(syntax_advance(fx.cache, fx.buf, step) == STATUS_OK);
    syn_apply(&fx, line_start_of(&fx, 1500), 0, "*/\n");
    syn_check_clean(&fx, 41);
    syn_fx_destroy(&fx);
}

static void test_engine_multi_change_sets(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 500, "int a%u = %u;\n");
    syn_finish(&fx);
    SynEdit edits[3] = {
        { .pos = line_start_of(&fx, 20), .del = 0, .ins = slice_from_cstr("/*") },
        { .pos = line_start_of(&fx, 200) + 3U, .del = 0, .ins = slice_from_cstr("*/") },
        { .pos = line_start_of(&fx, 300), .del = 4, .ins = slice_from_cstr("x\ny\n") },
    };
    syn_apply_multi(&fx, edits, 3);
    syn_check_clean(&fx, 19);
    TEST_ASSERT(syn_history(&fx, false));
    syn_check_clean(&fx, 19);
    TEST_ASSERT(syn_history(&fx, true));
    syn_check_clean(&fx, 19);
    syn_fx_destroy(&fx);
}

static void test_engine_dirty_edits_accumulate(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 1500, "int a%u = %u;\n");
    syn_finish(&fx);
    SyntaxBudget step = { .max_lines = 100, .deadline_ns = 0 };
    syn_apply(&fx, line_start_of(&fx, 100), 0, "/*\n");
    syntax_want_all(fx.cache);
    TEST_ASSERT(syntax_advance(fx.cache, fx.buf, step) == STATUS_OK);
    syn_apply(&fx, line_start_of(&fx, 900), 0, "*/\n");
    TEST_ASSERT(syntax_advance(fx.cache, fx.buf, step) == STATUS_OK);
    syn_apply(&fx, line_start_of(&fx, 50), 0, "x");
    syn_apply(&fx, line_start_of(&fx, 1200), 0, "/*\n");
    syn_check_clean(&fx, 37);
    syn_fx_destroy(&fx);
}

static void test_engine_long_lines(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("/* open ")) == STATUS_OK);
    for (uint32_t i = 0; i < 20000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("a ")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("*/ int x;\nint y;\n\"")) == STATUS_OK);
    for (uint32_t i = 0; i < 9000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\xC3\xA9")) == STATUS_OK);
    }
    TEST_ASSERT(
        byte_buffer_append(text, slice_from_parts((const u8*)"\"\nint z;", 9)) == STATUS_OK
    );
    SynFx fx = { 0 };
    syn_fx_init(&fx, LEXER_C, (const char*)byte_buffer_data(text));
    syn_check_clean(&fx, 1);
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 0;
    TEST_ASSERT(
        syntax_collect(
            fx.cache, fx.buf,
            (SyntaxRangeSpec){ .top = 0, .bound = buffer_total_bytes(fx.buf) + 1U }, &spans, &count
        )
        == STATUS_OK
    );
    TEST_ASSERT(count > 0);
    TEST_ASSERT(spans[0].kind == TOKEN_COMMENT && spans[0].end == LEX_LINE_MAX);
    for (uint64_t i = 0; i < count; i += 1U) {
        uint8_t next = 0;
        if (spans[i].end < buffer_total_bytes(fx.buf)) {
            TEST_ASSERT(buffer_read(fx.buf, spans[i].end, 1, &next) == STATUS_OK);
            TEST_ASSERT((next & 0xC0U) != 0x80U);
        }
    }
    syn_fx_destroy(&fx);
    byte_buffer_destroy(text);
}

static void test_engine_reset_and_kind_change(void) {
    SynFx fx = { 0 };
    fx_init_lines(&fx, 300, "int a%u = %u;\n");
    syn_finish(&fx);
    TEST_ASSERT(cp_total(&fx) > 0);
    syntax_cache_reset(fx.cache);
    TEST_ASSERT(cp_total(&fx) == 0);
    TEST_ASSERT(state_table_count(syntax_cache_state_table(fx.cache)) == 0);
    TEST_ASSERT(!syntax_is_clean(fx.cache));
    syn_check_clean(&fx, 11);
    syntax_cache_set_kind(fx.cache, LEXER_PLAIN);
    TEST_ASSERT(syntax_is_clean(fx.cache));
    syntax_cache_set_kind(fx.cache, LEXER_C);
    TEST_ASSERT(!syntax_is_clean(fx.cache));
    syn_check_clean(&fx, 11);
    syn_fx_destroy(&fx);
}

static void test_engine_raw_string_states_use_the_intern_table(void) {
    SynFx fx = { 0 };
    syn_fx_init(
        &fx, LEXER_C, "R\"a(one\ntwo)a\"\nR\"b(three\nfour)b\"\nR\"a(five\nsix)a\"\nint x;\n"
    );
    syn_finish(&fx);
    TEST_ASSERT(state_table_count(syntax_cache_state_table(fx.cache)) == 2);
    syn_check_against_reference(&fx, 1);
    syn_fx_destroy(&fx);
}

static void make_c_fixture(Fx* fx, const char* text) {
    fx_init_sized(fx, text, 8, 40);
    syntax_cache_set_kind(fx_slot(fx)->syntax, LEXER_C);
}

static void test_two_views_share_one_cache(void) {
    Fx fx = { 0 };
    make_c_fixture(&fx, "int a;\nint b;\nint c;\n");
    ViewId first = session_focus(fx.ws->session);
    ViewId second = VIEW_NULL;
    TEST_ASSERT(ws_split(fx.ws, first, SPLIT_VERTICAL, fx_view(&fx)->buffer, &second) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(ws_view(fx.ws, first)->buffer, ws_view(fx.ws, second)->buffer));
    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    ws_focus_view(fx.ws, first);
    fx_render(&fx);
    BufferSlot* slot = fx_slot(&fx);
    uint64_t lexed = syntax_cache_lines_lexed(slot->syntax);
    TEST_ASSERT(lexed > 0);
    TEST_ASSERT(!syntax_has_work(slot->syntax));
    fx_render(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(slot->syntax) == lexed);

    keys(&fx, "i/*\n<Esc>");
    fx_render(&fx);
    TEST_ASSERT(!syntax_is_clean(slot->syntax) || syntax_cache_lines_lexed(slot->syntax) > lexed);
    ws_focus_view(fx.ws, second);
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    uint16_t right = ws_view_const(fx.ws, second)->rect.x;
    TEST_ASSERT(color_eq(
        cell_grid_at(fx.grid, 1, right)->fg, theme_role_color(theme, THEME_ROLE_SYN_COMMENT)
    ));
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 1, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_COMMENT))
    );
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 2, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_COMMENT))
    );
    fx_destroy(&fx);
}

static CellColor token_fg(const Theme* theme, const RefLex* ref, uint64_t byte) {
    const SyntaxSpan* spans = ref_spans(ref);
    for (uint64_t i = 0; i < ref_span_count(ref); i += 1U) {
        if (byte >= spans[i].start && byte < spans[i].end) {
            return theme_token_color(theme, spans[i].kind);
        }
    }
    return theme_role_color(theme, THEME_ROLE_FG);
}

static void test_selection_spans_split_syntax_spans_exactly(void) {
    const char* text = "int a = foo(12) + \"str\"; // end";
    Fx fx = { 0 };
    make_c_fixture(&fx, text);
    FX_SET(&fx, 1, fwd(0, 2), fwd(4, 10), pt(14), fwd(18, 26), fwd(29, 31));
    fx_render(&fx);
    ByteSlice src = slice_from_cstr(text);
    RefLex ref = { 0 };
    ref_lex(LEXER_C, src.ptr, src.len, &ref);
    const Theme* theme = fx.ws->theme;
    const Selection* items = sel_set_items(fx_view(&fx)->sel);
    uint64_t count = sel_set_count(fx_view(&fx)->sel);
    for (uint64_t byte = 0; byte < src.len; byte += 1U) {
        bool in_selection = false;
        bool is_cursor = false;
        for (uint64_t i = 0; i < count; i += 1U) {
            uint64_t start = sel_start(items[i]);
            uint64_t end = sel_end(items[i]);
            if (end == start) {
                end = start + 1U;
            }
            in_selection = in_selection || (byte >= start && byte < end);
            is_cursor = is_cursor || byte + 1U == end;
        }
        const Cell* cell = cell_grid_at(fx.grid, 0, u16_from_u64(byte));
        if (!in_selection) {
            TEST_ASSERT(color_eq(cell->bg, theme_role_color(theme, THEME_ROLE_BG)));
            TEST_ASSERT(color_eq(cell->fg, token_fg(theme, &ref, byte)));
        } else if (!is_cursor) {
            TEST_ASSERT(!color_eq(cell->bg, theme_role_color(theme, THEME_ROLE_BG)));
            TEST_ASSERT(color_eq(cell->fg, token_fg(theme, &ref, byte)));
        } else {
            TEST_ASSERT(!color_eq(cell->bg, theme_role_color(theme, THEME_ROLE_BG)));
        }
    }
    ref_destroy(&ref);
    fx_destroy(&fx);
}

static void test_editor_undo_redo_update_highlighting(void) {
    Fx fx = { 0 };
    make_c_fixture(&fx, "int a;\nint b;\nint c;\n");
    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 2, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_TYPE))
    );
    keys(&fx, "i/*\n<Esc>");
    fx_render(&fx);
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 2, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_COMMENT))
    );
    keys(&fx, "u");
    fx_render(&fx);
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 2, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_TYPE))
    );
    keys(&fx, "U");
    fx_render(&fx);
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 2, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_COMMENT))
    );
    fx_destroy(&fx);
}

static void test_set_syntax_command(void) {
    Fx fx = { 0 };
    fx_init(&fx, "int x;\n");
    BufferSlot* slot = fx_slot(&fx);
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_PLAIN);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("set syntax c")) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_C && slot->syntax_overridden);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("set syntax")) == STATUS_OK);
    TEST_ASSERT(fx_message_is(&fx, "syntax: c"));
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("set syntax off")) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_PLAIN && slot->syntax_overridden);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("set syntax auto")) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_PLAIN && !slot->syntax_overridden);
    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("set syntax cobol")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(&fx, "unknown syntax"));
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_PLAIN);
    fx_destroy(&fx);
}

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fwrite(text, 1, strlen(text), f) == strlen(text));
    TEST_ASSERT(fclose(f) == 0);
}

static void test_open_detects_lexer_and_save_as_redetects(void) {
    char c_path[64];
    char txt_path[64];
    char other_path[64];
    (void)snprintf(c_path, sizeof(c_path), "/tmp/novus-syntax-%d.c", 4242);
    (void)snprintf(txt_path, sizeof(txt_path), "/tmp/novus-syntax-%d.txt", 4242);
    (void)snprintf(other_path, sizeof(other_path), "/tmp/novus-syntax-%d-2.h", 4242);
    write_file(c_path, "int x;\n");
    write_file(txt_path, "int x;\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    BufferId c_id = BUFFER_NULL;
    BufferId txt_id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(c_path), &c_id) == STATUS_OK);
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(txt_path), &txt_id) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, c_id)->syntax) == LEXER_C);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, txt_id)->syntax) == LEXER_PLAIN);
    TEST_ASSERT(
        ws_save_buffer(fx.ws, txt_id, fx.frame, slice_from_cstr(other_path), true) == STATUS_OK
    );
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, txt_id)->syntax) == LEXER_C);
    ws_buffer(fx.ws, c_id)->syntax_overridden = true;
    syntax_cache_set_kind(ws_buffer(fx.ws, c_id)->syntax, LEXER_PLAIN);
    TEST_ASSERT(ws_reload_buffer(fx.ws, c_id, fx.frame, true) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, c_id)->syntax) == LEXER_PLAIN);
    fx_destroy(&fx);
    (void)remove(c_path);
    (void)remove(txt_path);
    (void)remove(other_path);
}

static void test_highlight_provider_contract(void) {
    SynFx fx = { 0 };
    syn_fx_init(&fx, LEXER_C, "int a = 1;\n/* block\ncomment */\nconst char* s = \"hi\";\n");
    verify_highlight_provider_contract(syntax_cache_as_provider(fx.cache), fx.buf);
    syn_fx_destroy(&fx);
}

static const TestCase CASES[] = {
    { "highlight_provider_contract", test_highlight_provider_contract },
    { "state_table_interning", test_state_table_interning },
    { "state_table_growth_and_limits", test_state_table_growth_and_limits },
    { "lexer_detection_and_names", test_lexer_detection_and_names },
    { "c_words", test_c_words },
    { "c_basic_tokens", test_c_basic_tokens },
    { "c_numbers", test_c_numbers },
    { "c_strings_and_chars", test_c_strings_and_chars },
    { "c_comments", test_c_comments },
    { "c_block_comment_spans_lines", test_c_block_comment_spans_lines },
    { "c_raw_strings", test_c_raw_strings },
    { "c_preprocessor_and_continuations", test_c_preprocessor_and_continuations },
    { "c_crlf_and_binary", test_c_crlf_and_binary },
    { "c_spans_never_split_multibyte", test_c_spans_never_split_multibyte },
    { "c_span_capacity_is_bounded", test_c_span_capacity_is_bounded },
    { "engine_matches_reference_on_mixed_text", test_engine_matches_reference_on_mixed_text },
    { "engine_edge_texts", test_engine_edge_texts },
    { "engine_plain_kind_is_inert", test_engine_plain_kind_is_inert },
    { "engine_checkpoints_every_64_lines", test_engine_checkpoints_every_64_lines },
    { "engine_lazy_lex_covers_only_requested_lines",
      test_engine_lazy_lex_covers_only_requested_lines },
    { "engine_budget_steps_make_progress", test_engine_budget_steps_make_progress },
    { "engine_convergence_stops_at_next_checkpoint",
      test_engine_convergence_stops_at_next_checkpoint },
    { "engine_checkpoints_shift_with_line_delta", test_engine_checkpoints_shift_with_line_delta },
    { "engine_edit_merging_lines_drops_checkpoint",
      test_engine_edit_merging_lines_drops_checkpoint },
    { "engine_comment_opened_at_top_of_large_buffer",
      test_engine_comment_opened_at_top_of_large_buffer },
    { "engine_stale_viewport_still_renders", test_engine_stale_viewport_still_renders },
    { "engine_viewport_far_from_checkpoints_is_unstyled",
      test_engine_viewport_far_from_checkpoints_is_unstyled },
    { "engine_undo_redo_keep_states_correct", test_engine_undo_redo_keep_states_correct },
    { "engine_undo_before_relex_finishes", test_engine_undo_before_relex_finishes },
    { "engine_multi_change_sets", test_engine_multi_change_sets },
    { "engine_dirty_edits_accumulate", test_engine_dirty_edits_accumulate },
    { "engine_long_lines", test_engine_long_lines },
    { "engine_reset_and_kind_change", test_engine_reset_and_kind_change },
    { "engine_raw_string_states_use_the_intern_table",
      test_engine_raw_string_states_use_the_intern_table },
    { "two_views_share_one_cache", test_two_views_share_one_cache },
    { "selection_spans_split_syntax_spans_exactly",
      test_selection_spans_split_syntax_spans_exactly },
    { "editor_undo_redo_update_highlighting", test_editor_undo_redo_update_highlighting },
    { "set_syntax_command", test_set_syntax_command },
    { "open_detects_lexer_and_save_as_redetects", test_open_detects_lexer_and_save_as_redetects },
};

int main(void) {
    test_run_all(CASES, (uint32_t)(sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
