/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-28
 */
#include "regex_test_util.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint64_t CHUNK_SIZES[] = { 0, 1, 2, 3, 5 };
constexpr uint32_t CHUNK_SIZE_COUNT = 5;

static ByteSlice str(const char* s) {
    return slice_from_cstr(s);
}

static Regex* compile_ok(ByteSlice pat) {
    Regex* re = nullptr;
    RegexError err = { 0 };
    TEST_ASSERT(regex_compile(allocator_heap(), pat, &re, &err) == STATUS_OK);
    TEST_ASSERT(re != nullptr);
    return re;
}

static void expect_error(ByteSlice pat, RegexErrorKind kind, uint64_t offset) {
    Regex* re = nullptr;
    RegexError err = { 0 };
    TEST_ASSERT(regex_compile(allocator_heap(), pat, &re, &err) == STATUS_ERR_INVALID);
    TEST_ASSERT(re == nullptr);
    TEST_ASSERT(err.kind == kind);
    TEST_ASSERT(err.offset == offset);
    TEST_ASSERT(regex_error_message(kind).len > 0);
}

static void expect_ok(ByteSlice pat) {
    Regex* re = compile_ok(pat);
    regex_destroy(re);
}

static bool span_matches(RegexSpan span, int64_t start, int64_t end) {
    if (start < 0) {
        return !span.set;
    }
    return span.set && (int64_t)span.start == start && (int64_t)span.end == end;
}

static void expect_span(RegexSpan span, int64_t start, int64_t end) {
    TEST_ASSERT(span_matches(span, start, end));
}

static void expect_span_in(ByteSlice pat, RegexSpan span, int64_t start, int64_t end) {
    if (!span_matches(span, start, end)) {
        fprintf(
            stderr, "pattern %.*s: got %d %llu..%llu want %lld..%lld\n", (int)pat.len,
            (const char*)pat.ptr, (int)span.set, (unsigned long long)span.start,
            (unsigned long long)span.end, (long long)start, (long long)end
        );
    }
    expect_span(span, start, end);
}

static void check_find(ByteSlice pat, ByteSlice text, int64_t start, int64_t end) {
    Regex* re = compile_ok(pat);
    for (uint32_t c = 0; c < CHUNK_SIZE_COUNT; c += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[c]);
        RegexMatch m = { 0 };
        ExecStatus st = regex_find_next(
            allocator_heap(), re, fx.text,
            (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &m
        );
        if (start < 0) {
            TEST_ASSERT(st == STATUS_ERR_NOT_FOUND);
        } else {
            TEST_ASSERT(st == STATUS_OK);
            expect_span_in(pat, m.group[0], start, end);
        }
        regex_fixture_destroy(&fx);
    }
    regex_destroy(re);
}

static void find(const char* pat, const char* text, int64_t start, int64_t end) {
    check_find(str(pat), str(text), start, end);
}

static void check_caps(ByteSlice pat, ByteSlice text, const int64_t* spans, uint32_t ngroups) {
    Regex* re = compile_ok(pat);
    for (uint32_t c = 0; c < CHUNK_SIZE_COUNT; c += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[c]);
        RegexMatch m = { 0 };
        TEST_ASSERT(
            regex_find_next(
                allocator_heap(), re, fx.text,
                (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &m
            )
            == STATUS_OK
        );
        for (uint32_t g = 0; g < ngroups; g += 1) {
            expect_span_in(pat, m.group[g], spans[2 * g], spans[2 * g + 1]);
        }
        regex_fixture_destroy(&fx);
    }
    regex_destroy(re);
}

static void check_prev(
    const char* pat,
    ByteSlice text,
    uint64_t from,
    int64_t start,
    int64_t end,
    const int64_t* groups,
    uint32_t ngroups
) {
    Regex* re = compile_ok(str(pat));
    for (uint32_t c = 0; c < CHUNK_SIZE_COUNT; c += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[c]);
        RegexMatch m = { 0 };
        ExecStatus st = regex_find_prev(
            allocator_heap(), re, fx.text,
            (RegexRangeSpec){ .from_offset = from, .bound_offset = 0 }, &m
        );
        if (start < 0) {
            TEST_ASSERT(st == STATUS_ERR_NOT_FOUND);
        } else {
            TEST_ASSERT(st == STATUS_OK);
            expect_span_in(str(pat), m.group[0], start, end);
            for (uint32_t g = 1; g < ngroups; g += 1) {
                expect_span_in(str(pat), m.group[g], groups[2 * g], groups[2 * g + 1]);
            }
        }
        regex_fixture_destroy(&fx);
    }
    regex_destroy(re);
}

static void prev(const char* pat, const char* text, uint64_t from, int64_t start, int64_t end) {
    check_prev(pat, str(text), from, start, end, nullptr, 0);
}

static void test_errors(void) {
    expect_error(str("("), REGEX_ERR_UNCLOSED_GROUP, 0);
    expect_error(str("a(b"), REGEX_ERR_UNCLOSED_GROUP, 1);
    expect_error(str("a)"), REGEX_ERR_UNMATCHED_PAREN, 1);
    expect_error(str("[a"), REGEX_ERR_UNCLOSED_CLASS, 0);
    expect_error(str("[]"), REGEX_ERR_UNCLOSED_CLASS, 0);
    expect_error(str("[z-a]"), REGEX_ERR_BAD_RANGE, 1);
    expect_error(str("[a-\\d]"), REGEX_ERR_BAD_RANGE, 1);
    expect_error(str("*a"), REGEX_ERR_NOTHING_TO_REPEAT, 0);
    expect_error(str("a**"), REGEX_ERR_NOTHING_TO_REPEAT, 2);
    expect_error(str("(|+)"), REGEX_ERR_NOTHING_TO_REPEAT, 2);
    expect_error(str("a{2}{3}"), REGEX_ERR_NOTHING_TO_REPEAT, 4);
    expect_error(str("a{2,1}"), REGEX_ERR_BAD_REPEAT, 1);
    expect_error(str("a{1001}"), REGEX_ERR_REPEAT_TOO_LARGE, 1);
    expect_error(str("a{1,1001}"), REGEX_ERR_REPEAT_TOO_LARGE, 1);
    expect_error(str("\\q"), REGEX_ERR_BAD_ESCAPE, 0);
    expect_error(str("\\xZ1"), REGEX_ERR_BAD_ESCAPE, 0);
    expect_error(str("\\1"), REGEX_ERR_BAD_ESCAPE, 0);
    expect_error(str("a\\"), REGEX_ERR_TRAILING_BACKSLASH, 1);
    expect_error(str("(?=a)"), REGEX_ERR_BAD_GROUP_SYNTAX, 0);
    expect_error(str("[\\x80]"), REGEX_ERR_RAW_IN_CLASS, 1);
    expect_error(str("[\x80]"), REGEX_ERR_RAW_IN_CLASS, 1);
    expect_error(str("()()()()()()()()()()"), REGEX_ERR_TOO_MANY_GROUPS, 18);
    expect_ok(str("()()()()()()()()()"));
    expect_ok(str("a{"));
    expect_ok(str("a{,3}"));
    expect_ok(str("a{1000}"));
    expect_ok(str("]}"));
}

static void test_nesting_and_size_caps(void) {
    ByteBuffer* pat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &pat) == STATUS_OK);
    for (uint32_t i = 0; i < REGEX_MAX_NEST; i += 1) {
        TEST_ASSERT(byte_buffer_append(pat, SLICE_LIT("(?:")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(pat, SLICE_LIT("a")) == STATUS_OK);
    for (uint32_t i = 0; i < REGEX_MAX_NEST; i += 1) {
        TEST_ASSERT(byte_buffer_append(pat, SLICE_LIT(")")) == STATUS_OK);
    }
    expect_ok(byte_buffer_slice(pat));
    byte_buffer_destroy(pat);

    pat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &pat) == STATUS_OK);
    for (uint32_t i = 0; i < REGEX_MAX_NEST + 1; i += 1) {
        TEST_ASSERT(byte_buffer_append(pat, SLICE_LIT("(?:")) == STATUS_OK);
    }
    expect_error(byte_buffer_slice(pat), REGEX_ERR_NESTING, 3ULL * REGEX_MAX_NEST);
    byte_buffer_destroy(pat);

    expect_error(str("(a{1000}){1000}"), REGEX_ERR_TOO_LARGE, 0);
    expect_error(str("(?:(?:(?:(?:){1000}){1000}){1000}){1000}"), REGEX_ERR_TOO_LARGE, 0);
    pat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &pat) == STATUS_OK);
    for (uint32_t i = 0; i < 66; i += 1) {
        TEST_ASSERT(byte_buffer_append(pat, SLICE_LIT("a{1000}")) == STATUS_OK);
    }
    expect_error(byte_buffer_slice(pat), REGEX_ERR_TOO_LARGE, 0);
    byte_buffer_destroy(pat);
    expect_ok(str("[a-z]{1000}"));

    pat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &pat) == STATUS_OK);
    for (uint32_t i = 0; i < REGEX_MAX_PATTERN + 1; i += 1) {
        TEST_ASSERT(byte_buffer_append(pat, SLICE_LIT("a")) == STATUS_OK);
    }
    expect_error(byte_buffer_slice(pat), REGEX_ERR_TOO_LONG, 0);
    byte_buffer_destroy(pat);

    ByteBuffer* long_alt = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &long_alt) == STATUS_OK);
    for (uint32_t i = 0; i < 5000; i += 1) {
        TEST_ASSERT(byte_buffer_append(long_alt, SLICE_LIT("a|")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(long_alt, SLICE_LIT("b")) == STATUS_OK);
    expect_ok(byte_buffer_slice(long_alt));
    byte_buffer_destroy(long_alt);
}

static void test_literals_and_escapes(void) {
    find("abc", "xxabcxx", 2, 5);
    find("abc", "xxabxx", -1, -1);
    find("", "abc", 0, 0);
    find("a.c", "abc", 0, 3);
    find("a\\.c", "abc a.c", 4, 7);
    find("\\t", "a\tb", 1, 2);
    find("\\n", "a\nb", 1, 2);
    find("\\x41", "zA", 1, 2);
    find("a\\+b", "a+b", 0, 3);
    find("\\(x\\)", "(x)", 0, 3);
    find("a{", "a{", 0, 2);
    find("a{,3}", "a{,3}", 0, 5);
    find("]", "a]", 1, 2);
    find("a.b", "a\nb", -1, -1);
    find("a.b", "a\rb", 0, 3);
    find("x{0}y", "xy", 1, 2);
}

static void test_quantifiers(void) {
    find("a*", "baa", 0, 0);
    find("a+", "baaa", 1, 4);
    find("a?", "aa", 0, 1);
    find("a+?", "aaa", 0, 1);
    find("a*?b", "aab", 0, 3);
    find("a??b", "ab", 0, 2);
    find("a{2}", "aaaa", 0, 2);
    find("a{2,}", "aaaa", 0, 4);
    find("a{2,3}", "aaaa", 0, 3);
    find("a{2,3}?", "aaaa", 0, 2);
    find("a{2,}?", "aaaa", 0, 2);
    find("a{0,2}b", "aaab", 1, 4);
    find("(?:ab){2}", "ababab", 0, 4);
    find("(?:ab)+", "ababx", 0, 4);
    find("(?:a|b)*c", "abbac", 0, 5);
    find("(a*)*b", "aaab", 0, 4);
    find("(a*)+b", "b", 0, 1);
    find("(a|b)*?c", "abc", 0, 3);
    find("a.*b", "a1b2b3", 0, 5);
    find("a.*?b", "a1b2b3", 0, 3);
    find("a.*b", "a\nb", -1, -1);
    find("(?:){3}x", "x", 0, 1);
}

static void test_alternation_priority(void) {
    find("a|ab", "ab", 0, 1);
    find("ab|a", "ab", 0, 2);
    find("b|a", "ab", 0, 1);
    find("(?:a|ab)(?:c|bcd)", "abcd", 0, 4);
    find("(?:|a)b", "ab", 0, 2);
    find("a(?:|b)", "ab", 0, 1);
    find("(?:a|)b", "b", 0, 1);
    find("foo|foobar", "foobar", 0, 3);
}

static void test_captures(void) {
    const int64_t one[] = { 1, 6, 1, 3, 3, 6 };
    check_caps(str("(a+)(b+)"), str("xaabbb"), one, 3);
    const int64_t opt[] = { 0, 1, 0, 1, -1, -1 };
    check_caps(str("(a)(b)?"), str("ac"), opt, 3);
    const int64_t prio[] = { 0, 4, 0, 1, 1, 4 };
    check_caps(str("(a|ab)(c|bcd)"), str("abcd"), prio, 3);
    check_caps(str("((b)|a)*"), str("bab"), (const int64_t[]){ 0, 3, 2, 3, 2, 3 }, 3);
    check_caps(str("(a(b))c"), str("abc"), (const int64_t[]){ 0, 3, 0, 2, 1, 2 }, 3);
    const int64_t last[] = { 0, 3, 2, 3 };
    check_caps(str("(?:(.))+"), str("abc"), last, 2);
    const int64_t nocap[] = { 0, 2, -1, -1 };
    check_caps(str("(?:a)b|(c)"), str("ab"), nocap, 2);
    check_caps(str("(?:(x)|(a))"), str("a"), (const int64_t[]){ 0, 1, -1, -1, 0, 1 }, 3);
    const int64_t nine[] = { 0, 9, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9 };
    check_caps(str("(a)(b)(c)(d)(e)(f)(g)(h)(i)"), str("abcdefghi"), nine, 10);
}

static void test_classes(void) {
    find("[a-c]+", "xxabcabd", 2, 7);
    find("[^a-c]+", "abxyc", 2, 4);
    find("[]a]+", "x]a]", 1, 4);
    find("[a-]+", "x-a-", 1, 4);
    find("[\\]]", "a]", 1, 2);
    find("[\\^a]+", "b^a", 1, 3);
    find("[a\\-z]+", "b-az", 1, 4);
    find("\\d+", "ab123c", 2, 5);
    find("\\D+", "12ab3", 2, 4);
    find("\\w+", "  foo_1 ", 2, 7);
    find("\\W+", "ab, cd", 2, 4);
    find("\\s+", "ab \t\ncd", 2, 5);
    find("\\S+", "  ab  ", 2, 4);
    find("[\\d_]+", "ab1_2c", 2, 5);
    find("[\\D]+", "12ab3", 2, 4);
    find("[^\\s]+", "  ab  ", 2, 4);
    find("[\\x41-\\x43]+", "zABCD", 1, 4);
    find("[^x]", "\n", 0, 1);
    find("[\\n]", "a\nb", 1, 2);
}

static void test_anchors(void) {
    find("^b", "a\nb", 2, 3);
    find("^b", "ab", -1, -1);
    find("a$", "a\nb", 0, 1);
    find("b$", "ab", 1, 2);
    find("a$", "ab", -1, -1);
    find("^$", "a\n\nb", 2, 2);
    find("^", "abc", 0, 0);
    find("$", "abc", 3, 3);
    find("^a", "a", 0, 1);
    find("\\bfoo\\b", "a foo b", 2, 5);
    find("\\bfoo\\b", "afoo", -1, -1);
    find("\\bfoo", "foo", 0, 3);
    find("foo\\b", "foo", 0, 3);
    find("\\Boo", "foo", 1, 3);
    find("\\B", "ab", 1, 1);
    find("\\b", "  ab", 2, 2);
    find("\\b\\w+\\b", "-- hello_1 --", 3, 10);
    find("\\b", "\xE6\x97\xA5", -1, -1);
    find(
        "\\b",
        "\xE6\x97\xA5"
        "a",
        3, 3
    );
}

static void test_utf8(void) {
    find(".", "\xE6\x97\xA5\xE6\x9C\xAC", 0, 3);
    find("..", "\xE6\x97\xA5\xE6\x9C\xAC", 0, 6);
    find("\xE6\x97\xA5+", "\xE6\x97\xA5\xE6\x97\xA5\xE6\x9C\xAC", 0, 6);
    find("[\xE6\x97\xA5-\xE6\x9C\xAC]+", "a\xE6\x97\xA5\xE6\x9C\xAC", 1, 7);
    find(
        "a.b",
        "a\xF0\x9F\x98\x80"
        "b",
        0, 6
    );
    find(
        "a\xF0\x9F\x98\x80"
        "+b",
        "a\xF0\x9F\x98\x80\xF0\x9F\x98\x80"
        "b",
        0, 10
    );
    find(
        "a.b",
        "a\x80"
        "b",
        0, 3
    );
    find(
        "a[^x]b",
        "a\x80"
        "b",
        -1, -1
    );
    find(
        "a\\x80b",
        "a\x80"
        "b",
        0, 3
    );
    find(
        "a\\x80"
        "b",
        "a\x80"
        "b",
        0, 3
    );
    find(
        "a\\xFFb",
        "a\x80"
        "b",
        -1, -1
    );
    find(
        "a\x80"
        "b",
        "a\x80"
        "b",
        0, 3
    );
    find("\\x80", "\xC3\xA9", -1, -1);
    find("\\x80", "\xE6\x97\xA5\x80", 3, 4);
    find("\\x80", "\x80\x80", 0, 1);
    find("[\\w\\W]", "\x80", -1, -1);
    find("\\W", "\xC3\xA9", 0, 2);
    find("\\x41", "\x41", 0, 1);
    find(
        ".x",
        "\xE6\x97"
        "x",
        1, 3
    );
    find(
        "..x",
        "\xE6\x97"
        "x",
        0, 3
    );
    find(
        "\\xE6\\x97x",
        "\xE6\x97"
        "x",
        0, 3
    );
    find("\\xE6", "\xE6\x97\xA5", -1, -1);
    find(".", "\xC0\x80", 0, 1);
    find("..", "\xC0\x80", 0, 2);
    find(".", "\xED\xA0\x80", 0, 1);
    find("...", "\xED\xA0\x80", 0, 3);
    find(".+", "\xF0\x9F\x98", 0, 3);
    find("x.", "x\xF4\x90\x80\x80", 0, 2);
}

static void test_fragmented_boundaries(void) {
    ByteSlice text = str("ab\xE6\x97\xA5 foo_bar\xF0\x9F\x98\x80z \xE6\x97 end");
    Regex* re = compile_ok(str("foo_bar.z"));
    for (uint64_t chunk = 1; chunk < 9; chunk += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, chunk);
        TEST_ASSERT(regex_fixture_chunk_count(&fx) > 1);
        RegexMatch m = { 0 };
        TEST_ASSERT(
            regex_find_next(
                allocator_heap(), re, fx.text,
                (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &m
            )
            == STATUS_OK
        );
        expect_span(m.group[0], 6, 18);
        regex_fixture_destroy(&fx);
    }
    regex_destroy(re);
    find("\\w+\\b", "ab\xE6\x97\xA5 foo", 0, 2);
}

static void test_range_bounds(void) {
    Regex* re = compile_ok(str("a+"));
    RegexFixture fx;
    regex_fixture_init(&fx, str("aaaa baaa"), 2);
    RegexMatch m = { 0 };
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 2, .bound_offset = 9 },
            &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 2, 4);
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 0, .bound_offset = 3 },
            &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 0, 3);
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 4, .bound_offset = 6 },
            &m
        )
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 5, .bound_offset = 4 },
            &m
        )
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text,
            (RegexRangeSpec){ .from_offset = 6, .bound_offset = 100 }, &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 6, 9);
    regex_fixture_destroy(&fx);
    regex_destroy(re);

    re = compile_ok(str("^b"));
    regex_fixture_init(&fx, str("a\nb"), 1);
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 2, .bound_offset = 3 },
            &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 2, 3);
    regex_fixture_destroy(&fx);
    regex_destroy(re);

    re = compile_ok(str("^a"));
    regex_fixture_init(&fx, str("xa"), 1);
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 1, .bound_offset = 2 },
            &m
        )
        == STATUS_ERR_NOT_FOUND
    );
    regex_fixture_destroy(&fx);
    regex_destroy(re);
}

static void test_backward(void) {
    prev("a", "abab", 4, 2, 3);
    prev("a", "abab", 3, 2, 3);
    prev("a", "abab", 2, 0, 1);
    prev("a", "abab", 1, 0, 1);
    prev("a", "abab", 0, -1, -1);
    prev("x", "abab", 4, -1, -1);
    prev("a+", "aaa b", 3, 0, 3);
    prev("a+?", "aaa b", 3, 2, 3);
    prev("a|ab", "ab", 2, 0, 2);
    prev("ab|a", "xab", 3, 1, 3);
    prev("^a", "a\na", 3, 2, 3);
    prev("a$", "a\na", 3, 2, 3);
    prev("a$", "a\nb", 3, 0, 1);
    prev("\\bfoo\\b", "foo foo", 7, 4, 7);
    prev("\\bfoo\\b", "foo foo", 6, 0, 3);
    prev(".", "a\xE6\x97\xA5", 4, 1, 4);
    prev(".", "a\xE6\x97\xA5", 1, 0, 1);
    prev(".", "\xE6\x97", 2, 1, 2);
    prev("..", "\xE6\x97", 2, 0, 2);
    prev("\\x80", "a\x80", 2, 1, 2);
    prev(
        "[^x]+",
        "ab\x80"
        "c",
        4, 3, 4
    );
    prev("", "abc", 2, 2, 2);
    prev("b*", "abb", 3, 1, 3);
    const int64_t g1[] = { 0, 0, 5, 6, 6, 9 };
    check_prev("(a)(b+)", str("xabb abbb"), 9, 5, 9, g1, 3);
    const int64_t g2[] = { 0, 0, 5, 6, 6, 8 };
    check_prev("(a)(b+)", str("xabb abbb"), 8, 5, 8, g2, 3);
    const int64_t g3[] = { 0, 0, 1, 2, 2, 4 };
    check_prev("(a)(b+)", str("xabb abbb"), 5, 1, 4, g3, 3);
    const int64_t g4[] = { 0, 0, 0, 1, 1, 2 };
    check_prev("(a|ab)(b|)", str("ab"), 2, 0, 2, g4, 3);
    Regex* re = compile_ok(str("a+"));
    RegexFixture fx;
    regex_fixture_init(&fx, str("aaaa baaa"), 2);
    RegexMatch m = { 0 };
    TEST_ASSERT(
        regex_find_prev(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 9, .bound_offset = 7 },
            &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 7, 9);
    TEST_ASSERT(
        regex_find_prev(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 4, .bound_offset = 2 },
            &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 2, 4);
    TEST_ASSERT(
        regex_find_prev(
            allocator_heap(), re, fx.text, (RegexRangeSpec){ .from_offset = 5, .bound_offset = 4 },
            &m
        )
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        regex_find_prev(
            allocator_heap(), re, fx.text,
            (RegexRangeSpec){ .from_offset = 100, .bound_offset = 0 }, &m
        )
        == STATUS_OK
    );
    expect_span(m.group[0], 6, 9);
    regex_fixture_destroy(&fx);
    regex_destroy(re);
}

static RegexStep run_stepped(
    const Regex* re,
    RegexDir dir,
    TextSource text,
    uint64_t from,
    uint64_t bound,
    uint64_t budget_bytes,
    uint32_t* out_steps,
    RegexMatch* out
) {
    RegexSearch* s = nullptr;
    RegexSearchSpec spec = {
        .direction = dir,
        .from_offset = from,
        .bound_offset = bound,
        .anchored = false,
    };
    TEST_ASSERT(regex_search_create(allocator_heap(), re, spec, &s) == STATUS_OK);
    RegexBudget budget = { .max_bytes = budget_bytes, .deadline_ns = 0 };
    uint32_t steps = 0;
    RegexStep r = REGEX_STEP_MORE;
    while (r == REGEX_STEP_MORE) {
        r = regex_search_step(s, text, budget);
        steps += 1;
        TEST_ASSERT(steps < 100000);
    }
    if (r == REGEX_STEP_FOUND) {
        *out = regex_search_match(s);
    }
    regex_search_destroy(s);
    *out_steps = steps;
    return r;
}

static void test_resumable_stepping(void) {
    ByteSlice text = str("some text with \xE6\x97\xA5\xE6\x9C\xAC and the foo123bar token here");
    const char* pats[] = { "foo(\\d+)bar", "\\w+ here", "t.n", "zzz", "foo", "e$", "" };
    for (uint32_t p = 0; p < 7; p += 1) {
        Regex* re = nullptr;
        RegexError err = { 0 };
        if (regex_compile(allocator_heap(), str(pats[p]), &re, &err) != STATUS_OK) {
            continue;
        }
        for (uint32_t c = 0; c < CHUNK_SIZE_COUNT; c += 1) {
            RegexFixture fx;
            regex_fixture_init(&fx, text, CHUNK_SIZES[c]);
            RegexMatch want = { 0 };
            uint32_t steps = 0;
            RegexStep rw =
                run_stepped(re, REGEX_DIR_FORWARD, fx.text, 0, text.len, UINT64_MAX, &steps, &want);
            TEST_ASSERT(steps == 1);
            for (uint64_t budget = 1; budget <= 7; budget += 3) {
                RegexMatch got = { 0 };
                RegexStep rg =
                    run_stepped(re, REGEX_DIR_FORWARD, fx.text, 0, text.len, budget, &steps, &got);
                TEST_ASSERT(rg == rw);
                if (rg == REGEX_STEP_FOUND) {
                    TEST_ASSERT(memcmp(&got, &want, sizeof(RegexMatch)) == 0);
                }
                if (budget == 1 && pats[p][0] != '\0') {
                    TEST_ASSERT(steps > 1);
                }
                RegexMatch bw_want = { 0 };
                RegexMatch bw_got = { 0 };
                uint32_t bsteps = 0;
                RegexStep bw = run_stepped(
                    re, REGEX_DIR_BACKWARD, fx.text, text.len, 0, UINT64_MAX, &bsteps, &bw_want
                );
                RegexStep bg = run_stepped(
                    re, REGEX_DIR_BACKWARD, fx.text, text.len, 0, budget, &bsteps, &bw_got
                );
                TEST_ASSERT(bw == bg);
                if (bw == REGEX_STEP_FOUND) {
                    TEST_ASSERT(memcmp(&bw_got, &bw_want, sizeof(RegexMatch)) == 0);
                }
            }
            regex_fixture_destroy(&fx);
        }
        regex_destroy(re);
    }
}

static void test_prefix_scan_and_deadline(void) {
    ByteBuffer* hay = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &hay) == STATUS_OK);
    for (uint32_t i = 0; i < 300; i += 1) {
        TEST_ASSERT(byte_buffer_append(hay, SLICE_LIT("x")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(hay, SLICE_LIT("fooba")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(hay, SLICE_LIT("foobar!")) == STATUS_OK);
    ByteSlice text = byte_buffer_slice(hay);
    Regex* re = compile_ok(str("foobar"));
    TEST_ASSERT(regex_prefix(re).len == 6);
    for (uint32_t c = 0; c < CHUNK_SIZE_COUNT; c += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[c]);
        RegexMatch m = { 0 };
        uint32_t steps = 0;
        TEST_ASSERT(
            run_stepped(re, REGEX_DIR_FORWARD, fx.text, 0, text.len, 16, &steps, &m)
            == REGEX_STEP_FOUND
        );
        expect_span(m.group[0], 305, 311);
        TEST_ASSERT(steps > 1);

        RegexSearch* s = nullptr;
        RegexSearchSpec spec = {
            .direction = REGEX_DIR_FORWARD,
            .from_offset = 0,
            .bound_offset = text.len,
            .anchored = false,
        };
        TEST_ASSERT(regex_search_create(allocator_heap(), re, spec, &s) == STATUS_OK);
        RegexBudget past = { .max_bytes = UINT64_MAX, .deadline_ns = 1 };
        TEST_ASSERT(regex_search_step(s, fx.text, past) == REGEX_STEP_MORE);
        TEST_ASSERT(regex_search_step(s, fx.text, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_FOUND);
        expect_span(regex_search_match(s).group[0], 305, 311);
        regex_search_destroy(s);
        regex_fixture_destroy(&fx);
    }
    regex_destroy(re);

    re = compile_ok(str("a(b)c"));
    TEST_ASSERT(regex_prefix(re).len == 3);
    regex_destroy(re);
    re = compile_ok(str("a|b"));
    TEST_ASSERT(regex_prefix(re).len == 0);
    regex_destroy(re);
    re = compile_ok(str("\xE6\x97\xA5x*"));
    TEST_ASSERT(regex_prefix(re).len == 3);
    regex_destroy(re);
    re = compile_ok(str("^abc"));
    TEST_ASSERT(regex_prefix(re).len == 0);
    regex_destroy(re);
    byte_buffer_destroy(hay);
}

static uint32_t collect(const char* pat, ByteSlice text, uint64_t chunk, uint64_t spans[][2]) {
    Regex* re = compile_ok(str(pat));
    RegexFixture fx;
    regex_fixture_init(&fx, text, chunk);
    RegexIter* it = nullptr;
    TEST_ASSERT(regex_iter_create(allocator_heap(), re, 0, text.len, &it) == STATUS_OK);
    uint32_t n = 0;
    RegexMatch m = { 0 };
    RegexBudget tiny = { .max_bytes = 2, .deadline_ns = 0 };
    for (;;) {
        RegexStep st = regex_iter_next(it, fx.text, tiny, &m);
        if (st == REGEX_STEP_MORE) {
            continue;
        }
        if (st == REGEX_STEP_NOT_FOUND) {
            break;
        }
        spans[n][0] = m.group[0].start;
        spans[n][1] = m.group[0].end;
        n += 1;
        TEST_ASSERT(n < 64);
    }
    TEST_ASSERT(regex_iter_next(it, fx.text, tiny, &m) == REGEX_STEP_NOT_FOUND);
    regex_iter_destroy(it);
    regex_fixture_destroy(&fx);
    regex_destroy(re);
    return n;
}

static void test_iteration(void) {
    for (uint32_t c = 0; c < CHUNK_SIZE_COUNT; c += 1) {
        uint64_t sp[64][2] = { 0 };
        uint32_t n = collect("a*", str("baac"), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 3);
        TEST_ASSERT(sp[0][0] == 0 && sp[0][1] == 0);
        TEST_ASSERT(sp[1][0] == 1 && sp[1][1] == 3);
        TEST_ASSERT(sp[2][0] == 4 && sp[2][1] == 4);

        n = collect("x*", str("\xE6\x97\xA5"), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 2);
        TEST_ASSERT(sp[0][0] == 0 && sp[1][0] == 3);

        n = collect("x*", str("\x80\x80"), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 3);
        TEST_ASSERT(sp[1][0] == 1 && sp[2][0] == 2);

        n = collect("\\d+", str("a1b22c333"), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 3);
        TEST_ASSERT(sp[0][0] == 1 && sp[0][1] == 2);
        TEST_ASSERT(sp[1][0] == 3 && sp[1][1] == 5);
        TEST_ASSERT(sp[2][0] == 6 && sp[2][1] == 9);

        n = collect("$", str("a\nb\n"), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 3);
        TEST_ASSERT(sp[0][0] == 1 && sp[1][0] == 3 && sp[2][0] == 4);

        n = collect("", str("ab"), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 3);

        n = collect("a", str(""), CHUNK_SIZES[c], sp);
        TEST_ASSERT(n == 0);
    }

    Regex* re = compile_ok(str("o"));
    RegexFixture fx;
    regex_fixture_init(&fx, str("foo boo"), 2);
    RegexIter* it = nullptr;
    TEST_ASSERT(regex_iter_create(allocator_heap(), re, 2, 6, &it) == STATUS_OK);
    RegexMatch m = { 0 };
    TEST_ASSERT(regex_iter_next(it, fx.text, REGEX_BUDGET_UNLIMITED, &m) == REGEX_STEP_FOUND);
    expect_span(m.group[0], 2, 3);
    TEST_ASSERT(regex_iter_next(it, fx.text, REGEX_BUDGET_UNLIMITED, &m) == REGEX_STEP_FOUND);
    expect_span(m.group[0], 5, 6);
    TEST_ASSERT(regex_iter_next(it, fx.text, REGEX_BUDGET_UNLIMITED, &m) == REGEX_STEP_NOT_FOUND);
    regex_iter_destroy(it);
    regex_fixture_destroy(&fx);
    regex_destroy(re);
}

static void test_expand(void) {
    Regex* re = compile_ok(str("(\\w+)@(\\w+)(x)?"));
    ByteSlice text = str("mail bob@host now");
    RegexFixture fx;
    regex_fixture_init(&fx, text, 2);
    RegexMatch m = { 0 };
    TEST_ASSERT(
        regex_find_next(
            allocator_heap(), re, fx.text,
            (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &m
        )
        == STATUS_OK
    );
    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &out) == STATUS_OK);
    ByteSlice tmpl = str("[$2/$1|$0|$$|$3|$7|$x|$");
    TEST_ASSERT(regex_expand(out, tmpl, &m, fx.text) == STATUS_OK);
    ByteSlice want = str("[host/bob|bob@host|$|||$x|$");
    TEST_ASSERT(slice_eq(byte_buffer_slice(out), want));
    byte_buffer_destroy(out);
    regex_fixture_destroy(&fx);
    regex_destroy(re);
}

static void test_error_message_text(void) {
    for (uint8_t k = 0; k <= REGEX_ERR_TOO_LARGE; k += 1) {
        TEST_ASSERT(regex_error_message((RegexErrorKind)k).len > 0);
    }
}

static void test_null_safety_and_anchored(void) {
    regex_destroy(nullptr);
    regex_search_destroy(nullptr);
    regex_iter_destroy(nullptr);
    TEST_ASSERT(regex_group_count(nullptr) == 0);
    TEST_ASSERT(regex_prefix(nullptr).len == 0);
    TEST_ASSERT(regex_search_pos(nullptr) == 0);
    TEST_ASSERT(regex_iter_pos(nullptr) == 0);

    Regex* re = compile_ok(str("foo"));
    ByteSlice text = str("xxfooyy");
    TextSource src = text_source_from_slice(&text);
    RegexSearch* s = nullptr;
    RegexSearchSpec start_spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = 0,
        .bound_offset = text.len,
        .anchored = true,
    };
    TEST_ASSERT(regex_search_create(allocator_heap(), re, start_spec, &s) == STATUS_OK);
    TEST_ASSERT(regex_search_step(s, src, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_NOT_FOUND);
    RegexRangeSpec range = { .from_offset = 0, .bound_offset = text.len };
    regex_search_reset(s, REGEX_DIR_FORWARD, range);
    TEST_ASSERT(regex_search_step(s, src, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_FOUND);
    expect_span(regex_search_match(s).group[0], 2, 5);
    regex_search_destroy(s);

    RegexSearchSpec match_spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = 2,
        .bound_offset = text.len,
        .anchored = true,
    };
    TEST_ASSERT(regex_search_create(allocator_heap(), re, match_spec, &s) == STATUS_OK);
    TEST_ASSERT(regex_search_step(s, src, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_FOUND);
    expect_span(regex_search_match(s).group[0], 2, 5);
    regex_search_destroy(s);
    regex_destroy(re);
}

int main(void) {
    static const TestCase cases[] = {
        { "errors", test_errors },
        { "nesting_and_size_caps", test_nesting_and_size_caps },
        { "literals_and_escapes", test_literals_and_escapes },
        { "quantifiers", test_quantifiers },
        { "alternation_priority", test_alternation_priority },
        { "captures", test_captures },
        { "classes", test_classes },
        { "anchors", test_anchors },
        { "utf8", test_utf8 },
        { "fragmented_boundaries", test_fragmented_boundaries },
        { "range_bounds", test_range_bounds },
        { "backward", test_backward },
        { "resumable_stepping", test_resumable_stepping },
        { "prefix_scan_and_deadline", test_prefix_scan_and_deadline },
        { "iteration", test_iteration },
        { "expand", test_expand },
        { "error_message_text", test_error_message_text },
        { "null_safety_and_anchored", test_null_safety_and_anchored },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
