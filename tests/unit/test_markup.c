/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-10
 */

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/markup.h"
#include "test_harness.h"

#include <stdint.h>
#include <string.h>

constexpr uint32_t WIDE = 80;

static MarkupDoc render(Arena* arena, const char* md, uint32_t width) {
    TEST_ASSERT(arena_init(arena, 1U << 16) == STATUS_OK);
    MarkupOptions options = { .width = width, .max_lines = 64, .max_bytes = 4096 };
    MarkupDoc doc = { 0 };
    TEST_ASSERT(markup_render(arena, slice_from_cstr(md), options, &doc) == STATUS_OK);
    for (uint32_t i = 0; i < doc.count; i += 1U) {
        TEST_ASSERT(doc.lines[i].text.len == doc.lines[i].styles.len);
    }
    return doc;
}

static bool line_is(const MarkupDoc* doc, uint32_t index, const char* want) {
    return index < doc->count && slice_eq(doc->lines[index].text, slice_from_cstr(want));
}

static bool all_style(const MarkupDoc* doc, uint32_t index, uint8_t style) {
    const MarkupLine* line = &doc->lines[index];
    for (uint64_t i = 0; i < line->styles.len; i += 1U) {
        if (line->styles.ptr[i] != style) {
            return false;
        }
    }
    return true;
}

/* true when the bytes of want inside line index carry exactly style. */
static bool span_style(const MarkupDoc* doc, uint32_t index, const char* want, uint8_t style) {
    const MarkupLine* line = &doc->lines[index];
    uint64_t n = strlen(want);
    for (uint64_t at = 0; at + n <= line->text.len; at += 1U) {
        if (memcmp(line->text.ptr + at, want, n) != 0) {
            continue;
        }
        for (uint64_t i = 0; i < n; i += 1U) {
            if (line->styles.ptr[at + i] != style) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static void test_plain_text(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "first\r\nsecond\n\n\n\nthird\n\n", WIDE);
    TEST_ASSERT(doc.count == 4U);
    TEST_ASSERT(line_is(&doc, 0, "first") && line_is(&doc, 1, "second"));
    TEST_ASSERT(line_is(&doc, 2, "") && line_is(&doc, 3, "third"));
    TEST_ASSERT(all_style(&doc, 0, 0));
    arena_destroy(&arena);
}

static void test_empty_input(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "", WIDE);
    TEST_ASSERT(doc.count == 0);
    arena_destroy(&arena);
    doc = render(&arena, "\n  \n```\n```\n", WIDE);
    TEST_ASSERT(doc.count == 0);
    arena_destroy(&arena);
}

static void test_fenced_code(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "```c\nint x;\n\n\tif (x) {}\n```\nafter", WIDE);
    TEST_ASSERT(doc.count == 4U);
    TEST_ASSERT(line_is(&doc, 0, "int x;") && all_style(&doc, 0, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 1, ""));
    TEST_ASSERT(line_is(&doc, 2, "    if (x) {}") && all_style(&doc, 2, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 3, "after") && all_style(&doc, 3, 0));
    arena_destroy(&arena);
}

static void test_fence_ignores_markdown(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "~~~\n# not heading\n**x** `y`\n```\n~~~\n- item", WIDE);
    TEST_ASSERT(doc.count == 4U);
    TEST_ASSERT(line_is(&doc, 0, "# not heading") && all_style(&doc, 0, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 1, "**x** `y`"));
    TEST_ASSERT(line_is(&doc, 2, "```") && all_style(&doc, 2, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 3, "\xe2\x80\xa2 item"));
    arena_destroy(&arena);
}

static void test_unterminated_fence(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "```\nopen\nstill", WIDE);
    TEST_ASSERT(doc.count == 2U && all_style(&doc, 1, MARKUP_CODE));
    arena_destroy(&arena);
}

static void test_code_hard_wrap(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "```\nabcdefghij klmno\n```", 8);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "abcdefgh") && line_is(&doc, 1, "ij klmno"));
    arena_destroy(&arena);
}

static void test_inline_code(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "call `foo(1)` now, ``a ` b`` ok", WIDE);
    TEST_ASSERT(doc.count == 1U);
    TEST_ASSERT(line_is(&doc, 0, "call foo(1) now, a ` b ok"));
    TEST_ASSERT(span_style(&doc, 0, "foo(1)", MARKUP_CODE));
    TEST_ASSERT(span_style(&doc, 0, "a ` b", MARKUP_CODE));
    TEST_ASSERT(span_style(&doc, 0, "call ", 0));
    arena_destroy(&arena);
}

static void test_inline_code_unbalanced(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "tick ` alone and *star", WIDE);
    TEST_ASSERT(line_is(&doc, 0, "tick ` alone and *star"));
    TEST_ASSERT(all_style(&doc, 0, 0));
    arena_destroy(&arena);
}

static void test_bold_italic(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "a **bold** b *it* c ***both*** d **x *y* z**", WIDE);
    TEST_ASSERT(line_is(&doc, 0, "a bold b it c both d x y z"));
    TEST_ASSERT(span_style(&doc, 0, "bold", MARKUP_BOLD));
    TEST_ASSERT(span_style(&doc, 0, " b ", 0));
    TEST_ASSERT(span_style(&doc, 0, "it", MARKUP_ITALIC));
    TEST_ASSERT(span_style(&doc, 0, "both", MARKUP_BOLD | MARKUP_ITALIC));
    TEST_ASSERT(span_style(&doc, 0, "y", MARKUP_BOLD | MARKUP_ITALIC));
    TEST_ASSERT(span_style(&doc, 0, "x ", MARKUP_BOLD));
    arena_destroy(&arena);
}

static void test_code_beats_emphasis(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "**`a*b`** and 2 * 3 * 4 and \\*lit\\*", WIDE);
    TEST_ASSERT(line_is(&doc, 0, "a*b and 2 * 3 * 4 and *lit*"));
    TEST_ASSERT(span_style(&doc, 0, "a*b", MARKUP_BOLD | MARKUP_CODE));
    TEST_ASSERT(span_style(&doc, 0, "2 * 3 * 4", 0));
    arena_destroy(&arena);
}

static void test_headings(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "# Title\n\n### Sub *x* ###\n####### seven\n#nospace", WIDE);
    TEST_ASSERT(doc.count == 5U);
    TEST_ASSERT(line_is(&doc, 0, "Title") && all_style(&doc, 0, MARKUP_HEADING));
    TEST_ASSERT(line_is(&doc, 1, "") && line_is(&doc, 2, "Sub x"));
    TEST_ASSERT(span_style(&doc, 2, "x", MARKUP_HEADING | MARKUP_ITALIC));
    TEST_ASSERT(line_is(&doc, 3, "####### seven") && all_style(&doc, 3, 0));
    TEST_ASSERT(line_is(&doc, 4, "#nospace"));
    arena_destroy(&arena);
}

static void test_bullets(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "- one\n* two\n  + nested\n1. first\n10) tenth\n-dash", WIDE);
    TEST_ASSERT(doc.count == 6U);
    TEST_ASSERT(line_is(&doc, 0, "\xe2\x80\xa2 one"));
    TEST_ASSERT(line_is(&doc, 1, "\xe2\x80\xa2 two"));
    TEST_ASSERT(line_is(&doc, 2, "  \xe2\x80\xa2 nested"));
    TEST_ASSERT(line_is(&doc, 3, "1. first") && line_is(&doc, 4, "10) tenth"));
    TEST_ASSERT(line_is(&doc, 5, "-dash"));
    arena_destroy(&arena);
}

static void test_bullet_wrap_indent(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "- alpha beta gamma delta", 14);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "\xe2\x80\xa2 alpha beta"));
    TEST_ASSERT(line_is(&doc, 1, "  gamma delta"));
    arena_destroy(&arena);
}

static void test_prose_wrap(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "the quick brown fox jumps over the lazy dog", 16);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "the quick brown"));
    TEST_ASSERT(line_is(&doc, 1, "fox jumps over"));
    TEST_ASSERT(line_is(&doc, 2, "the lazy dog"));
    arena_destroy(&arena);
}

static void test_wrap_keeps_styles(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "plain **bold words here** tail", 12);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "plain bold") && span_style(&doc, 0, "bold", MARKUP_BOLD));
    TEST_ASSERT(line_is(&doc, 1, "words here") && all_style(&doc, 1, MARKUP_BOLD));
    TEST_ASSERT(line_is(&doc, 2, "tail") && all_style(&doc, 2, 0));
    arena_destroy(&arena);
}

static void test_long_word_and_utf8(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "abcdefghijkl", 5);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "abcde") && line_is(&doc, 2, "kl"));
    arena_destroy(&arena);
    doc = render(&arena, "h\xc3\xa9llo w\xc3\xb6rld \xe2\x82\xac\xe2\x82\xac\xe2\x82\xac", 5);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "h\xc3\xa9llo") && line_is(&doc, 1, "w\xc3\xb6rld"));
    TEST_ASSERT(line_is(&doc, 2, "\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac"));
    arena_destroy(&arena);
}

static void test_width_one(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(&arena, "ab cd\n- ef", 1);
    TEST_ASSERT(doc.count >= 4U);
    for (uint32_t i = 0; i < doc.count; i += 1U) {
        TEST_ASSERT(doc.lines[i].text.len <= 8U);
    }
    arena_destroy(&arena);
}

static void test_limits(void) {
    Arena arena = { 0 };
    TEST_ASSERT(arena_init(&arena, 1U << 16) == STATUS_OK);
    MarkupOptions lines = { .width = 20, .max_lines = 3, .max_bytes = 4096 };
    MarkupDoc doc = { 0 };
    ByteSlice md = slice_from_cstr("a\nb\nc\nd\ne\nf");
    TEST_ASSERT(markup_render(&arena, md, lines, &doc) == STATUS_OK);
    TEST_ASSERT(doc.count == 3U);
    MarkupOptions bytes = { .width = 20, .max_lines = 64, .max_bytes = 5 };
    TEST_ASSERT(markup_render(&arena, md, bytes, &doc) == STATUS_OK);
    TEST_ASSERT(doc.count == 5U);
    arena_destroy(&arena);
}

static void test_mixed_document(void) {
    Arena arena = { 0 };
    MarkupDoc doc = render(
        &arena, "# `foo`\n\n```c\nint foo(void);\n```\n\n**Returns:** an *int*.\n\n- a\n- b\n", WIDE
    );
    TEST_ASSERT(doc.count == 8U);
    TEST_ASSERT(
        line_is(&doc, 0, "foo") && span_style(&doc, 0, "foo", MARKUP_HEADING | MARKUP_CODE)
    );
    TEST_ASSERT(line_is(&doc, 1, "") && line_is(&doc, 2, "int foo(void);"));
    TEST_ASSERT(line_is(&doc, 3, "") && line_is(&doc, 4, "Returns: an int."));
    TEST_ASSERT(line_is(&doc, 5, "") && line_is(&doc, 6, "\xe2\x80\xa2 a"));
    arena_destroy(&arena);
}

static const TestCase CASES[] = {
    { "plain_text", test_plain_text },
    { "empty_input", test_empty_input },
    { "fenced_code", test_fenced_code },
    { "fence_ignores_markdown", test_fence_ignores_markdown },
    { "unterminated_fence", test_unterminated_fence },
    { "code_hard_wrap", test_code_hard_wrap },
    { "inline_code", test_inline_code },
    { "inline_code_unbalanced", test_inline_code_unbalanced },
    { "bold_italic", test_bold_italic },
    { "code_beats_emphasis", test_code_beats_emphasis },
    { "headings", test_headings },
    { "bullets", test_bullets },
    { "bullet_wrap_indent", test_bullet_wrap_indent },
    { "prose_wrap", test_prose_wrap },
    { "wrap_keeps_styles", test_wrap_keeps_styles },
    { "long_word_and_utf8", test_long_word_and_utf8 },
    { "width_one", test_width_one },
    { "limits", test_limits },
    { "mixed_document", test_mixed_document },
};

int main(void) {
    test_run_all(CASES, (uint32_t)(sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
