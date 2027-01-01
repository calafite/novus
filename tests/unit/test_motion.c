/*
 * author: Walter Linhares
 * created: 2026-10-11
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <stdio.h>

/**
 * construct a motion specification with an empty target slice.
 *
 * @param kind motion kind to perform
 * @param count repeat count for the motion
 * @param extend whether to extend existing selection anchors
 * @return initialized motion specification
 */
static MotionSpec spec(MotionKind kind, u32 count, bool extend) {
    return (MotionSpec){ .kind = kind, .count = count, .extend = extend, .target = slice_empty() };
}

/**
 * construct a find or till motion specification targeting a C string.
 *
 * @param kind find or till motion kind
 * @param count repeat count for matching target
 * @param extend whether to extend existing selection anchors
 * @param target null-terminated grapheme target string
 * @return initialized motion specification
 */
static MotionSpec find_spec(MotionKind kind, u32 count, bool extend, const char* target) {
    MotionSpec motion = spec(kind, count, extend);
    motion.target = slice_from_cstr(target);
    return motion;
}

typedef struct {
    ByteSlice text;
    const Selection* input;
    u64 input_count;
    MotionSpec motion;
    const Selection* output;
    u64 output_count;
} MotionCase;

/**
 * apply a motion to a raw-byte buffer fixture and assert the resulting selections.
 *
 * @param line source line number reported on failure
 * @param item motion case inputs and expected output selections
 */
static void motion_case_bytes(u32 line, const MotionCase* item) {
    Buffer* buf = nullptr;
    buf_from_bytes(&buf, item->text);
    SelectionSet* set = nullptr;
    set_fill(&set, item->input, item->input_count, 0);
    MotionCtx ctx = make_ctx(buf);
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, item->motion) == STATUS_OK);
    expect_set_at(line, set, item->output, item->output_count);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * apply a motion to a C string buffer fixture and assert the resulting selections.
 *
 * @param line source line number reported on failure
 * @param item motion case descriptor with text already populated
 */
static void motion_case(u32 line, const MotionCase* item) {
    motion_case_bytes(line, item);
}

#define CASE(text_val, in, motion_val, out) \
    do { \
        const Selection in_sels[] = { in }; \
        const Selection out_sels[] = { out }; \
        const MotionCase item = { \
            .text = slice_from_cstr(text_val), \
            .input = in_sels, \
            .input_count = sizeof(in_sels) / sizeof(Selection), \
            .motion = motion_val, \
            .output = out_sels, \
            .output_count = sizeof(out_sels) / sizeof(Selection), \
        }; \
        motion_case(static_cast(u32, __LINE__), &item); \
    } while (0)

/**
 * verify horizontal character motions without extending selection anchors.
 */
static void test_left_right(void) {
    CASE("abcdef", fwd(0, 1), spec(MOTION_RIGHT, 1, false), fwd(1, 2));
    CASE("abcdef", fwd(0, 1), spec(MOTION_RIGHT, 3, false), fwd(3, 4));
    CASE("abcdef", fwd(2, 4), spec(MOTION_RIGHT, 1, false), fwd(4, 5));
    CASE("abcdef", bwd(2, 4), spec(MOTION_RIGHT, 1, false), fwd(3, 4));
    CASE("abcdef", fwd(3, 4), spec(MOTION_LEFT, 2, false), fwd(1, 2));
    CASE("abcdef", fwd(3, 5), spec(MOTION_LEFT, 1, false), fwd(3, 4));
    CASE("abcdef", fwd(0, 1), spec(MOTION_LEFT, 1, false), fwd(0, 1));
    CASE("abcdef", fwd(5, 6), spec(MOTION_RIGHT, 1, false), pt(6));
    CASE("abcdef", pt(6), spec(MOTION_RIGHT, 1, false), pt(6));
    CASE("abcdef", pt(6), spec(MOTION_LEFT, 1, false), fwd(5, 6));
    CASE("", pt(0), spec(MOTION_RIGHT, 1, false), pt(0));
    CASE("", pt(0), spec(MOTION_LEFT, 5, false), pt(0));
}

/**
 * verify horizontal character motions extending across forward and backward anchors.
 */
static void test_left_right_extend(void) {
    CASE("abcdef", fwd(2, 3), spec(MOTION_RIGHT, 1, true), fwd(2, 4));
    CASE("abcdef", fwd(2, 3), spec(MOTION_RIGHT, 2, true), fwd(2, 5));
    CASE("abcdef", fwd(2, 3), spec(MOTION_LEFT, 1, true), bwd(1, 3));
    CASE("abcdef", bwd(1, 3), spec(MOTION_LEFT, 1, true), bwd(0, 3));
    CASE("abcdef", bwd(1, 3), spec(MOTION_RIGHT, 1, true), fwd(2, 3));
    CASE("abcdef", bwd(1, 3), spec(MOTION_RIGHT, 3, true), fwd(2, 5));
    CASE("abcdef", fwd(2, 5), spec(MOTION_LEFT, 2, true), fwd(2, 3));
    CASE("abcdef", fwd(2, 5), spec(MOTION_LEFT, 3, true), bwd(1, 3));
    CASE("abcdef", fwd(4, 5), spec(MOTION_RIGHT, 5, true), fwd(4, 6));
}

/**
 * verify horizontal motions respect ZWJ emoji, CJK, combining marks, and invalid UTF-8 bytes.
 */
static void test_graphemes(void) {
    const char* zwj = "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
                      "b";
    CASE(zwj, fwd(0, 1), spec(MOTION_RIGHT, 1, false), fwd(1, 12));
    CASE(zwj, fwd(1, 12), spec(MOTION_RIGHT, 1, false), fwd(12, 13));
    CASE(zwj, fwd(12, 13), spec(MOTION_LEFT, 1, false), fwd(1, 12));
    CASE(zwj, fwd(12, 13), spec(MOTION_LEFT, 2, false), fwd(0, 1));
    CASE(zwj, fwd(0, 1), spec(MOTION_RIGHT, 1, true), fwd(0, 12));
    CASE(zwj, pt(5), spec(MOTION_RIGHT, 1, false), fwd(12, 13));
    CASE(zwj, pt(5), spec(MOTION_LEFT, 1, false), fwd(0, 1));
    const char* cjk = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    CASE(cjk, fwd(0, 3), spec(MOTION_RIGHT, 1, false), fwd(3, 6));
    CASE(cjk, fwd(0, 3), spec(MOTION_RIGHT, 5, false), pt(9));
    CASE(cjk, pt(4), spec(MOTION_RIGHT, 1, false), fwd(6, 9));
    const char* combining = "e\xCC\x81x";
    CASE(combining, fwd(0, 3), spec(MOTION_RIGHT, 1, false), fwd(3, 4));
    CASE(combining, pt(1), spec(MOTION_RIGHT, 1, false), fwd(3, 4));
    const u8 raw_bytes[] = { 0xFF, 'a', 0xC3, 0x28, 'z' };
    ByteSlice raw = slice_from_parts(raw_bytes, sizeof(raw_bytes));
    const Selection raw_in[] = { fwd(0, 1) };
    const Selection raw_out1[] = { fwd(1, 2) };
    const MotionCase case_right1 = {
        .text = raw,
        .input = raw_in,
        .input_count = 1,
        .motion = spec(MOTION_RIGHT, 1, false),
        .output = raw_out1,
        .output_count = 1,
    };
    motion_case_bytes(static_cast(u32, __LINE__), &case_right1);
    const Selection raw_out3[] = { fwd(3, 4) };
    const MotionCase case_right3 = {
        .text = raw,
        .input = raw_in,
        .input_count = 1,
        .motion = spec(MOTION_RIGHT, 3, false),
        .output = raw_out3,
        .output_count = 1,
    };
    motion_case_bytes(static_cast(u32, __LINE__), &case_right3);
    const Selection raw_back_in[] = { fwd(3, 4) };
    const Selection raw_back_out[] = { fwd(2, 3) };
    const MotionCase case_left1 = {
        .text = raw,
        .input = raw_back_in,
        .input_count = 1,
        .motion = spec(MOTION_LEFT, 1, false),
        .output = raw_back_out,
        .output_count = 1,
    };
    motion_case_bytes(static_cast(u32, __LINE__), &case_left1);
}

/**
 * verify overlapping selections merge after horizontal movement while tracking primary index.
 */
static void test_merge_after_motion(void) {
    const Selection in[] = { fwd(0, 1), fwd(1, 2), fwd(4, 5) };
    Buffer* buf = nullptr;
    buf_from(&buf, "abcdef");
    SelectionSet* set = nullptr;
    set_fill(&set, in, 3, 1);
    MotionCtx ctx = make_ctx(buf);
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_LEFT, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 1), fwd(3, 4)));
    TEST_ASSERT(sel_set_primary_index(set) == 0);
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_RIGHT, 1, true)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 2), fwd(3, 5)));
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_RIGHT, 1, true)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 3), fwd(3, 6)));
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_RIGHT, 1, true)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 6)));
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify vertical motions across short lines, empty lines, CRLF endings, and extend mode.
 */
static void test_vertical_basic(void) {
    const char* text = "abcdef\nab\nabcdef\n";
    CASE(text, fwd(4, 5), spec(MOTION_DOWN, 1, false), fwd(8, 9));
    CASE(text, fwd(4, 5), spec(MOTION_DOWN, 2, false), fwd(14, 15));
    CASE(text, fwd(14, 15), spec(MOTION_UP, 2, false), fwd(4, 5));
    CASE(text, fwd(4, 5), spec(MOTION_UP, 1, false), fwd(4, 5));
    CASE(text, fwd(4, 5), spec(MOTION_DOWN, 1, true), fwd(4, 9));
    CASE(text, fwd(14, 15), spec(MOTION_UP, 1, true), bwd(8, 15));
    CASE("ab\n", fwd(0, 1), spec(MOTION_DOWN, 1, false), pt(3));
    CASE("ab\n", pt(3), spec(MOTION_DOWN, 1, false), pt(3));
    CASE("ab\n", pt(3), spec(MOTION_UP, 1, false), fwd(0, 1));
    CASE("ab\n\nab", fwd(1, 2), spec(MOTION_DOWN, 1, false), fwd(3, 4));
    CASE("ab\n\nab", fwd(3, 4), spec(MOTION_DOWN, 1, false), fwd(4, 5));
    CASE("ab\r\ncd\r\n", fwd(1, 2), spec(MOTION_DOWN, 1, false), fwd(5, 6));
    CASE("ab\r\ncd\r\n", fwd(4, 6), spec(MOTION_UP, 1, false), fwd(1, 2));
    CASE("abcdef", fwd(2, 3), spec(MOTION_DOWN, 1, false), fwd(2, 3));
}

/**
 * verify vertical column alignment across wide CJK glyphs, tabs, ZWJ emoji, and invalid bytes.
 */
static void test_vertical_columns(void) {
    CASE(
        "\xE6\x97\xA5"
        "a\nabc\n",
        fwd(3, 4), spec(MOTION_DOWN, 1, false), fwd(7, 8)
    );
    CASE(
        "abc\n\xE6\x97\xA5"
        "x\n",
        fwd(1, 2), spec(MOTION_DOWN, 1, false), fwd(4, 7)
    );
    CASE(
        "abc\n\xE6\x97\xA5"
        "x\n",
        fwd(2, 3), spec(MOTION_DOWN, 1, false), fwd(7, 8)
    );
    CASE(
        "abc\n\xE6\x97\xA5"
        "x\n",
        fwd(7, 8), spec(MOTION_UP, 1, false), fwd(2, 3)
    );
    CASE("\tx\nabcdefghij\n", fwd(1, 2), spec(MOTION_DOWN, 1, false), fwd(7, 8));
    CASE("abcdefghij\n\tx\n", fwd(5, 6), spec(MOTION_DOWN, 1, false), fwd(12, 13));
    const u8 raw_bytes[] = { 0xFF, 0xFE, 'A', '\n', 'a', 'b', 'c', 'd', 'e', 'f', 'g', '\n' };
    ByteSlice raw = slice_from_parts(raw_bytes, sizeof(raw_bytes));
    const Selection a_in[] = { fwd(2, 3) };
    const Selection a_out[] = { fwd(10, 11) };
    const MotionCase down_case = {
        .text = raw,
        .input = a_in,
        .input_count = 1,
        .motion = spec(MOTION_DOWN, 1, false),
        .output = a_out,
        .output_count = 1,
    };
    motion_case_bytes(static_cast(u32, __LINE__), &down_case);
    const Selection g_in[] = { fwd(8, 9) };
    const Selection g_out[] = { fwd(1, 2) };
    const MotionCase up_case = {
        .text = raw,
        .input = g_in,
        .input_count = 1,
        .motion = spec(MOTION_UP, 1, false),
        .output = g_out,
        .output_count = 1,
    };
    motion_case_bytes(static_cast(u32, __LINE__), &up_case);
    CASE(
        "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
        "b\nabcdef\n",
        fwd(12, 13), spec(MOTION_DOWN, 1, false), fwd(17, 18)
    );
}

/**
 * verify vertical goal column persists across shorter lines and clears on horizontal motion.
 */
static void test_goal_column(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abcdef\nab\nabcdef\n\nabcdef");
    MotionCtx ctx = make_ctx(buf);
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(4, 5)), 0);
    GoalCols goals = { 0 };
    goal_cols_init(&goals, test_allocator());
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(8, 9)));
    TEST_ASSERT(goal_cols_get(&goals, 0) == 4);
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(14, 15)));
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(17, 18)));
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(22, 23)));
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_UP, 4, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(4, 5)));
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_LEFT, 1, false)) == STATUS_OK);
    TEST_ASSERT(goal_cols_get(&goals, 0) == GOAL_COL_NONE);
    expect_set(set, SELS(fwd(7, 8)));
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(10, 11)));
    TEST_ASSERT(goal_cols_reset(&goals, 1) == STATUS_OK);
    TEST_ASSERT(goal_cols_get(&goals, 0) == GOAL_COL_NONE);
    goal_cols_destroy(&goals);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify per-selection goal columns stay aligned when selections merge vertically.
 */
static void test_goal_col_merge(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abcde\nab\nabcde\nabcde");
    MotionCtx ctx = make_ctx(buf);
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(3, 4), fwd(9, 10), fwd(18, 19)), 2);
    GoalCols goals = { 0 };
    goal_cols_init(&goals, test_allocator());
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(7, 8), fwd(15, 16), fwd(18, 19)));
    TEST_ASSERT(goal_cols_get(&goals, 0) == 3);
    TEST_ASSERT(goal_cols_get(&goals, 1) == 0);
    TEST_ASSERT(goal_cols_get(&goals, 2) == 3);
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(12, 13), fwd(15, 16), fwd(18, 19)));
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_DOWN, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(15, 16), fwd(18, 19)));
    TEST_ASSERT(byte_buffer_length(goals.cols) == 2 * sizeof(u32));
    TEST_ASSERT(goal_cols_get(&goals, 0) == 0);
    TEST_ASSERT(goal_cols_get(&goals, 1) == 3);
    TEST_ASSERT(sel_set_primary_index(set) == 1);
    goal_cols_destroy(&goals);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify goal column array remains synchronized with selection count after resorting.
 */
static void test_goal_column_resorts(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abcdef\nabcdef\nabcdef");
    MotionCtx ctx = make_ctx(buf);
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(bwd(1, 2), fwd(8, 9), fwd(18, 19)), 1);
    GoalCols goals = { 0 };
    goal_cols_init(&goals, test_allocator());
    TEST_ASSERT(goal_cols_reset(&goals, 3) == STATUS_OK);
    u32* col_data = reinterpret_cast(u32*, byte_buffer_mutable_data(goals.cols));
    col_data[0] = 10;
    col_data[1] = 20;
    col_data[2] = 30;
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_UP, 1, true)) == STATUS_OK);
    TEST_ASSERT(sel_set_is_normalized(set));
    TEST_ASSERT(byte_buffer_length(goals.cols) == sel_set_count(set) * sizeof(u32));
    goal_cols_destroy(&goals);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify a motion that merges selections keeps them in order when memory runs out.
 */
static void test_motion_oom(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abc");
    MotionCtx ctx = make_ctx(buf);
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(0, 1), fwd(1, 2), fwd(2, 3)), 2);
    FaultAllocator fault = { 0 };
    fault_allocator_init(&fault, nullptr);
    GoalCols goals = { 0 };
    goal_cols_init(&goals, fault_allocator_iface(&fault));
    TEST_ASSERT(goal_cols_reset(&goals, 3) == STATUS_OK);
    fault_allocator_arm(&fault, 0U);
    TEST_ASSERT(motion_apply(&ctx, set, &goals, spec(MOTION_LEFT, 1, false)) == STATUS_OK);
    fault_allocator_disarm(&fault);
    TEST_ASSERT(fault.total_failures > 0U);
    expect_set(set, SELS(fwd(0, 1), fwd(1, 2)));
    TEST_ASSERT(sel_set_primary_index(set) == 1);
    TEST_ASSERT(byte_buffer_length(goals.cols) == 2 * sizeof(u32));
    goal_cols_destroy(&goals);
    sel_set_destroy(set);
    buffer_destroy(buf);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify word and big-word motions across ASCII words, punctuation, and boundaries.
 */
static void test_words_normal(void) {
    CASE("foo bar", fwd(0, 1), spec(MOTION_WORD_NEXT_START, 1, false), fwd(0, 4));
    CASE("foo bar", fwd(0, 4), spec(MOTION_WORD_NEXT_START, 1, false), fwd(4, 7));
    CASE("foo bar", fwd(0, 1), spec(MOTION_WORD_NEXT_START, 2, false), fwd(4, 7));
    CASE("foo bar", fwd(0, 1), spec(MOTION_WORD_NEXT_END, 1, false), fwd(0, 3));
    CASE("foo bar", fwd(0, 3), spec(MOTION_WORD_NEXT_END, 1, false), fwd(3, 7));
    CASE("foo bar", fwd(4, 5), spec(MOTION_WORD_PREV_START, 1, false), bwd(0, 4));
    CASE("foo bar", fwd(6, 7), spec(MOTION_WORD_PREV_START, 1, false), bwd(4, 7));
    CASE("foo bar", fwd(4, 7), spec(MOTION_WORD_PREV_START, 1, false), bwd(4, 7));
    CASE("foo bar", fwd(0, 1), spec(MOTION_WORD_PREV_START, 1, false), bwd(0, 1));
    CASE("foo bar", fwd(6, 7), spec(MOTION_WORD_NEXT_START, 1, false), fwd(6, 7));
    CASE("foo bar", pt(7), spec(MOTION_WORD_NEXT_START, 1, false), pt(7));
    CASE("a.b c", fwd(0, 1), spec(MOTION_WORD_NEXT_START, 1, false), fwd(1, 2));
    CASE("a.b c", fwd(1, 2), spec(MOTION_WORD_NEXT_START, 1, false), fwd(2, 4));
    CASE("a.b c", fwd(0, 1), spec(MOTION_LONG_WORD_NEXT_START, 1, false), fwd(0, 4));
    CASE("a.b c", fwd(0, 1), spec(MOTION_LONG_WORD_NEXT_END, 1, false), fwd(0, 3));
    CASE("a.b c", fwd(4, 5), spec(MOTION_LONG_WORD_PREV_START, 1, false), bwd(0, 4));
    CASE("a.b c", fwd(3, 4), spec(MOTION_LONG_WORD_PREV_START, 1, false), bwd(0, 4));
    CASE("foo_bar baz", fwd(0, 1), spec(MOTION_WORD_NEXT_END, 1, false), fwd(0, 7));
    CASE("foo.bar", fwd(0, 1), spec(MOTION_WORD_NEXT_END, 1, false), fwd(0, 3));
    CASE("foo.bar", fwd(0, 3), spec(MOTION_WORD_NEXT_END, 1, false), fwd(3, 4));
}

/**
 * verify word motions handle newlines, CRLF, unicode letters, CJK, emoji, and invalid bytes.
 */
static void test_words_unicode(void) {
    CASE("ab\ncd", fwd(0, 2), spec(MOTION_WORD_NEXT_START, 1, false), fwd(3, 5));
    CASE("ab\n\ncd", fwd(1, 2), spec(MOTION_WORD_NEXT_START, 1, false), fwd(4, 6));
    CASE("ab  \ncd", fwd(0, 1), spec(MOTION_WORD_NEXT_START, 1, false), fwd(0, 4));
    CASE("ab\r\ncd", fwd(1, 2), spec(MOTION_WORD_NEXT_START, 1, false), fwd(4, 6));
    CASE("caf\xC3\xA9 bar", fwd(0, 1), spec(MOTION_WORD_NEXT_END, 1, false), fwd(0, 5));
    CASE(
        "\xE6\x97\xA5\xE6\x9C\xAC bar", fwd(0, 3), spec(MOTION_WORD_NEXT_START, 1, false), fwd(0, 7)
    );
    CASE(
        "\xE6\x97\xA5\xE6\x9C\xAC bar", fwd(0, 3), spec(MOTION_WORD_NEXT_END, 1, false), fwd(0, 6)
    );
    CASE(
        "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9 b", fwd(0, 1),
        spec(MOTION_WORD_NEXT_END, 1, false), fwd(1, 12)
    );
    const u8 raw_bytes[] = { 'a', 0xFF, 'b', ' ', 'c' };
    ByteSlice raw = slice_from_parts(raw_bytes, sizeof(raw_bytes));
    const Selection in[] = { fwd(0, 1) };
    const Selection out[] = { fwd(1, 2) };
    const MotionCase word_case = {
        .text = raw,
        .input = in,
        .input_count = 1,
        .motion = spec(MOTION_WORD_NEXT_END, 1, false),
        .output = out,
        .output_count = 1,
    };
    motion_case_bytes(static_cast(u32, __LINE__), &word_case);
}

/**
 * verify word motions extend selection anchors across forward and backward counts.
 */
static void test_words_extend(void) {
    CASE("foo bar baz", fwd(0, 1), spec(MOTION_WORD_NEXT_START, 1, true), fwd(0, 4));
    CASE("foo bar baz", fwd(0, 1), spec(MOTION_WORD_NEXT_START, 2, true), fwd(0, 8));
    CASE("foo bar baz", fwd(0, 1), spec(MOTION_WORD_NEXT_END, 1, true), fwd(0, 3));
    CASE("foo bar baz", fwd(0, 1), spec(MOTION_WORD_NEXT_END, 2, true), fwd(0, 7));
    CASE("foo bar baz", fwd(8, 9), spec(MOTION_WORD_PREV_START, 1, true), bwd(4, 9));
    CASE("foo bar baz", fwd(8, 9), spec(MOTION_WORD_PREV_START, 2, true), bwd(0, 9));
}

/**
 * verify word motions operate independently across multiple selections and merge overlaps.
 */
static void test_words_multi(void) {
    const Selection in[] = { fwd(0, 1), fwd(4, 5), fwd(8, 9) };
    Buffer* buf = nullptr;
    buf_from(&buf, "ab cd ef gh");
    SelectionSet* set = nullptr;
    set_fill(&set, in, 3, 1);
    MotionCtx ctx = make_ctx(buf);
    TEST_ASSERT(
        motion_apply(&ctx, set, nullptr, spec(MOTION_WORD_NEXT_START, 1, false)) == STATUS_OK
    );
    expect_set(set, SELS(fwd(0, 3), fwd(4, 6), fwd(9, 11)));
    TEST_ASSERT(sel_set_primary_index(set) == 1);
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_WORD_NEXT_END, 1, true)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 8), fwd(9, 11)));
    TEST_ASSERT(sel_set_primary_index(set) == 0);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify find and till motions match single and multi-byte grapheme targets within lines.
 */
static void test_find(void) {
    const char* text = "a,b,c,d\nx,y\n";
    CASE(text, fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, ","), fwd(0, 2));
    CASE(text, fwd(0, 1), find_spec(MOTION_FIND_NEXT, 2, false, ","), fwd(0, 4));
    CASE(text, fwd(0, 1), find_spec(MOTION_FIND_NEXT, 4, false, ","), fwd(0, 1));
    CASE(text, fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, "x"), fwd(0, 1));
    CASE(text, fwd(0, 1), find_spec(MOTION_TILL_NEXT, 1, false, ","), fwd(0, 1));
    CASE(text, fwd(0, 1), find_spec(MOTION_TILL_NEXT, 2, false, ","), fwd(0, 3));
    CASE(text, fwd(1, 2), find_spec(MOTION_FIND_NEXT, 1, false, ","), fwd(1, 4));
    CASE(text, fwd(6, 7), find_spec(MOTION_FIND_PREV, 1, false, ","), bwd(5, 7));
    CASE(text, fwd(6, 7), find_spec(MOTION_FIND_PREV, 2, false, ","), bwd(3, 7));
    CASE(text, fwd(6, 7), find_spec(MOTION_TILL_PREV, 1, false, ","), fwd(6, 7));
    CASE(text, fwd(6, 7), find_spec(MOTION_TILL_PREV, 2, false, ","), bwd(4, 7));
    CASE(text, fwd(6, 7), find_spec(MOTION_FIND_PREV, 9, false, ","), fwd(6, 7));
    CASE(text, fwd(10, 11), find_spec(MOTION_FIND_PREV, 1, false, "a"), fwd(10, 11));
    CASE(text, fwd(0, 2), find_spec(MOTION_FIND_NEXT, 1, true, ","), fwd(0, 4));
    CASE(text, fwd(4, 5), find_spec(MOTION_FIND_PREV, 1, true, ","), bwd(3, 5));
    CASE(text, fwd(2, 4), find_spec(MOTION_FIND_PREV, 1, true, "a"), bwd(0, 3));
    CASE(
        "a\xC3\xA9"
        "b\xC3\xA9",
        fwd(0, 1), find_spec(MOTION_FIND_NEXT, 2, false, "\xC3\xA9"), fwd(0, 6)
    );
    CASE(
        "a\xC3\xA9"
        "b",
        fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, "e"), fwd(0, 1)
    );
    CASE(
        "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
        "b",
        fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, "b"), fwd(0, 13)
    );
    CASE(
        "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
        "b",
        fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, "\xF0\x9F\x91\xA8"), fwd(0, 1)
    );
    CASE(
        "a\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
        "b",
        fwd(0, 1),
        find_spec(MOTION_FIND_NEXT, 1, false, "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"),
        fwd(0, 12)
    );
    CASE("a\r\nb,", fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, ","), fwd(0, 1));
    CASE("ab", fwd(0, 1), find_spec(MOTION_FIND_NEXT, 1, false, ""), fwd(0, 1));
}

/**
 * verify line selection extends through successive lines including CRLF and empty buffers.
 */
static void test_select_line(void) {
    const char* text = "one\ntwo\nthree\n";
    CASE(text, fwd(1, 2), spec(MOTION_SELECT_LINE, 1, false), fwd(0, 4));
    CASE(text, fwd(0, 4), spec(MOTION_SELECT_LINE, 1, false), fwd(0, 8));
    CASE(text, fwd(0, 8), spec(MOTION_SELECT_LINE, 1, false), fwd(0, 14));
    CASE(text, fwd(0, 14), spec(MOTION_SELECT_LINE, 1, false), fwd(0, 14));
    CASE(text, fwd(1, 2), spec(MOTION_SELECT_LINE, 2, false), fwd(0, 8));
    CASE(text, fwd(0, 4), spec(MOTION_SELECT_LINE, 2, false), fwd(0, 14));
    CASE(text, fwd(1, 6), spec(MOTION_SELECT_LINE, 1, false), fwd(0, 8));
    CASE(text, bwd(5, 6), spec(MOTION_SELECT_LINE, 1, false), fwd(4, 8));
    CASE(text, fwd(1, 2), spec(MOTION_SELECT_LINE, 1, true), fwd(0, 4));
    CASE(text, fwd(1, 2), spec(MOTION_SELECT_LINE, 9, false), fwd(0, 14));
    CASE("a\nb", fwd(2, 3), spec(MOTION_SELECT_LINE, 1, false), fwd(2, 3));
    CASE("a\nb", fwd(0, 1), spec(MOTION_SELECT_LINE, 2, false), fwd(0, 3));
    CASE("a\r\nb\r\n", fwd(0, 1), spec(MOTION_SELECT_LINE, 1, false), fwd(0, 3));
    CASE("", pt(0), spec(MOTION_SELECT_LINE, 1, false), pt(0));
    CASE("a\n", pt(2), spec(MOTION_SELECT_LINE, 1, false), pt(2));
    CASE("a\n\nb\n", fwd(2, 3), spec(MOTION_SELECT_LINE, 1, false), fwd(2, 5));
    CASE("a\n\nb\n", fwd(2, 3), spec(MOTION_SELECT_LINE, 2, false), fwd(2, 5));
    const Selection in[] = { fwd(0, 1), fwd(4, 5) };
    Buffer* buf = nullptr;
    buf_from(&buf, text);
    SelectionSet* set = nullptr;
    set_fill(&set, in, 2, 0);
    MotionCtx ctx = make_ctx(buf);
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_SELECT_LINE, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 4), fwd(4, 8)));
    TEST_ASSERT(motion_apply(&ctx, set, nullptr, spec(MOTION_SELECT_LINE, 1, false)) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 14)));
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify goto motions navigate to lines, line starts, ends, and first non-blank columns.
 */
static void test_goto(void) {
    const char* text = "a\n  foo bar\n\nlast\n";
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_LINE, 1, false), fwd(0, 1));
    CASE(text, fwd(0, 1), spec(MOTION_GOTO_LINE, 2, false), fwd(2, 3));
    CASE(text, fwd(0, 1), spec(MOTION_GOTO_LINE, 3, false), fwd(12, 13));
    CASE(text, fwd(0, 1), spec(MOTION_GOTO_LINE, 99, false), pt(18));
    CASE(text, fwd(0, 1), spec(MOTION_GOTO_LAST_LINE, 1, false), fwd(13, 14));
    CASE("a\nb", fwd(0, 1), spec(MOTION_GOTO_LAST_LINE, 1, false), fwd(2, 3));
    CASE("", pt(0), spec(MOTION_GOTO_LAST_LINE, 1, false), pt(0));
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_LINE_START, 1, false), fwd(2, 3));
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_LINE_END, 1, false), fwd(10, 11));
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_FIRST_NONBLANK, 1, false), fwd(4, 5));
    CASE(text, fwd(12, 13), spec(MOTION_GOTO_LINE_END, 1, false), fwd(12, 13));
    CASE(text, fwd(12, 13), spec(MOTION_GOTO_FIRST_NONBLANK, 1, false), fwd(12, 13));
    CASE("   \nx", fwd(0, 1), spec(MOTION_GOTO_FIRST_NONBLANK, 1, false), fwd(2, 3));
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_LINE_END, 1, true), fwd(5, 11));
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_LINE_START, 1, true), bwd(2, 6));
    CASE(text, fwd(5, 6), spec(MOTION_GOTO_LINE, 1, true), bwd(0, 6));
    CASE("ab\r\ncd", fwd(0, 1), spec(MOTION_GOTO_LINE_END, 1, false), fwd(1, 2));
    CASE("ab\r\ncd", fwd(4, 5), spec(MOTION_GOTO_LINE_START, 1, false), fwd(4, 5));
    CASE("e\xCC\x81x\n", fwd(0, 1), spec(MOTION_GOTO_LINE_END, 1, false), fwd(3, 4));
}

/**
 * verify selection collapse, flip, keep-primary, and select-all geometry helpers.
 */
static void test_geometry_basic(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abcdef\nxy\n");
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(1, 5), bwd(7, 9), pt(10)), 1);
    TEST_ASSERT(sel_collapse_cursor(buf, set) == STATUS_OK);
    expect_set(set, SELS(fwd(4, 5), fwd(7, 8), pt(10)));
    TEST_ASSERT(sel_set_primary_index(set) == 1);
    sel_set_destroy(set);

    set_fill(&set, SELS(fwd(1, 5), bwd(7, 9), pt(10)), 1);
    TEST_ASSERT(sel_set_flip(set) == STATUS_OK);
    expect_set(set, SELS(bwd(1, 5), fwd(7, 9), pt(10)));
    TEST_ASSERT(sel_set_flip(set) == STATUS_OK);
    expect_set(set, SELS(fwd(1, 5), bwd(7, 9), pt(10)));
    TEST_ASSERT(sel_keep_primary(set) == STATUS_OK);
    expect_set(set, SELS(bwd(7, 9)));
    TEST_ASSERT(sel_set_primary_index(set) == 0);
    TEST_ASSERT(sel_select_all(buf, set) == STATUS_OK);
    expect_set(set, SELS(fwd(0, 10)));
    sel_set_destroy(set);
    buffer_destroy(buf);

    Buffer* empty = nullptr;
    buf_from(&empty, "");
    TEST_ASSERT(sel_set_create(test_allocator(), &set) == STATUS_OK);
    TEST_ASSERT(sel_select_all(empty, set) == STATUS_OK);
    expect_set(set, SELS(pt(0)));
    TEST_ASSERT(sel_collapse_cursor(empty, set) == STATUS_OK);
    expect_set(set, SELS(pt(0)));
    sel_set_destroy(set);
    buffer_destroy(empty);
}

typedef struct {
    const Selection* items;
    u64 count;
} SelSpan;

/**
 * bundle a selection array pointer and count into a single value.
 *
 * @param items pointer to selection array
 * @param count number of entries in items
 * @return selection span descriptor
 */
static SelSpan make_span(const Selection* items, u64 count) {
    return (SelSpan){ .items = items, .count = count };
}

typedef struct {
    const char* text;
    SelSpan input;
    u64 primary;
    SelCopyDir direction;
    u32 count;
    SelSpan output;
    u64 output_primary;
} CopyCase;

/**
 * copy selections vertically across lines and assert resulting selections and primary index.
 *
 * @param line source line number reported on failure
 * @param item copy case inputs and expected post-operation state
 */
static void copy_case_at(u32 line, const CopyCase* item) {
    Buffer* buf = nullptr;
    buf_from(&buf, item->text);
    SelectionSet* set = nullptr;
    set_fill(&set, item->input.items, item->input.count, item->primary);
    MotionCtx ctx = make_ctx(buf);
    TEST_ASSERT(sel_copy_line(&ctx, set, item->direction, item->count) == STATUS_OK);
    expect_set_at(line, set, item->output.items, item->output.count);
    if (sel_set_primary_index(set) != item->output_primary) {
        fprintf(
            stderr, "primary %llu\n", static_cast(unsigned long long, sel_set_primary_index(set))
        );
        test_fail_at(__FILE__, line, "primary");
    }
    sel_set_destroy(set);
    buffer_destroy(buf);
}

#define copy_case(text_val, in, prim, dir_val, cnt_val, out, out_prim) \
    copy_case_at( \
        static_cast(u32, __LINE__), &(CopyCase){ \
                                        .text = text_val, \
                                        .input = make_span(in), \
                                        .primary = prim, \
                                        .direction = dir_val, \
                                        .count = cnt_val, \
                                        .output = make_span(out), \
                                        .output_primary = out_prim, \
                                    } \
    )

/**
 * verify copying selections to adjacent lines across ragged lengths and wide characters.
 */
static void test_copy_to_line(void) {
    const char* text = "abc\nde\nfghij\nk\n";
    copy_case(text, SELS(fwd(1, 2)), 0, SEL_COPY_DOWN, 1, SELS(fwd(1, 2), fwd(5, 6)), 1);
    copy_case(text, SELS(fwd(1, 2)), 0, SEL_COPY_DOWN, 2, SELS(fwd(1, 2), fwd(5, 6), fwd(8, 9)), 2);
    copy_case(
        text, SELS(fwd(1, 2)), 0, SEL_COPY_DOWN, 9,
        SELS(fwd(1, 2), fwd(5, 6), fwd(8, 9), fwd(14, 15)), 3
    );
    copy_case(text, SELS(fwd(8, 9)), 0, SEL_COPY_UP, 1, SELS(fwd(5, 6), fwd(8, 9)), 0);
    copy_case(text, SELS(fwd(8, 9)), 0, SEL_COPY_UP, 2, SELS(fwd(1, 2), fwd(5, 6), fwd(8, 9)), 0);
    const char* ragged = "abcde\nab\nabcde\n";
    copy_case(ragged, SELS(fwd(4, 5)), 0, SEL_COPY_DOWN, 1, SELS(fwd(4, 5), fwd(13, 14)), 1);
    copy_case(
        ragged, SELS(fwd(2, 3), fwd(4, 5)), 1, SEL_COPY_DOWN, 1,
        SELS(fwd(2, 3), fwd(4, 5), fwd(8, 9), fwd(13, 14)), 3
    );
    copy_case(ragged, SELS(bwd(1, 3)), 0, SEL_COPY_DOWN, 1, SELS(bwd(1, 3), bwd(10, 12)), 1);
    copy_case("a\nb\nc\nd\n", SELS(fwd(0, 4)), 0, SEL_COPY_DOWN, 1, SELS(fwd(0, 4), fwd(4, 8)), 1);
    copy_case("ab\n", SELS(pt(1)), 0, SEL_COPY_DOWN, 1, SELS(pt(1)), 0);
    copy_case("ab\ncd", SELS(pt(1)), 0, SEL_COPY_DOWN, 1, SELS(pt(1), pt(4)), 1);
    copy_case(
        "\xE6\x97\xA5x\nabc\n", SELS(fwd(3, 4)), 0, SEL_COPY_DOWN, 1, SELS(fwd(3, 4), fwd(7, 8)), 1
    );
    copy_case(
        "\xE6\x97\xA5x\nabc\n", SELS(fwd(0, 3)), 0, SEL_COPY_DOWN, 1, SELS(fwd(0, 3), fwd(5, 6)), 1
    );
    copy_case(
        "a\nb\nc\nd\n", SELS(fwd(0, 1), fwd(2, 3)), 1, SEL_COPY_DOWN, 1,
        SELS(fwd(0, 1), fwd(2, 3), fwd(4, 5)), 2
    );
}

/**
 * verify copying selections to other lines changes nothing when memory runs out.
 */
static void test_copy_oom(void) {
    const ByteSlice text =
        SLICE_LIT("a\nb\nc\nd\ne\nf\ng\nh\ni\nj\nk\nl\nm\nn\no\np\nq\nr\ns\nt\n");
    FaultAllocator fault = { 0 };
    fault_allocator_init(&fault, nullptr);
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(fault_allocator_iface(&fault), &buf) == STATUS_OK);
    TEST_ASSERT(buffer_apply_edit(buf, (BufferApplySpec){ .text = text }, nullptr) == STATUS_OK);
    MotionCtx ctx = make_ctx(buf);
    ExecStatus status = STATUS_ERR_OOM;
    u64 point = 0U;
    for (; status != STATUS_OK; point += 1U) {
        SelectionSet* set = nullptr;
        TEST_ASSERT(sel_set_create(fault_allocator_iface(&fault), &set) == STATUS_OK);
        TEST_ASSERT(sel_set_push(set, fwd(0, 1)) == STATUS_OK);
        TEST_ASSERT(sel_set_push(set, fwd(2, 3)) == STATUS_OK);
        fault_allocator_arm(&fault, point);
        status = sel_copy_line(&ctx, set, SEL_COPY_DOWN, 16);
        fault_allocator_disarm(&fault);
        if (status != STATUS_OK) {
            TEST_ASSERT(status == STATUS_ERR_OOM);
            expect_set(set, SELS(fwd(0, 1), fwd(2, 3)));
            TEST_ASSERT(sel_set_primary_index(set) == 0);
        }
        sel_set_destroy(set);
    }
    TEST_ASSERT(point > 1U);
    buffer_destroy(buf);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * register and execute all motion and geometry unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "left_right", test_left_right },
        { "left_right_extend", test_left_right_extend },
        { "graphemes", test_graphemes },
        { "merge_after_motion", test_merge_after_motion },
        { "vertical_basic", test_vertical_basic },
        { "vertical_columns", test_vertical_columns },
        { "goal_column", test_goal_column },
        { "goal_column_multi_and_merge", test_goal_col_merge },
        { "goal_column_resorts", test_goal_column_resorts },
        { "motion_oom", test_motion_oom },
        { "words_normal", test_words_normal },
        { "words_newlines_and_unicode", test_words_unicode },
        { "words_extend", test_words_extend },
        { "words_multi", test_words_multi },
        { "find", test_find },
        { "select_line", test_select_line },
        { "goto", test_goto },
        { "geometry_basic", test_geometry_basic },
        { "copy_to_line", test_copy_to_line },
        { "copy_oom", test_copy_oom },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
