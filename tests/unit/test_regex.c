/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-29
 */
#include "regex_test_util.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex.h"
#include "test_harness.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

constexpr u64 CHUNK_SIZES[] = { 0, 1, 2, 3, 5 };
constexpr u32 CHUNK_SIZE_COUNT = 5;

typedef struct {
    i64 start;
    i64 end;
    const i64* groups;
    u32 ngroups;
} PrevExpect;

typedef struct {
    RegexDir direction;
    u64 from;
    u64 bound;
    u64 budget_bytes;
} StepRequest;

/**
 * wrap a null-terminated C string literal into a ByteSlice.
 *
 * @param text null-terminated input string
 * @return byte slice viewing text
 */
static ByteSlice str(const char* text) {
    return slice_from_cstr(text);
}

/**
 * compile pattern and assert compilation succeeds.
 *
 * @param pattern regex pattern bytes
 * @return newly compiled regex handle owned by the caller
 */
static Regex* compile_ok(ByteSlice pattern) {
    Regex* regex = nullptr;
    RegexError err = { 0 };
    TEST_ASSERT(regex_compile(test_allocator(), pattern, &regex, &err) == STATUS_OK);
    TEST_ASSERT(regex != nullptr);
    return regex;
}

/**
 * assert pattern fails compilation with the expected error kind and offset.
 *
 * @param pattern invalid regex pattern bytes
 * @param kind expected RegexErrorKind value
 * @param offset expected byte offset of the syntax error
 */
static void expect_error(ByteSlice pattern, RegexErrorKind kind, u64 offset) {
    Regex* regex = nullptr;
    RegexError err = { 0 };
    TEST_ASSERT(regex_compile(test_allocator(), pattern, &regex, &err) == STATUS_ERR_INVALID);
    TEST_ASSERT(regex == nullptr);
    TEST_ASSERT(err.kind == kind);
    TEST_ASSERT(err.offset == offset);
    TEST_ASSERT(regex_error_message(kind).len > 0);
}

/**
 * assert pattern compiles cleanly and immediately release it.
 *
 * @param pattern regex pattern bytes
 */
static void expect_ok(ByteSlice pattern) {
    Regex* regex = compile_ok(pattern);
    regex_destroy(regex);
}

/**
 * report whether span equals the expected half-open byte range or unset sentinel.
 *
 * @param span actual capture span from regex matching
 * @param start expected start offset, or negative when span must be unset
 * @param end expected end offset when start is non-negative
 * @return true when span matches expectations
 */
static bool span_matches(RegexSpan span, i64 start, i64 end) {
    if (start < 0) {
        return !span.set;
    }
    return span.set && static_cast(i64, span.start) == start && static_cast(i64, span.end) == end;
}

/**
 * assert span matches the expected range or unset sentinel.
 *
 * @param span actual capture span
 * @param start expected start offset, or negative for unset
 * @param end expected end offset
 */
static void expect_span(RegexSpan span, i64 start, i64 end) {
    TEST_ASSERT(span_matches(span, start, end));
}

/**
 * assert span matches expectations, logging the failing pattern on mismatch.
 *
 * @param pattern pattern bytes reported on failure
 * @param span actual capture span
 * @param start expected start offset, or negative for unset
 * @param end expected end offset
 */
static void expect_span_in(ByteSlice pattern, RegexSpan span, i64 start, i64 end) {
    if (!span_matches(span, start, end)) {
        fprintf(
            stderr, "pattern %.*s: got %d %" PRIu64 "..%" PRIu64 " want %" PRId64 "..%" PRId64 "\n",
            static_cast(i32, pattern.len), reinterpret_cast(const char*, pattern.ptr),
            static_cast(i32, span.set), span.start, span.end, start, end
        );
    }
    expect_span(span, start, end);
}

/**
 * verify forward matching across every configured piece chunking size.
 *
 * @param pattern regex pattern bytes
 * @param text input text to search
 * @param start expected match start offset, or negative when no match is expected
 * @param end expected match end offset
 */
static void check_find(ByteSlice pattern, ByteSlice text, i64 start, i64 end) {
    Regex* regex = compile_ok(pattern);
    for (u32 chunk_idx = 0; chunk_idx < CHUNK_SIZE_COUNT; chunk_idx += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[chunk_idx]);
        RegexMatch match = { 0 };
        ExecStatus status = regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &match
        );
        if (start < 0) {
            TEST_ASSERT(status == STATUS_ERR_NOT_FOUND);
        } else {
            TEST_ASSERT(status == STATUS_OK);
            expect_span_in(pattern, match.group[0], start, end);
        }
        regex_fixture_destroy(&fx);
    }
    regex_destroy(regex);
}

/**
 * run check_find using null-terminated pattern and text strings.
 *
 * @param pattern null-terminated regex pattern
 * @param text null-terminated input text
 * @param start expected match start offset, or negative for no match
 * @param end expected match end offset
 */
static void find(const char* pattern, const char* text, i64 start, i64 end) {
    check_find(str(pattern), str(text), start, end);
}

/**
 * verify capture group spans across every configured piece chunking size.
 *
 * @param pattern regex pattern bytes
 * @param text input text to search
 * @param spans flat array of expected start/end pairs per capture group
 * @param ngroups number of capture groups including group zero
 */
static void check_caps(ByteSlice pattern, ByteSlice text, const i64* spans, u32 ngroups) {
    Regex* regex = compile_ok(pattern);
    for (u32 chunk_idx = 0; chunk_idx < CHUNK_SIZE_COUNT; chunk_idx += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[chunk_idx]);
        RegexMatch match = { 0 };
        TEST_ASSERT(
            regex_find_next(
                test_allocator(), regex, fx.text,
                (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &match
            )
            == STATUS_OK
        );
        for (u32 group = 0; group < ngroups; group += 1) {
            expect_span_in(pattern, match.group[group], spans[2 * group], spans[2 * group + 1]);
        }
        regex_fixture_destroy(&fx);
    }
    regex_destroy(regex);
}

/**
 * verify backward matching and optional capture spans across all chunk sizes.
 *
 * @param pattern null-terminated regex pattern
 * @param text input text to search backward
 * @param from exclusive starting byte offset
 * @param expect expected primary span and optional capture group pairs
 */
static void check_prev(const char* pattern, ByteSlice text, u64 from, PrevExpect expect) {
    Regex* regex = compile_ok(str(pattern));
    for (u32 chunk_idx = 0; chunk_idx < CHUNK_SIZE_COUNT; chunk_idx += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[chunk_idx]);
        RegexMatch match = { 0 };
        ExecStatus status = regex_find_prev(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = from, .bound_offset = 0 }, &match
        );
        if (expect.start < 0) {
            TEST_ASSERT(status == STATUS_ERR_NOT_FOUND);
        } else {
            TEST_ASSERT(status == STATUS_OK);
            expect_span_in(str(pattern), match.group[0], expect.start, expect.end);
            for (u32 group = 1; group < expect.ngroups; group += 1) {
                expect_span_in(
                    str(pattern), match.group[group], expect.groups[2 * group],
                    expect.groups[2 * group + 1]
                );
            }
        }
        regex_fixture_destroy(&fx);
    }
    regex_destroy(regex);
}

/**
 * run check_prev for a primary match span without extra capture assertions.
 *
 * @param pattern null-terminated regex pattern
 * @param text null-terminated input text
 * @param from exclusive starting byte offset
 * @param start expected match start offset, or negative for no match
 * @param end expected match end offset
 */
static void prev(const char* pattern, const char* text, u64 from, i64 start, i64 end) {
    PrevExpect expect = { .start = start, .end = end, .groups = nullptr, .ngroups = 0 };
    check_prev(pattern, str(text), from, expect);
}

/**
 * verify all syntax error kinds, offsets, and accepted edge-case patterns.
 */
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

/**
 * verify nesting depth, bytecode size, and pattern length limits.
 */
static void test_nesting_size_caps(void) {
    ByteBuffer* pattern = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &pattern) == STATUS_OK);
    for (u32 index = 0; index < REGEX_MAX_NEST; index += 1) {
        TEST_ASSERT(byte_buffer_append(pattern, SLICE_LIT("(?:")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(pattern, SLICE_LIT("a")) == STATUS_OK);
    for (u32 index = 0; index < REGEX_MAX_NEST; index += 1) {
        TEST_ASSERT(byte_buffer_append(pattern, SLICE_LIT(")")) == STATUS_OK);
    }
    expect_ok(byte_buffer_slice(pattern));
    byte_buffer_destroy(pattern);

    pattern = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &pattern) == STATUS_OK);
    for (u32 index = 0; index < REGEX_MAX_NEST + 1; index += 1) {
        TEST_ASSERT(byte_buffer_append(pattern, SLICE_LIT("(?:")) == STATUS_OK);
    }
    expect_error(byte_buffer_slice(pattern), REGEX_ERR_NESTING, 3ULL * REGEX_MAX_NEST);
    byte_buffer_destroy(pattern);

    expect_error(str("(a{1000}){1000}"), REGEX_ERR_TOO_LARGE, 0);
    expect_error(str("(?:(?:(?:(?:){1000}){1000}){1000}){1000}"), REGEX_ERR_TOO_LARGE, 0);
    pattern = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &pattern) == STATUS_OK);
    for (u32 index = 0; index < 66; index += 1) {
        TEST_ASSERT(byte_buffer_append(pattern, SLICE_LIT("a{1000}")) == STATUS_OK);
    }
    expect_error(byte_buffer_slice(pattern), REGEX_ERR_TOO_LARGE, 0);
    byte_buffer_destroy(pattern);
    expect_ok(str("[a-z]{1000}"));

    pattern = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &pattern) == STATUS_OK);
    for (u32 index = 0; index < REGEX_MAX_PATTERN + 1; index += 1) {
        TEST_ASSERT(byte_buffer_append(pattern, SLICE_LIT("a")) == STATUS_OK);
    }
    expect_error(byte_buffer_slice(pattern), REGEX_ERR_TOO_LONG, 0);
    byte_buffer_destroy(pattern);

    ByteBuffer* long_alt = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &long_alt) == STATUS_OK);
    for (u32 index = 0; index < 5000; index += 1) {
        TEST_ASSERT(byte_buffer_append(long_alt, SLICE_LIT("a|")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(long_alt, SLICE_LIT("b")) == STATUS_OK);
    expect_ok(byte_buffer_slice(long_alt));
    byte_buffer_destroy(long_alt);
}

/**
 * verify literal bytes, escape sequences, dot behavior, and unclosed brace literals.
 */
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

/**
 * verify greedy, lazy, bounded, and nested quantifiers.
 */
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

/**
 * verify leftmost-first alternation priority rules.
 */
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

/**
 * verify capture group tracking including optional, nested, repeated, and nine groups.
 */
static void test_captures(void) {
    const i64 one[] = { 1, 6, 1, 3, 3, 6 };
    check_caps(str("(a+)(b+)"), str("xaabbb"), one, 3);
    const i64 opt[] = { 0, 1, 0, 1, -1, -1 };
    check_caps(str("(a)(b)?"), str("ac"), opt, 3);
    const i64 prio[] = { 0, 4, 0, 1, 1, 4 };
    check_caps(str("(a|ab)(c|bcd)"), str("abcd"), prio, 3);
    check_caps(str("((b)|a)*"), str("bab"), (const i64[]){ 0, 3, 2, 3, 2, 3 }, 3);
    check_caps(str("(a(b))c"), str("abc"), (const i64[]){ 0, 3, 0, 2, 1, 2 }, 3);
    const i64 last[] = { 0, 3, 2, 3 };
    check_caps(str("(?:(.))+"), str("abc"), last, 2);
    const i64 nocap[] = { 0, 2, -1, -1 };
    check_caps(str("(?:a)b|(c)"), str("ab"), nocap, 2);
    check_caps(str("(?:(x)|(a))"), str("a"), (const i64[]){ 0, 1, -1, -1, 0, 1 }, 3);
    const i64 nine[] = { 0, 9, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9 };
    check_caps(str("(a)(b)(c)(d)(e)(f)(g)(h)(i)"), str("abcdefghi"), nine, 10);
}

/**
 * verify bracket character classes, negation, escapes, and shorthand classes.
 */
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

/**
 * verify line and word boundary zero-width assertions.
 */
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

/**
 * verify matching over invalid, truncated, overlong, and surrogate UTF-8 byte sequences.
 */
static void check_utf8_invalid_bytes(void) {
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

/**
 * verify UTF-8 codepoint matching alongside raw invalid byte escapes.
 */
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
    check_utf8_invalid_bytes();
}

/**
 * verify matches remain identical when multibyte characters span piece boundaries.
 */
static void test_fragmented_boundaries(void) {
    ByteSlice text = str("ab\xE6\x97\xA5 foo_bar\xF0\x9F\x98\x80z \xE6\x97 end");
    Regex* regex = compile_ok(str("foo_bar.z"));
    for (u64 chunk = 1; chunk < 9; chunk += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, chunk);
        TEST_ASSERT(regex_fixture_chunk_count(&fx) > 1);
        RegexMatch match = { 0 };
        TEST_ASSERT(
            regex_find_next(
                test_allocator(), regex, fx.text,
                (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &match
            )
            == STATUS_OK
        );
        expect_span(match.group[0], 6, 18);
        regex_fixture_destroy(&fx);
    }
    regex_destroy(regex);
    find("\\w+\\b", "ab\xE6\x97\xA5 foo", 0, 2);
}

/**
 * verify start-of-line anchor behavior inside non-zero forward search ranges.
 */
static void check_anchored_bounds(void) {
    Regex* regex = compile_ok(str("^b"));
    RegexFixture fx;
    RegexMatch match = { 0 };
    regex_fixture_init(&fx, str("a\nb"), 1);
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 2, .bound_offset = 3 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 2, 3);
    regex_fixture_destroy(&fx);
    regex_destroy(regex);

    regex = compile_ok(str("^a"));
    regex_fixture_init(&fx, str("xa"), 1);
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 1, .bound_offset = 2 }, &match
        )
        == STATUS_ERR_NOT_FOUND
    );
    regex_fixture_destroy(&fx);
    regex_destroy(regex);
}

/**
 * verify forward search range bounds clamp, reject inverted ranges, and honor anchors.
 */
static void test_range_bounds(void) {
    Regex* regex = compile_ok(str("a+"));
    RegexFixture fx;
    regex_fixture_init(&fx, str("aaaa baaa"), 2);
    RegexMatch match = { 0 };
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 2, .bound_offset = 9 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 2, 4);
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 0, .bound_offset = 3 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 0, 3);
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 4, .bound_offset = 6 }, &match
        )
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 5, .bound_offset = 4 }, &match
        )
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 6, .bound_offset = 100 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 6, 9);
    regex_fixture_destroy(&fx);
    regex_destroy(regex);

    check_anchored_bounds();
}

/**
 * verify backward search honors lower bounds, inverted bounds, and clamped origins.
 */
static void check_backward_bounds(void) {
    Regex* regex = compile_ok(str("a+"));
    RegexFixture fx;
    regex_fixture_init(&fx, str("aaaa baaa"), 2);
    RegexMatch match = { 0 };
    TEST_ASSERT(
        regex_find_prev(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 9, .bound_offset = 7 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 7, 9);
    TEST_ASSERT(
        regex_find_prev(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 4, .bound_offset = 2 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 2, 4);
    TEST_ASSERT(
        regex_find_prev(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 5, .bound_offset = 4 }, &match
        )
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(
        regex_find_prev(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 100, .bound_offset = 0 }, &match
        )
        == STATUS_OK
    );
    expect_span(match.group[0], 6, 9);
    regex_fixture_destroy(&fx);
    regex_destroy(regex);
}

/**
 * verify backward regex search semantics, captures, UTF-8 handling, and bounds.
 */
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
    const i64 g1[] = { 0, 0, 5, 6, 6, 9 };
    check_prev("(a)(b+)", str("xabb abbb"), 9, (PrevExpect){ 5, 9, g1, 3 });
    const i64 g2[] = { 0, 0, 5, 6, 6, 8 };
    check_prev("(a)(b+)", str("xabb abbb"), 8, (PrevExpect){ 5, 8, g2, 3 });
    const i64 g3[] = { 0, 0, 1, 2, 2, 4 };
    check_prev("(a)(b+)", str("xabb abbb"), 5, (PrevExpect){ 1, 4, g3, 3 });
    const i64 g4[] = { 0, 0, 0, 1, 1, 2 };
    check_prev("(a|ab)(b|)", str("ab"), 2, (PrevExpect){ 0, 2, g4, 3 });
    check_backward_bounds();
}

/**
 * drive a resumable regex search to completion under the requested byte budget.
 *
 * @param regex compiled regex pattern
 * @param text text source to search
 * @param request direction, offsets, and per-step byte budget
 * @param out_steps output receiving the number of step calls executed
 * @param out output receiving the final match when found
 * @return terminal RegexStep result
 */
static RegexStep run_stepped(
    const Regex* regex,
    TextSource text,
    StepRequest request,
    u32* out_steps,
    RegexMatch* out
) {
    RegexSearch* search = nullptr;
    RegexSearchSpec spec = {
        .direction = request.direction,
        .from_offset = request.from,
        .bound_offset = request.bound,
        .anchored = false,
    };
    TEST_ASSERT(regex_search_create(test_allocator(), regex, spec, &search) == STATUS_OK);
    RegexBudget budget = { .max_bytes = request.budget_bytes, .deadline_ns = 0 };
    u32 steps = 0;
    RegexStep result = REGEX_STEP_MORE;
    while (result == REGEX_STEP_MORE) {
        result = regex_search_step(search, text, budget);
        steps += 1;
        TEST_ASSERT(steps < 100000);
    }
    if (result == REGEX_STEP_FOUND) {
        *out = regex_search_match(search);
    }
    regex_search_destroy(search);
    *out_steps = steps;
    return result;
}

/**
 * verify tiny-budget resumable searches produce identical forward and backward matches.
 */
static void test_resumable_stepping(void) {
    ByteSlice text = str("some text with \xE6\x97\xA5\xE6\x9C\xAC and the foo123bar token here");
    const char* pats[] = { "foo(\\d+)bar", "\\w+ here", "t.n", "zzz", "foo", "e$", "" };
    for (u32 pat_idx = 0; pat_idx < 7; pat_idx += 1) {
        Regex* regex = nullptr;
        RegexError err = { 0 };
        if (regex_compile(test_allocator(), str(pats[pat_idx]), &regex, &err) != STATUS_OK) {
            continue;
        }
        for (u32 chunk_idx = 0; chunk_idx < CHUNK_SIZE_COUNT; chunk_idx += 1) {
            RegexFixture fx;
            regex_fixture_init(&fx, text, CHUNK_SIZES[chunk_idx]);
            RegexMatch want = { 0 };
            u32 steps = 0;
            StepRequest fwd_full = { REGEX_DIR_FORWARD, 0, text.len, UINT64_MAX };
            RegexStep rw = run_stepped(regex, fx.text, fwd_full, &steps, &want);
            TEST_ASSERT(steps == 1);
            for (u64 budget = 1; budget <= 7; budget += 3) {
                RegexMatch got = { 0 };
                StepRequest fwd_part = { REGEX_DIR_FORWARD, 0, text.len, budget };
                RegexStep rg = run_stepped(regex, fx.text, fwd_part, &steps, &got);
                TEST_ASSERT(rg == rw);
                if (rg == REGEX_STEP_FOUND) {
                    TEST_ASSERT(memcmp(&got, &want, sizeof(RegexMatch)) == 0);
                }
                if (budget == 1 && pats[pat_idx][0] != '\0') {
                    TEST_ASSERT(steps > 1);
                }
                RegexMatch bw_want = { 0 };
                RegexMatch bw_got = { 0 };
                u32 bsteps = 0;
                StepRequest bwd_full = { REGEX_DIR_BACKWARD, text.len, 0, UINT64_MAX };
                StepRequest bwd_part = { REGEX_DIR_BACKWARD, text.len, 0, budget };
                RegexStep bw = run_stepped(regex, fx.text, bwd_full, &bsteps, &bw_want);
                RegexStep bg = run_stepped(regex, fx.text, bwd_part, &bsteps, &bw_got);
                TEST_ASSERT(bw == bg);
                if (bw == REGEX_STEP_FOUND) {
                    TEST_ASSERT(memcmp(&bw_got, &bw_want, sizeof(RegexMatch)) == 0);
                }
            }
            regex_fixture_destroy(&fx);
        }
        regex_destroy(regex);
    }
}

/**
 * verify literal prefix extraction, budgeted prefix scanning, and deadline suspension.
 */
static void test_prefix_deadline(void) {
    ByteBuffer* hay = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &hay) == STATUS_OK);
    for (u32 index = 0; index < 300; index += 1) {
        TEST_ASSERT(byte_buffer_append(hay, SLICE_LIT("x")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(hay, SLICE_LIT("fooba")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(hay, SLICE_LIT("foobar!")) == STATUS_OK);
    ByteSlice text = byte_buffer_slice(hay);
    Regex* regex = compile_ok(str("foobar"));
    TEST_ASSERT(regex_prefix(regex).len == 6);
    for (u32 chunk_idx = 0; chunk_idx < CHUNK_SIZE_COUNT; chunk_idx += 1) {
        RegexFixture fx;
        regex_fixture_init(&fx, text, CHUNK_SIZES[chunk_idx]);
        RegexMatch match = { 0 };
        u32 steps = 0;
        StepRequest request = { REGEX_DIR_FORWARD, 0, text.len, 16 };
        TEST_ASSERT(run_stepped(regex, fx.text, request, &steps, &match) == REGEX_STEP_FOUND);
        expect_span(match.group[0], 305, 311);
        TEST_ASSERT(steps > 1);

        RegexSearch* search = nullptr;
        RegexSearchSpec spec = {
            .direction = REGEX_DIR_FORWARD,
            .from_offset = 0,
            .bound_offset = text.len,
            .anchored = false,
        };
        TEST_ASSERT(regex_search_create(test_allocator(), regex, spec, &search) == STATUS_OK);
        RegexBudget past = { .max_bytes = UINT64_MAX, .deadline_ns = 1 };
        TEST_ASSERT(regex_search_step(search, fx.text, past) == REGEX_STEP_MORE);
        TEST_ASSERT(regex_search_step(search, fx.text, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_FOUND);
        expect_span(regex_search_match(search).group[0], 305, 311);
        regex_search_destroy(search);
        regex_fixture_destroy(&fx);
    }
    regex_destroy(regex);

    regex = compile_ok(str("a(b)c"));
    TEST_ASSERT(regex_prefix(regex).len == 3);
    regex_destroy(regex);
    regex = compile_ok(str("a|b"));
    TEST_ASSERT(regex_prefix(regex).len == 0);
    regex_destroy(regex);
    regex = compile_ok(str("\xE6\x97\xA5x*"));
    TEST_ASSERT(regex_prefix(regex).len == 3);
    regex_destroy(regex);
    regex = compile_ok(str("^abc"));
    TEST_ASSERT(regex_prefix(regex).len == 0);
    regex_destroy(regex);
    byte_buffer_destroy(hay);
}

/**
 * collect all match start/end pairs yielded by regex_iter_next under a tiny budget.
 *
 * @param pattern null-terminated regex pattern
 * @param text input text to iterate
 * @param chunk fixture piece size
 * @param spans output array storing up to 64 match start/end pairs
 * @return total number of collected matches
 */
static u32 collect(const char* pattern, ByteSlice text, u64 chunk, u64 spans[][2]) {
    Regex* regex = compile_ok(str(pattern));
    RegexFixture fx;
    regex_fixture_init(&fx, text, chunk);
    RegexIter* iter = nullptr;
    TEST_ASSERT(regex_iter_create(test_allocator(), regex, 0, text.len, &iter) == STATUS_OK);
    u32 count = 0;
    RegexMatch match = { 0 };
    RegexBudget tiny = { .max_bytes = 2, .deadline_ns = 0 };
    for (;;) {
        RegexStep status = regex_iter_next(iter, fx.text, tiny, &match);
        if (status == REGEX_STEP_MORE) {
            continue;
        }
        if (status == REGEX_STEP_NOT_FOUND) {
            break;
        }
        spans[count][0] = match.group[0].start;
        spans[count][1] = match.group[0].end;
        count += 1;
        TEST_ASSERT(count < 64);
    }
    TEST_ASSERT(regex_iter_next(iter, fx.text, tiny, &match) == REGEX_STEP_NOT_FOUND);
    regex_iter_destroy(iter);
    regex_fixture_destroy(&fx);
    regex_destroy(regex);
    return count;
}

/**
 * verify regex iteration advances past empty matches, UTF-8 tokens, and subranges.
 */
static void test_iteration(void) {
    for (u32 chunk_idx = 0; chunk_idx < CHUNK_SIZE_COUNT; chunk_idx += 1) {
        u64 sp[64][2] = { 0 };
        u32 count = collect("a*", str("baac"), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 3);
        TEST_ASSERT(sp[0][0] == 0 && sp[0][1] == 0);
        TEST_ASSERT(sp[1][0] == 1 && sp[1][1] == 3);
        TEST_ASSERT(sp[2][0] == 4 && sp[2][1] == 4);

        count = collect("x*", str("\xE6\x97\xA5"), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 2);
        TEST_ASSERT(sp[0][0] == 0 && sp[1][0] == 3);

        count = collect("x*", str("\x80\x80"), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 3);
        TEST_ASSERT(sp[1][0] == 1 && sp[2][0] == 2);

        count = collect("\\d+", str("a1b22c333"), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 3);
        TEST_ASSERT(sp[0][0] == 1 && sp[0][1] == 2);
        TEST_ASSERT(sp[1][0] == 3 && sp[1][1] == 5);
        TEST_ASSERT(sp[2][0] == 6 && sp[2][1] == 9);

        count = collect("$", str("a\nb\n"), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 3);
        TEST_ASSERT(sp[0][0] == 1 && sp[1][0] == 3 && sp[2][0] == 4);

        count = collect("", str("ab"), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 3);

        count = collect("a", str(""), CHUNK_SIZES[chunk_idx], sp);
        TEST_ASSERT(count == 0);
    }

    Regex* regex = compile_ok(str("o"));
    RegexFixture fx;
    regex_fixture_init(&fx, str("foo boo"), 2);
    RegexIter* iter = nullptr;
    TEST_ASSERT(regex_iter_create(test_allocator(), regex, 2, 6, &iter) == STATUS_OK);
    RegexMatch match = { 0 };
    TEST_ASSERT(regex_iter_next(iter, fx.text, REGEX_BUDGET_UNLIMITED, &match) == REGEX_STEP_FOUND);
    expect_span(match.group[0], 2, 3);
    TEST_ASSERT(regex_iter_next(iter, fx.text, REGEX_BUDGET_UNLIMITED, &match) == REGEX_STEP_FOUND);
    expect_span(match.group[0], 5, 6);
    TEST_ASSERT(
        regex_iter_next(iter, fx.text, REGEX_BUDGET_UNLIMITED, &match) == REGEX_STEP_NOT_FOUND
    );
    regex_iter_destroy(iter);
    regex_fixture_destroy(&fx);
    regex_destroy(regex);
}

/**
 * verify replacement template expansion handles groups, escapes, and trailing dollars.
 */
static void test_expand(void) {
    Regex* regex = compile_ok(str("(\\w+)@(\\w+)(x)?"));
    ByteSlice text = str("mail bob@host now");
    RegexFixture fx;
    regex_fixture_init(&fx, text, 2);
    RegexMatch match = { 0 };
    TEST_ASSERT(
        regex_find_next(
            test_allocator(), regex, fx.text,
            (RegexRangeSpec){ .from_offset = 0, .bound_offset = text.len }, &match
        )
        == STATUS_OK
    );
    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &out) == STATUS_OK);
    ByteSlice tmpl = str("[$2/$1|$0|$$|$3|$7|$x|$");
    TEST_ASSERT(regex_expand(out, tmpl, &match, fx.text) == STATUS_OK);
    ByteSlice want = str("[host/bob|bob@host|$|||$x|$");
    TEST_ASSERT(slice_eq(byte_buffer_slice(out), want));
    byte_buffer_destroy(out);
    regex_fixture_destroy(&fx);
    regex_destroy(regex);
}

/**
 * verify every RegexErrorKind returns a non-empty diagnostic message.
 */
static void test_error_message_text(void) {
    for (u8 kind = 0; kind <= REGEX_ERR_TOO_LARGE; kind += 1) {
        TEST_ASSERT(regex_error_message(static_cast(RegexErrorKind, kind)).len > 0);
    }
}

/**
 * verify null handle safety and anchored search reset behavior.
 */
static void test_null_and_anchored(void) {
    regex_destroy(nullptr);
    regex_search_destroy(nullptr);
    regex_iter_destroy(nullptr);
    TEST_ASSERT(regex_group_count(nullptr) == 0);
    TEST_ASSERT(regex_prefix(nullptr).len == 0);
    TEST_ASSERT(regex_search_pos(nullptr) == 0);
    TEST_ASSERT(regex_iter_pos(nullptr) == 0);

    Regex* regex = compile_ok(str("foo"));
    ByteSlice text = str("xxfooyy");
    TextSource src = text_source_from_slice(&text);
    RegexSearch* search = nullptr;
    RegexSearchSpec start_spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = 0,
        .bound_offset = text.len,
        .anchored = true,
    };
    TEST_ASSERT(regex_search_create(test_allocator(), regex, start_spec, &search) == STATUS_OK);
    TEST_ASSERT(regex_search_step(search, src, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_NOT_FOUND);
    RegexRangeSpec range = { .from_offset = 0, .bound_offset = text.len };
    regex_search_reset(search, REGEX_DIR_FORWARD, range);
    TEST_ASSERT(regex_search_step(search, src, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_FOUND);
    expect_span(regex_search_match(search).group[0], 2, 5);
    regex_search_destroy(search);

    RegexSearchSpec match_spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = 2,
        .bound_offset = text.len,
        .anchored = true,
    };
    TEST_ASSERT(regex_search_create(test_allocator(), regex, match_spec, &search) == STATUS_OK);
    TEST_ASSERT(regex_search_step(search, src, REGEX_BUDGET_UNLIMITED) == REGEX_STEP_FOUND);
    expect_span(regex_search_match(search).group[0], 2, 5);
    regex_search_destroy(search);
    regex_destroy(regex);
}

/**
 * run all regex unit tests.
 *
 * @return zero on success
 */
int main(void) {
    static const TestCase cases[] = {
        { "errors", test_errors },
        { "nesting_and_size_caps", test_nesting_size_caps },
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
        { "prefix_scan_and_deadline", test_prefix_deadline },
        { "iteration", test_iteration },
        { "expand", test_expand },
        { "error_message_text", test_error_message_text },
        { "null_safety_and_anchored", test_null_and_anchored },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
