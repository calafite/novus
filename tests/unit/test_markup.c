/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-29
 */

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/markup.h"
#include "syntax/lex.h"
#include "test_harness.h"

#include <string.h>

constexpr u32 WIDE = 80;

/** renders markdown with the given width into a fresh arena and checks that every line has one
 * style byte per text byte. */
static MarkupDoc render(Arena** arena, const char* md, u32 width) {
    TEST_ASSERT(arena_create(1U << 16, arena) == STATUS_OK);
    MarkupOptions options = { .width = width, .max_lines = 64, .max_bytes = 4096 };
    MarkupDoc doc = { 0 };
    TEST_ASSERT(
        markup_render(test_allocator(), *arena, slice_from_cstr(md), options, &doc) == STATUS_OK
    );
    for (u32 i = 0; i < doc.count; i += 1U) {
        TEST_ASSERT(doc.lines[i].text.len == doc.lines[i].styles.len);
    }
    return doc;
}

/** true when line index exists and its text equals want. */
static bool line_is(const MarkupDoc* document, u32 index, const char* want) {
    return index < document->count && slice_eq(document->lines[index].text, slice_from_cstr(want));
}

/** true when every byte of line index carries exactly style. */
static bool all_style(const MarkupDoc* document, u32 index, u8 style) {
    const MarkupLine* line = &document->lines[index];
    for (u64 i = 0; i < line->styles.len; i += 1U) {
        if (line->styles.ptr[i] != style) {
            return false;
        }
    }
    return true;
}

/** true when the bytes of want inside line index carry exactly style. */
static bool span_style(const MarkupDoc* document, u32 index, const char* want, u8 style) {
    const MarkupLine* line = &document->lines[index];
    u64 n = strlen(want);
    for (u64 at = 0; at + n <= line->text.len; at += 1U) {
        if (memcmp(line->text.ptr + at, want, n) != 0) {
            continue;
        }
        for (u64 i = 0; i < n; i += 1U) {
            if (line->styles.ptr[at + i] != style) {
                return false;
            }
        }
        return true;
    }
    return false;
}

/** true when every byte of a matching span decodes to the requested syntax token. */
static bool span_token(const MarkupDoc* document, u32 index, const char* want, TokenKind kind) {
    const MarkupLine* line = &document->lines[index];
    u64 n = strlen(want);
    for (u64 at = 0; at + n <= line->text.len; at += 1U) {
        if (memcmp(line->text.ptr + at, want, n) != 0) {
            continue;
        }
        for (u64 byte = 0; byte < n; byte += 1U) {
            if (markup_token_kind(line->styles.ptr[at + byte]) != kind) {
                return false;
            }
        }
        return true;
    }
    return false;
}

/** return the expected utf-8 sequence length from a lead byte. */
static u64 utf8_seq_len(u8 lead) {
    if (lead >= 0xF0U) {
        return 4U;
    }
    if (lead >= 0xE0U) {
        return 3U;
    }
    if (lead >= 0xC0U) {
        return 2U;
    }
    return 1U;
}

/** true when every line is well formed UTF-8 and holds at most width code points. */
static bool lines_valid(const MarkupDoc* document, u32 width) {
    for (u32 i = 0; i < document->count; i += 1U) {
        const ByteSlice text = document->lines[i].text;
        u32 points = 0;
        u64 at = 0;
        while (at < text.len) {
            u8 lead = text.ptr[at];
            u64 n = utf8_seq_len(lead);
            if (lead >= 0x80U && lead < 0xC0U) {
                return false;
            }
            if (at + n > text.len) {
                return false;
            }
            for (u64 k = 1; k < n; k += 1U) {
                if ((text.ptr[at + k] & 0xC0U) != 0x80U) {
                    return false;
                }
            }
            at += n;
            points += 1U;
        }
        if (points > width) {
            return false;
        }
    }
    return true;
}

/** regression test for plain text. */
static void test_plain_text(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "first\r\nsecond\n\n\n\nthird\n\n", WIDE);
    TEST_ASSERT(doc.count == 4U);
    TEST_ASSERT(line_is(&doc, 0, "first") && line_is(&doc, 1, "second"));
    TEST_ASSERT(line_is(&doc, 2, "") && line_is(&doc, 3, "third"));
    TEST_ASSERT(all_style(&doc, 0, 0));
    arena_destroy(arena);
}

/** regression test for empty input. */
static void test_empty_input(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "", WIDE);
    TEST_ASSERT(doc.count == 0);
    arena_destroy(arena);
    doc = render(&arena, "\n  \n```\n```\n", WIDE);
    TEST_ASSERT(doc.count == 0);
    arena_destroy(arena);
}

/** regression test for fenced code. */
static void test_fenced_code(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```\nint x;\n\n\tif (x) {}\n```\nafter", WIDE);
    TEST_ASSERT(doc.count == 4U);
    TEST_ASSERT(line_is(&doc, 0, "int x;") && all_style(&doc, 0, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 1, ""));
    TEST_ASSERT(line_is(&doc, 2, "    if (x) {}") && all_style(&doc, 2, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 3, "after") && all_style(&doc, 3, 0));
    arena_destroy(arena);
}

/** syntax tags language-aware fenced code while retaining the code marker. */
static void test_fenced_syntax_tokens(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```c\nconst int answer = 42; // note\n```\n", WIDE);
    TEST_ASSERT(span_token(&doc, 0, "const", TOKEN_KEYWORD));
    TEST_ASSERT(span_token(&doc, 0, "42", TOKEN_NUMBER));
    TEST_ASSERT(span_token(&doc, 0, "// note", TOKEN_COMMENT));
    TEST_ASSERT((doc.lines[0].styles.ptr[0] & MARKUP_CODE) != 0);
    arena_destroy(arena);

    doc = render(&arena, "```c\n/* \xe4\xb8\xad\xe6\x96\x87 */\n```", 5);
    TEST_ASSERT(doc.count > 1U && lines_valid(&doc, 5));
    for (u32 line = 0; line < doc.count; line += 1U) {
        TEST_ASSERT(doc.lines[line].text.len == doc.lines[line].styles.len);
        for (u64 byte = 0; byte < doc.lines[line].styles.len; byte += 1U) {
            TEST_ASSERT(markup_token_kind(doc.lines[line].styles.ptr[byte]) == TOKEN_COMMENT);
        }
    }
    arena_destroy(arena);
}

/** verifies lexer state recovers when tab expansion exceeds the lexer line bound. */
static void test_fenced_tabs_limit(void) {
    u8 input[20000];
    const char* const prefix = "```c\n/* open\n*/";
    const char* const suffix = "\nint value;\n```";
    u64 len = strlen(prefix);
    memcpy(input, prefix, len);
    for (u32 index = 0; index < 4096U; index += 1U) {
        input[len] = '\t';
        len += 1U;
    }
    memcpy(input + len, suffix, strlen(suffix));
    len += strlen(suffix);
    input[len] = 0;

    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1U << 20, &arena) == STATUS_OK);
    MarkupOptions options = { .width = WIDE, .max_lines = 512, .max_bytes = 1U << 18 };
    MarkupDoc doc = { 0 };
    TEST_ASSERT(
        markup_render(test_allocator(), arena, slice_from_parts(input, len), options, &doc)
        == STATUS_OK
    );
    bool found_type = false;
    for (u32 line = 0; line < doc.count; line += 1U) {
        if (span_token(&doc, line, "int", TOKEN_TYPE)) {
            found_type = true;
        }
    }
    TEST_ASSERT(found_type);
    arena_destroy(arena);

    len = strlen(prefix);
    memcpy(input, prefix, len);
    for (u32 index = 0; index < 16500U; index += 1U) {
        input[len] = '\t';
        len += 1U;
    }
    memcpy(input + len, suffix, strlen(suffix));
    len += strlen(suffix);
    input[len] = 0;
    TEST_ASSERT(arena_create(1U << 22, &arena) == STATUS_OK);
    options.max_lines = 1024;
    options.max_bytes = 1U << 20;
    TEST_ASSERT(
        markup_render(test_allocator(), arena, slice_from_parts(input, len), options, &doc)
        == STATUS_OK
    );
    found_type = false;
    for (u32 line = 0; line < doc.count; line += 1U) {
        if (span_token(&doc, line, "int", TOKEN_TYPE)) {
            found_type = true;
        }
    }
    TEST_ASSERT(found_type && doc.truncated);
    arena_destroy(arena);
}

/** lexer state crosses lines and resets for a later fence. */
static void test_fenced_syntax_state(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```c\n/* open\ninside */\n```\n```c\nint value;\n```\n", WIDE);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(span_token(&doc, 1, "inside", TOKEN_COMMENT));
    TEST_ASSERT(span_token(&doc, 2, "int", TOKEN_TYPE));
    arena_destroy(arena);

    doc = render(&arena, "```cobol\nIF VALUE\n```", WIDE);
    TEST_ASSERT(doc.count == 1U && all_style(&doc, 0, MARKUP_CODE));
    arena_destroy(arena);
    doc = render(&arena, "```plaintext\nconst x = 1;\n```", WIDE);
    TEST_ASSERT(doc.count == 1U && all_style(&doc, 0, MARKUP_CODE));
    arena_destroy(arena);

    TEST_ASSERT(arena_create(1U << 16, &arena) == STATUS_OK);
    MarkupOptions options = { .width = WIDE, .max_lines = 64, .max_bytes = 4096, .literal = true };
    TEST_ASSERT(
        markup_render(
            test_allocator(), arena, slice_from_cstr("```c\nconst x = 1;\n```"), options, &doc
        )
        == STATUS_OK
    );
    TEST_ASSERT(doc.count == 3U && all_style(&doc, 1, 0));
    arena_destroy(arena);
}

/** regression test for fence ignores markdown. */
static void test_fence_ignores_markdown(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "~~~\n# not heading\n**x** `y`\n```\n~~~\n- item", WIDE);
    TEST_ASSERT(doc.count == 4U);
    TEST_ASSERT(line_is(&doc, 0, "# not heading") && all_style(&doc, 0, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 1, "**x** `y`"));
    TEST_ASSERT(line_is(&doc, 2, "```") && all_style(&doc, 2, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 3, "\xe2\x80\xa2 item"));
    arena_destroy(arena);
}

/** regression test for unterminated fence. */
static void test_unterminated_fence(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```\nopen\nstill", WIDE);
    TEST_ASSERT(doc.count == 2U && all_style(&doc, 1, MARKUP_CODE));
    arena_destroy(arena);
}

/** regression test for code hard wrap. */
static void test_code_hard_wrap(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```\nabcdefghij klmno\n```", 8);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "abcdefgh") && line_is(&doc, 1, "ij klmno"));
    arena_destroy(arena);
}

/** regression test for inline code. */
static void test_inline_code(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "call `foo(1)` now, ``a ` b`` ok", WIDE);
    TEST_ASSERT(doc.count == 1U);
    TEST_ASSERT(line_is(&doc, 0, "call foo(1) now, a ` b ok"));
    TEST_ASSERT(span_style(&doc, 0, "foo(1)", MARKUP_CODE));
    TEST_ASSERT(span_style(&doc, 0, "a ` b", MARKUP_CODE));
    TEST_ASSERT(span_style(&doc, 0, "call ", 0));
    arena_destroy(arena);
}

/** regression test for inline code unbalanced. */
static void test_inline_code_unbalanced(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "tick ` alone and *star", WIDE);
    TEST_ASSERT(line_is(&doc, 0, "tick ` alone and *star"));
    TEST_ASSERT(all_style(&doc, 0, 0));
    arena_destroy(arena);
}

/** regression test for bold italic. */
static void test_bold_italic(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "a **bold** b *it* c ***both*** d **x *y* z**", WIDE);
    TEST_ASSERT(line_is(&doc, 0, "a bold b it c both d x y z"));
    TEST_ASSERT(span_style(&doc, 0, "bold", MARKUP_BOLD));
    TEST_ASSERT(span_style(&doc, 0, " b ", 0));
    TEST_ASSERT(span_style(&doc, 0, "it", MARKUP_ITALIC));
    TEST_ASSERT(span_style(&doc, 0, "both", MARKUP_BOLD | MARKUP_ITALIC));
    TEST_ASSERT(span_style(&doc, 0, "y", MARKUP_BOLD | MARKUP_ITALIC));
    TEST_ASSERT(span_style(&doc, 0, "x ", MARKUP_BOLD));
    arena_destroy(arena);
}

/** regression test for code beats emphasis. */
static void test_code_beats_emphasis(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "**`a*b`** and 2 * 3 * 4 and \\*lit\\*", WIDE);
    TEST_ASSERT(line_is(&doc, 0, "a*b and 2 * 3 * 4 and *lit*"));
    TEST_ASSERT(span_style(&doc, 0, "a*b", MARKUP_BOLD | MARKUP_CODE));
    TEST_ASSERT(span_style(&doc, 0, "2 * 3 * 4", 0));
    arena_destroy(arena);
}

/** regression test for headings. */
static void test_headings(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "# Title\n\n### Sub *x* ###\n####### seven\n#nospace", WIDE);
    TEST_ASSERT(doc.count == 5U);
    TEST_ASSERT(line_is(&doc, 0, "Title") && all_style(&doc, 0, MARKUP_HEADING));
    TEST_ASSERT(line_is(&doc, 1, "") && line_is(&doc, 2, "Sub x"));
    TEST_ASSERT(span_style(&doc, 2, "x", MARKUP_HEADING | MARKUP_ITALIC));
    TEST_ASSERT(line_is(&doc, 3, "####### seven") && all_style(&doc, 3, 0));
    TEST_ASSERT(line_is(&doc, 4, "#nospace"));
    arena_destroy(arena);
}

/** regression test for bullets. */
static void test_bullets(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "- one\n* two\n  + nested\n1. first\n10) tenth\n-dash", WIDE);
    TEST_ASSERT(doc.count == 6U);
    TEST_ASSERT(line_is(&doc, 0, "\xe2\x80\xa2 one"));
    TEST_ASSERT(line_is(&doc, 1, "\xe2\x80\xa2 two"));
    TEST_ASSERT(line_is(&doc, 2, "  \xe2\x80\xa2 nested"));
    TEST_ASSERT(line_is(&doc, 3, "1. first") && line_is(&doc, 4, "10) tenth"));
    TEST_ASSERT(line_is(&doc, 5, "-dash"));
    arena_destroy(arena);
}

/** regression test for bullet wrap indent. */
static void test_bullet_wrap_indent(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "- alpha beta gamma delta", 14);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "\xe2\x80\xa2 alpha beta"));
    TEST_ASSERT(line_is(&doc, 1, "  gamma delta"));
    arena_destroy(arena);
}

/** regression test for prose wrap. */
static void test_prose_wrap(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "the quick brown fox jumps over the lazy dog", 16);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "the quick brown"));
    TEST_ASSERT(line_is(&doc, 1, "fox jumps over"));
    TEST_ASSERT(line_is(&doc, 2, "the lazy dog"));
    arena_destroy(arena);
}

/** regression test for wrap keeps styles. */
static void test_wrap_keeps_styles(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "plain **bold words here** tail", 12);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "plain bold") && span_style(&doc, 0, "bold", MARKUP_BOLD));
    TEST_ASSERT(line_is(&doc, 1, "words here") && all_style(&doc, 1, MARKUP_BOLD));
    TEST_ASSERT(line_is(&doc, 2, "tail") && all_style(&doc, 2, 0));
    arena_destroy(arena);
}

/** regression test for long word and utf8. */
static void test_long_word_utf8(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "abcdefghijkl", 5);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "abcde") && line_is(&doc, 2, "kl"));
    arena_destroy(arena);
    doc = render(&arena, "h\xc3\xa9llo w\xc3\xb6rld \xe2\x82\xac\xe2\x82\xac\xe2\x82\xac", 5);
    TEST_ASSERT(doc.count == 3U);
    TEST_ASSERT(line_is(&doc, 0, "h\xc3\xa9llo") && line_is(&doc, 1, "w\xc3\xb6rld"));
    TEST_ASSERT(line_is(&doc, 2, "\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac"));
    arena_destroy(arena);
}

/** regression test for width one. */
static void test_width_one(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "ab cd\n- ef", 1);
    TEST_ASSERT(doc.count >= 4U);
    for (u32 i = 0; i < doc.count; i += 1U) {
        TEST_ASSERT(doc.lines[i].text.len <= 8U);
    }
    arena_destroy(arena);
}

/** regression test for limits. */
static void test_limits(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &arena) == STATUS_OK);
    MarkupOptions lines = { .width = 20, .max_lines = 3, .max_bytes = 4096 };
    MarkupDoc doc = { 0 };
    ByteSlice md = slice_from_cstr("a\nb\nc\nd\ne\nf");
    TEST_ASSERT(markup_render(test_allocator(), arena, md, lines, &doc) == STATUS_OK);
    TEST_ASSERT(doc.count == 3U);
    MarkupOptions bytes = { .width = 20, .max_lines = 64, .max_bytes = 5 };
    TEST_ASSERT(markup_render(test_allocator(), arena, md, bytes, &doc) == STATUS_OK);
    TEST_ASSERT(doc.count == 5U);
    arena_destroy(arena);
}

/** regression test for mixed document. */
static void test_mixed_document(void) {
    Arena* arena = nullptr;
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
    arena_destroy(arena);
}

/** regression test for fence info with backtick. */
static void test_fence_info_backtick(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```code```\nnext **b**", WIDE);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "code") && all_style(&doc, 0, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 1, "next b") && span_style(&doc, 1, "next ", 0));
    arena_destroy(arena);
    doc = render(&arena, "```a`b\nplain", WIDE);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 0, "```a`b") && all_style(&doc, 1, 0));
    arena_destroy(arena);
    doc = render(&arena, "~~~ a`b\n**x**\n~~~\nafter", WIDE);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 0, "**x**") && all_style(&doc, 0, MARKUP_CODE));
    TEST_ASSERT(line_is(&doc, 1, "after") && all_style(&doc, 1, 0));
    arena_destroy(arena);
}

/** regression test for fence close trailing space. */
static void test_fence_close_space(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```\ncode\n``` \nafter", WIDE);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 0, "code") && line_is(&doc, 1, "after"));
    TEST_ASSERT(all_style(&doc, 0, MARKUP_CODE) && all_style(&doc, 1, 0));
    arena_destroy(arena);
    doc = render(&arena, "```\ncode\n````\t \nafter", WIDE);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 1, "after") && all_style(&doc, 1, 0));
    arena_destroy(arena);
    doc = render(&arena, "~~~\ncode\n   ~~~  \r\nafter", WIDE);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 1, "after") && all_style(&doc, 1, 0));
    arena_destroy(arena);
}

/** regression test for fence close rules. */
static void test_fence_close_rules(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```\ncode\n    ```\nstill", WIDE);
    TEST_ASSERT(doc.count == 3U && line_is(&doc, 1, "    ```") && all_style(&doc, 2, MARKUP_CODE));
    arena_destroy(arena);
    doc = render(&arena, "```\ncode\n\t```\nstill", WIDE);
    TEST_ASSERT(doc.count == 3U && all_style(&doc, 2, MARKUP_CODE));
    arena_destroy(arena);
    doc = render(&arena, "````\ncode\n```\n``` x\n~~~~\nstill", WIDE);
    TEST_ASSERT(doc.count == 5U && all_style(&doc, 4, MARKUP_CODE));
    arena_destroy(arena);
    doc = render(&arena, "```\ncode\n``` x\nstill", WIDE);
    TEST_ASSERT(doc.count == 3U && all_style(&doc, 2, MARKUP_CODE));
    arena_destroy(arena);
}

/** regression test for fence empty and unterminated. */
static void test_fence_empty_open(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```", WIDE);
    TEST_ASSERT(doc.count == 0U);
    arena_destroy(arena);
    doc = render(&arena, "text\n```\n", WIDE);
    TEST_ASSERT(doc.count == 1U && line_is(&doc, 0, "text"));
    arena_destroy(arena);
    doc = render(&arena, "```\n\n\ncode", WIDE);
    TEST_ASSERT(doc.count == 3U && line_is(&doc, 0, "") && line_is(&doc, 2, "code"));
    arena_destroy(arena);
}

/** regression test for utf8 hard wrap. */
static void test_utf8_hard_wrap(void) {
    const char* const SAMPLES[] = {
        "```\n\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xc3\xa9\xf0\x9f\x98\x80\xf0\x9f\x98\x80x\n```",
        "\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xc3\xa9\xc3\xa9",
        "`\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac` \xc3\xa9\xc3\xa9 \xc3\xa9",
    };
    for (u32 width = 1; width <= 7U; width += 1U) {
        for (u32 i = 0; i < sizeof(SAMPLES) / sizeof(SAMPLES[0]); i += 1U) {
            Arena* arena = nullptr;
            MarkupDoc doc = render(&arena, SAMPLES[i], width);
            TEST_ASSERT(doc.count > 0U);
            TEST_ASSERT(lines_valid(&doc, width));
            arena_destroy(arena);
        }
    }
}

/** regression test for malformed utf8 keeps space. */
static void test_malformed_utf8_space(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "\xe2\x82 ab", 8);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "\xe2\x82") && line_is(&doc, 1, "ab"));
    arena_destroy(arena);
    doc = render(&arena, "ab\xe2", 6);
    TEST_ASSERT(doc.count == 1U && line_is(&doc, 0, "ab\xe2"));
    arena_destroy(arena);
}

/** regression test for input cut on char boundary. */
static void test_input_char_cut(void) {
    constexpr u64 CUT = 1U << 20;
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1U << 25, &arena) == STATUS_OK);
    void* mem = nullptr;
    TEST_ASSERT(arena_alloc(arena, CUT + 2U, 1, &mem) == STATUS_OK);
    u8* input = mem;
    memset(input, 'a', CUT + 2U);
    for (u64 i = 99; i < CUT - 1U; i += 100U) {
        input[i] = '\n';
    }
    input[CUT - 1U] = 0xE2U;
    input[CUT] = 0x82U;
    input[CUT + 1U] = 0xACU;
    MarkupOptions options = { .width = 80, .max_lines = 20000, .max_bytes = 1U << 21 };
    MarkupDoc doc = { 0 };
    TEST_ASSERT(
        markup_render(test_allocator(), arena, slice_from_parts(input, CUT + 2U), options, &doc)
        == STATUS_OK
    );
    TEST_ASSERT(doc.count > 0U && lines_valid(&doc, 80) && doc.truncated);
    arena_destroy(arena);
}

/** regression test for long line cut. */
static void test_long_line_cut(void) {
    constexpr u64 CUT = 1U << 14;
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1U << 21, &arena) == STATUS_OK);
    void* mem = nullptr;
    TEST_ASSERT(arena_alloc(arena, CUT + 8U, 1, &mem) == STATUS_OK);
    u8* input = mem;
    memset(input, 'a', CUT - 1U);
    input[CUT - 1U] = 0xE2U;
    input[CUT] = 0x82U;
    input[CUT + 1U] = 0xACU;
    input[CUT + 2U] = '\n';
    input[CUT + 3U] = 'b';
    MarkupOptions options = { .width = 80, .max_lines = 400, .max_bytes = 1U << 16 };
    MarkupDoc doc = { 0 };
    TEST_ASSERT(
        markup_render(test_allocator(), arena, slice_from_parts(input, CUT + 4U), options, &doc)
        == STATUS_OK
    );
    TEST_ASSERT(doc.truncated && lines_valid(&doc, 80));
    TEST_ASSERT(doc.count > 1U && line_is(&doc, doc.count - 1U, "b"));
    arena_destroy(arena);
}

/** regression test for truncated flag. */
static void test_truncated_flag(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &arena) == STATUS_OK);
    MarkupOptions options = { .width = 10, .max_lines = 2, .max_bytes = 4096 };
    MarkupDoc doc = { 0 };
    ByteSlice input = slice_from_cstr("one\n\ntwo\n\nthree");
    TEST_ASSERT(markup_render(test_allocator(), arena, input, options, &doc) == STATUS_OK);
    TEST_ASSERT(doc.truncated && doc.count == 1U);
    arena_destroy(arena);
    doc = render(&arena, "one\n\ntwo", WIDE);
    TEST_ASSERT(!doc.truncated && doc.count == 3U);
    arena_destroy(arena);
}

/** regression test for tabs. */
static void test_tabs(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "a\tb `c\td`", WIDE);
    TEST_ASSERT(doc.count == 1U && line_is(&doc, 0, "a b c d"));
    TEST_ASSERT(span_style(&doc, 0, "c d", MARKUP_CODE));
    arena_destroy(arena);
    doc = render(&arena, "```\n\t\tx\n```", 6);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 0, "      ") && line_is(&doc, 1, "  x"));
    arena_destroy(arena);
    doc = render(&arena, "```c\n\tconst \xe4\xb8\xad;\n```", WIDE);
    TEST_ASSERT(doc.count == 1U && line_is(&doc, 0, "    const \xe4\xb8\xad;"));
    TEST_ASSERT(span_token(&doc, 0, "const", TOKEN_KEYWORD));
    arena_destroy(arena);
}

/** regression test for wrap keeps clusters. */
static void test_wrap_keeps_clusters(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(
        &arena,
        "abcde\xcc\x81"
        "f",
        5
    );
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "abcde\xcc\x81") && line_is(&doc, 1, "f"));
    arena_destroy(arena);
    doc = render(&arena, "```\nabcd\xe4\xb8\xad\n```", 5);
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(line_is(&doc, 0, "abcd") && line_is(&doc, 1, "\xe4\xb8\xad"));
    arena_destroy(arena);
    doc = render(&arena, "abcd\xe4\xb8\xad", 6);
    TEST_ASSERT(doc.count == 1U);
    arena_destroy(arena);
    doc = render(&arena, "\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad", 4);
    TEST_ASSERT(doc.count == 2U && line_is(&doc, 1, "\xe4\xb8\xad"));
    arena_destroy(arena);
    doc = render(
        &arena,
        "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9",
        2
    );
    TEST_ASSERT(doc.count == 2U);
    TEST_ASSERT(doc.lines[0].text.len == 11U && doc.lines[1].text.len == 11U);
    arena_destroy(arena);
}

/** regression test for literal wrap. */
static void test_literal_wrap(void) {
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &arena) == STATUS_OK);
    MarkupOptions options = { .width = 6, .max_lines = 16, .max_bytes = 1024, .literal = true };
    MarkupDoc doc = { 0 };
    ByteSlice input = slice_from_cstr("  *a* `b`\tc  \n\n\n  d eeeeeeee");
    TEST_ASSERT(markup_render(test_allocator(), arena, input, options, &doc) == STATUS_OK);
    TEST_ASSERT(doc.count == 6U);
    TEST_ASSERT(line_is(&doc, 0, "*a*") && line_is(&doc, 1, "`b` c") && line_is(&doc, 2, ""));
    TEST_ASSERT(line_is(&doc, 3, "d") && line_is(&doc, 4, "eeeeee") && line_is(&doc, 5, "ee"));
    for (u32 i = 0; i < doc.count; i += 1U) {
        TEST_ASSERT(all_style(&doc, i, 0));
    }
    arena_destroy(arena);
}

/** regression test for fence trailing spaces. */
static void test_fence_trailing_spaces(void) {
    Arena* arena = nullptr;
    MarkupDoc doc = render(&arena, "```  \nabc   \n", WIDE);
    TEST_ASSERT(doc.count == 1U && line_is(&doc, 0, "abc   ") && all_style(&doc, 0, MARKUP_CODE));
    arena_destroy(arena);
    doc = render(&arena, "``` \n``` \nx", WIDE);
    TEST_ASSERT(doc.count == 1U && line_is(&doc, 0, "x") && all_style(&doc, 0, 0));
    arena_destroy(arena);
}

static const TestCase CASES[] = {
    { "plain_text", test_plain_text },
    { "empty_input", test_empty_input },
    { "fenced_code", test_fenced_code },
    { "fenced_syntax_tokens", test_fenced_syntax_tokens },
    { "fenced_tabs_over_lexer_limit", test_fenced_tabs_limit },
    { "fenced_syntax_state_fallback", test_fenced_syntax_state },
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
    { "long_word_and_utf8", test_long_word_utf8 },
    { "width_one", test_width_one },
    { "limits", test_limits },
    { "mixed_document", test_mixed_document },
    { "fence_info_with_backtick", test_fence_info_backtick },
    { "fence_close_trailing_space", test_fence_close_space },
    { "fence_close_rules", test_fence_close_rules },
    { "fence_empty_and_unterminated", test_fence_empty_open },
    { "utf8_hard_wrap", test_utf8_hard_wrap },
    { "malformed_utf8_keeps_space", test_malformed_utf8_space },
    { "input_cut_on_char_boundary", test_input_char_cut },
    { "tabs", test_tabs },
    { "long_line_cut", test_long_line_cut },
    { "truncated_flag", test_truncated_flag },
    { "wrap_keeps_clusters", test_wrap_keeps_clusters },
    { "literal_wrap", test_literal_wrap },
    { "fence_trailing_spaces", test_fence_trailing_spaces },
};

/** run all markdown markup rendering unit tests. */
int main(void) {
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
