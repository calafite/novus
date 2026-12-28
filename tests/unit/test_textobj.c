/*
 * author: Walter Linhares
 * created: 2026-10-11
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "selection/textobj.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>

static void obj_case_bytes(
    uint32_t line,
    ByteSlice text,
    const Selection* in,
    uint64_t in_count,
    uint32_t key,
    bool around,
    uint32_t count,
    const Selection* out,
    uint64_t out_count
) {
    Buffer* buf = nullptr;
    buf_from_bytes(&buf, text);
    SelectionSet* set = nullptr;
    set_fill(&set, in, in_count, 0);
    TextObjSpec spec = { 0 };
    TEST_ASSERT(textobj_spec_from_char(key, &spec));
    spec.around = around;
    spec.count = count;
    TEST_ASSERT(textobj_select(buf, set, spec) == STATUS_OK);
    expect_set_at(line, set, out, out_count);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

#define OBJ(text, in, key, around, count, out) \
    do { \
        const Selection in_sels[] = { in }; \
        const Selection out_sels[] = { out }; \
        obj_case_bytes( \
            (uint32_t)__LINE__, slice_from_cstr(text), in_sels, \
            sizeof(in_sels) / sizeof(Selection), key, around, count, out_sels, \
            sizeof(out_sels) / sizeof(Selection) \
        ); \
    } while (0)

static void test_word_inside(void) {
    const char* text = "foo  bar.baz\n";
    OBJ(text, fwd(1, 2), 'w', false, 1, fwd(0, 3));
    OBJ(text, fwd(0, 1), 'w', false, 1, fwd(0, 3));
    OBJ(text, fwd(0, 3), 'w', false, 1, fwd(0, 3));
    OBJ(text, bwd(0, 2), 'w', false, 1, fwd(0, 3));
    OBJ(text, fwd(3, 4), 'w', false, 1, fwd(3, 5));
    OBJ(text, fwd(8, 9), 'w', false, 1, fwd(8, 9));
    OBJ(text, fwd(9, 10), 'w', false, 1, fwd(9, 12));
    OBJ(text, fwd(12, 13), 'w', false, 1, fwd(12, 13));
    OBJ(text, fwd(0, 1), 'w', false, 2, fwd(0, 5));
    OBJ(text, fwd(0, 1), 'w', false, 3, fwd(0, 8));
    OBJ(text, fwd(0, 1), 'w', false, 9, fwd(0, 13));
    OBJ(text, pt(13), 'w', false, 1, pt(13));
    OBJ("", pt(0), 'w', false, 1, pt(0));
    OBJ("foo bar", fwd(0, 1), 'w', false, 1, fwd(0, 3));
}

static void test_word_around(void) {
    const char* text = "foo  bar.baz\n";
    OBJ(text, fwd(1, 2), 'w', true, 1, fwd(0, 5));
    OBJ(text, fwd(5, 6), 'w', true, 1, fwd(3, 8));
    OBJ(text, fwd(9, 10), 'w', true, 1, fwd(9, 12));
    OBJ(text, fwd(3, 4), 'w', true, 1, fwd(3, 8));
    OBJ(text, fwd(12, 13), 'w', true, 1, fwd(12, 13));
    OBJ(text, fwd(0, 1), 'w', true, 2, fwd(0, 8));
    OBJ("x foo\n", fwd(2, 3), 'w', true, 1, fwd(1, 5));
    OBJ("x foo y", fwd(2, 3), 'w', true, 1, fwd(2, 6));
    OBJ("a.b c", fwd(1, 2), 'W', false, 1, fwd(0, 3));
    OBJ("a.b c", fwd(1, 2), 'W', true, 1, fwd(0, 4));
    OBJ("a.b c", fwd(3, 4), 'W', false, 1, fwd(3, 4));
    OBJ("a.b c", fwd(4, 5), 'W', true, 1, fwd(3, 5));
    OBJ("a.b c", fwd(1, 2), 'w', false, 1, fwd(1, 2));
    OBJ("\xE6\x97\xA5\xE6\x9C\xAC bar", fwd(0, 3), 'w', false, 1, fwd(0, 6));
    OBJ("\xE6\x97\xA5\xE6\x9C\xAC bar", fwd(0, 3), 'w', true, 1, fwd(0, 7));
    OBJ("a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9 b", fwd(1, 12), 'w', false, 1, fwd(1, 12));
    const uint8_t raw_bytes[] = { 'a', 0xFF, 'b' };
    ByteSlice raw = slice_from_parts(raw_bytes, sizeof(raw_bytes));
    const Selection in[] = { fwd(1, 2) };
    const Selection single[] = { fwd(1, 2) };
    const Selection whole[] = { fwd(0, 3) };
    obj_case_bytes((uint32_t)__LINE__, raw, in, 1, 'w', false, 1, single, 1);
    obj_case_bytes((uint32_t)__LINE__, raw, in, 1, 'W', false, 1, whole, 1);
}

static void test_paragraph(void) {
    const char* text = "p1a\np1b\n\n\np2\n";
    OBJ(text, fwd(1, 2), 'p', false, 1, fwd(0, 8));
    OBJ(text, fwd(5, 6), 'p', false, 1, fwd(0, 8));
    OBJ(text, fwd(8, 9), 'p', false, 1, fwd(8, 10));
    OBJ(text, fwd(9, 10), 'p', false, 1, fwd(8, 10));
    OBJ(text, fwd(10, 11), 'p', false, 1, fwd(10, 13));
    OBJ(text, pt(13), 'p', false, 1, pt(13));
    OBJ(text, fwd(1, 2), 'p', false, 2, fwd(0, 10));
    OBJ(text, fwd(1, 2), 'p', false, 3, fwd(0, 13));
    OBJ(text, fwd(1, 2), 'p', true, 1, fwd(0, 10));
    OBJ(text, fwd(8, 9), 'p', true, 1, fwd(8, 13));
    OBJ(text, fwd(10, 11), 'p', true, 1, fwd(8, 13));
    OBJ(text, fwd(1, 2), 'p', true, 2, fwd(0, 13));
    OBJ("a\n\nb", fwd(3, 4), 'p', false, 1, fwd(3, 4));
    OBJ("a\n\nb", fwd(3, 4), 'p', true, 1, fwd(2, 4));
    OBJ("a\n\nb", fwd(0, 1), 'p', true, 1, fwd(0, 3));
    OBJ("a\r\n\r\nb\r\n", fwd(0, 1), 'p', false, 1, fwd(0, 3));
    OBJ("a\r\n\r\nb\r\n", fwd(0, 1), 'p', true, 1, fwd(0, 5));
    OBJ("", pt(0), 'p', false, 1, pt(0));
    OBJ("one line", fwd(2, 3), 'p', true, 1, fwd(0, 8));
}

static void test_brackets(void) {
    const char* text = "f(a, (b), c)";
    OBJ(text, fwd(6, 7), '(', false, 1, fwd(6, 7));
    OBJ(text, fwd(6, 7), '(', true, 1, fwd(5, 8));
    OBJ(text, fwd(6, 7), ')', true, 1, fwd(5, 8));
    OBJ(text, fwd(6, 7), 'b', true, 1, fwd(5, 8));
    OBJ(text, fwd(6, 7), '(', false, 2, fwd(2, 11));
    OBJ(text, fwd(6, 7), '(', true, 2, fwd(1, 12));
    OBJ(text, fwd(6, 7), '(', false, 3, fwd(6, 7));
    OBJ(text, fwd(5, 6), '(', false, 1, fwd(6, 7));
    OBJ(text, fwd(7, 8), '(', false, 1, fwd(6, 7));
    OBJ(text, fwd(1, 2), '(', false, 1, fwd(2, 11));
    OBJ(text, fwd(11, 12), '(', false, 1, fwd(2, 11));
    OBJ(text, fwd(3, 4), '(', false, 1, fwd(2, 11));
    OBJ(text, fwd(0, 1), '(', false, 1, fwd(0, 1));
    OBJ(text, fwd(6, 7), '[', false, 1, fwd(6, 7));
    OBJ("{ [ x ] }", fwd(4, 5), '{', false, 1, fwd(1, 8));
    OBJ("{ [ x ] }", fwd(4, 5), 'B', true, 1, fwd(0, 9));
    OBJ("{ [ x ] }", fwd(4, 5), ']', false, 1, fwd(3, 6));
    OBJ("{ [ x ] }", fwd(4, 5), '<', false, 1, fwd(4, 5));
    OBJ("a<b>c", fwd(2, 3), '>', false, 1, fwd(2, 3));
    OBJ("a<b>c", fwd(2, 3), '<', true, 1, fwd(1, 4));
    OBJ("(a", fwd(1, 2), '(', false, 1, fwd(1, 2));
    OBJ("a)", fwd(0, 1), '(', false, 1, fwd(0, 1));
    OBJ("(()", fwd(1, 2), '(', false, 1, pt(2));
    OBJ("(()", fwd(0, 1), '(', false, 1, fwd(0, 1));
    OBJ("())", fwd(2, 3), '(', false, 1, fwd(2, 3));
    OBJ("( [ ) ]", fwd(2, 3), '(', false, 1, fwd(1, 4));
    OBJ("(\xFF)", fwd(1, 2), '(', false, 1, fwd(1, 2));
    OBJ("(\xC3\xA9)", fwd(1, 3), '(', false, 1, fwd(1, 3));
    OBJ("(\xC3\xA9)", fwd(1, 3), '(', true, 1, fwd(0, 4));
    OBJ("(a)\n(b)", fwd(1, 2), '(', true, 1, fwd(0, 3));
    OBJ("(a\nb)", fwd(3, 4), '(', false, 1, fwd(1, 4));
    OBJ("()", fwd(0, 1), '(', false, 1, pt(1));
    OBJ("(ab)", bwd(1, 3), '(', false, 1, fwd(1, 3));
}

static void test_quotes(void) {
    const char* text = "say \"hi there\" ok";
    OBJ(text, fwd(8, 9), '"', false, 1, fwd(5, 13));
    OBJ(text, fwd(8, 9), '"', true, 1, fwd(4, 14));
    OBJ(text, fwd(4, 5), '"', false, 1, fwd(4, 5));
    OBJ(text, fwd(13, 14), '"', false, 1, fwd(13, 14));
    OBJ(text, fwd(0, 1), '"', false, 1, fwd(0, 1));
    OBJ(text, fwd(15, 16), '"', false, 1, fwd(15, 16));
    OBJ("a 'b c' d", fwd(3, 4), '\'', false, 1, fwd(3, 6));
    OBJ("a `b c` d", fwd(3, 4), '`', true, 1, fwd(2, 7));
    OBJ("\"a\" \"b\"", fwd(5, 6), '"', false, 1, fwd(5, 6));
    OBJ("\"a\" \"b\"", fwd(5, 6), '"', false, 2, fwd(5, 6));
    OBJ("\"a\" \"b\"", fwd(3, 4), '"', false, 1, fwd(3, 4));
    OBJ("\"a\" \"b\"", fwd(1, 2), '"', false, 1, fwd(1, 2));
    OBJ("\"a\"b\"c\"", fwd(3, 4), '"', false, 1, fwd(3, 4));
    OBJ("\"a\"b\"c\"", fwd(3, 4), '"', false, 2, fwd(1, 6));
    OBJ("\"a\"b\"c\"", fwd(3, 4), '"', true, 2, fwd(0, 7));
    OBJ("\"a\nb\"", fwd(3, 4), '"', false, 1, fwd(1, 4));
    OBJ("\"\xC3\xA9\"", fwd(1, 3), '"', false, 1, fwd(1, 3));
    OBJ("'x'", fwd(0, 1), '"', false, 1, fwd(0, 1));
}

static void test_multi_selection_objects(void) {
    const Selection two[] = { fwd(1, 2), fwd(5, 6) };
    const Selection two_out[] = { fwd(1, 2), fwd(5, 6) };
    ByteSlice pair_text = slice_from_cstr("(a) (b)");
    obj_case_bytes((uint32_t)__LINE__, pair_text, two, 2, '(', false, 1, two_out, 2);
    const Selection same[] = { fwd(1, 2), fwd(2, 3) };
    const Selection same_out[] = { fwd(1, 3) };
    ByteSlice same_text = slice_from_cstr("(ab)");
    obj_case_bytes((uint32_t)__LINE__, same_text, same, 2, '(', false, 1, same_out, 1);
    const Selection words[] = { fwd(0, 1), fwd(2, 3), fwd(4, 5) };
    const Selection words_out[] = { fwd(0, 3), fwd(4, 7) };
    obj_case_bytes(
        (uint32_t)__LINE__, slice_from_cstr("foo bar"), words, 3, 'w', false, 1, words_out, 2
    );
    const Selection mixed[] = { fwd(0, 1), fwd(3, 4) };
    const Selection mixed_out[] = { fwd(0, 1), fwd(3, 4) };
    obj_case_bytes(
        (uint32_t)__LINE__, slice_from_cstr("x (a)"), mixed, 2, '(', false, 1, mixed_out, 2
    );
}

static void test_match_bracket(void) {
    const char* text = "f(a(b)c)";
    Buffer* buf = nullptr;
    buf_from(&buf, text);
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(1, 2)), 0);
    TEST_ASSERT(textobj_match_bracket(buf, set, false) == STATUS_OK);
    expect_set(set, SELS(fwd(7, 8)));
    TEST_ASSERT(textobj_match_bracket(buf, set, false) == STATUS_OK);
    expect_set(set, SELS(fwd(1, 2)));
    sel_set_destroy(set);

    set_fill(&set, SELS(fwd(2, 3), fwd(3, 4)), 0);
    TEST_ASSERT(textobj_match_bracket(buf, set, false) == STATUS_OK);
    expect_set(set, SELS(fwd(2, 3), fwd(5, 6)));
    TEST_ASSERT(textobj_match_bracket(buf, set, false) == STATUS_OK);
    expect_set(set, SELS(fwd(2, 3), fwd(3, 4)));
    sel_set_destroy(set);

    set_fill(&set, SELS(fwd(1, 2)), 0);
    TEST_ASSERT(textobj_match_bracket(buf, set, true) == STATUS_OK);
    expect_set(set, SELS(fwd(1, 8)));
    sel_set_destroy(set);
    set_fill(&set, SELS(fwd(7, 8)), 0);
    TEST_ASSERT(textobj_match_bracket(buf, set, true) == STATUS_OK);
    expect_set(set, SELS(bwd(1, 8)));
    sel_set_destroy(set);
    set_fill(&set, SELS(fwd(1, 2), fwd(7, 8)), 1);
    TEST_ASSERT(textobj_match_bracket(buf, set, false) == STATUS_OK);
    expect_set(set, SELS(fwd(1, 2), fwd(7, 8)));
    TEST_ASSERT(sel_set_primary_index(set) == 0);
    sel_set_destroy(set);
    buffer_destroy(buf);

    Buffer* other = nullptr;
    buf_from(&other, "<a> [b] {c} \"d\" (");
    const uint64_t starts[] = { 0, 4, 8, 12, 16 };
    const Selection expect[] = { fwd(2, 3), fwd(6, 7), fwd(10, 11), fwd(12, 13), fwd(16, 17) };
    for (uint64_t i = 0; i < 5; i += 1) {
        set_fill(&set, SELS(fwd(starts[i], starts[i] + 1)), 0);
        TEST_ASSERT(textobj_match_bracket(other, set, false) == STATUS_OK);
        expect_set(set, &expect[i], 1);
        sel_set_destroy(set);
    }
    buffer_destroy(other);
}

static void test_scan_limit(void) {
    uint64_t body = TEXTOBJ_SCAN_LIMIT + 4096;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(text, body + 2) == STATUS_OK);
    u8* text_data = byte_buffer_mutable_data(text);
    core_memset(text_data, 'x', byte_buffer_length(text));
    text_data[0] = '(';
    text_data[body + 1] = ')';
    Buffer* buf = nullptr;
    buf_from_bytes(&buf, byte_buffer_slice(text));
    SelectionSet* set = nullptr;
    TextObjSpec spec = { 0 };
    TEST_ASSERT(textobj_spec_from_char('(', &spec));
    spec.count = 1;

    set_fill(&set, SELS(fwd(body / 2, body / 2 + 1)), 0);
    TEST_ASSERT(textobj_select(buf, set, spec) == STATUS_OK);
    expect_set(set, SELS(fwd(1, body + 1)));
    sel_set_destroy(set);

    set_fill(&set, SELS(fwd(body, body + 1)), 0);
    TEST_ASSERT(textobj_select(buf, set, spec) == STATUS_OK);
    expect_set(set, SELS(fwd(body, body + 1)));
    sel_set_destroy(set);
    buffer_destroy(buf);
    byte_buffer_destroy(text);
}

int main(void) {
    const TestCase cases[] = {
        { "word_inside", test_word_inside },
        { "word_around", test_word_around },
        { "paragraph", test_paragraph },
        { "brackets", test_brackets },
        { "quotes", test_quotes },
        { "multi_selection_objects", test_multi_selection_objects },
        { "match_bracket", test_match_bracket },
        { "scan_limit", test_scan_limit },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
