/*
 * author: Walter Linhares
 * created: 2026-10-11
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "selection/surround.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <stdio.h>

typedef enum : u8 {
    OP_ADD = 0,
    OP_DELETE,
    OP_REPLACE,
} Op;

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
    const char* before;
    SelSpan input;
    u64 primary;
    Op op;
    u32 key;
    u32 target_key;
    const char* after;
    SelSpan output;
} SurroundCase;

/**
 * execute a surround operation case and verify text, selections, undo, and redo snapshots.
 *
 * @param line source line number reported on assertion failure
 * @param spec case inputs and expected post-operation state
 */
static void run_case(u32 line, const SurroundCase* spec) {
    Buffer* buf = nullptr;
    buf_from(&buf, spec->before);
    SelectionSet* set = nullptr;
    set_fill(&set, spec->input.items, spec->input.count, spec->primary);
    SelectionSet* pre = nullptr;
    TEST_ASSERT(sel_set_clone(test_allocator(), set, &pre) == STATUS_OK);
    UndoId id = UNDO_NULL;
    ExecStatus st = STATUS_OK;
    switch (spec->op) {
    case OP_ADD:
        st = surround_add(buf, set, spec->key, &id);
        break;
    case OP_DELETE:
        st = surround_delete(buf, set, spec->key, &id);
        break;
    case OP_REPLACE:
        st = surround_replace(buf, set, spec->key, spec->target_key, &id);
        break;
    }
    TEST_ASSERT(st == STATUS_OK);
    expect_text_at(line, buf, spec->after);
    expect_set_at(line, set, spec->output.items, spec->output.count);
    SelectionSet* post = nullptr;
    TEST_ASSERT(sel_set_clone(test_allocator(), set, &post) == STATUS_OK);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    SelectionSet* restored = nullptr;
    TEST_ASSERT(sel_set_create(test_allocator(), &restored) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    expect_text_at(line, buf, spec->before);
    TEST_ASSERT(restored_set(buf, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, pre));
    TEST_ASSERT(buffer_redo(buf, steps) == STATUS_OK);
    expect_text_at(line, buf, spec->after);
    TEST_ASSERT(restored_set(buf, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, post));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buf)) >= 1);

    byte_buffer_destroy(steps);
    sel_set_destroy(restored);
    sel_set_destroy(post);
    sel_set_destroy(pre);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

#define ADD(before_text, in, prim, from_key, after_text, out) \
    run_case( \
        static_cast(u32, __LINE__), &(SurroundCase){ \
                                        .before = before_text, \
                                        .input = make_span(in), \
                                        .primary = prim, \
                                        .op = OP_ADD, \
                                        .key = from_key, \
                                        .target_key = 0, \
                                        .after = after_text, \
                                        .output = make_span(out), \
                                    } \
    )

#define DEL(before_text, in, prim, from_key, after_text, out) \
    run_case( \
        static_cast(u32, __LINE__), &(SurroundCase){ \
                                        .before = before_text, \
                                        .input = make_span(in), \
                                        .primary = prim, \
                                        .op = OP_DELETE, \
                                        .key = from_key, \
                                        .target_key = 0, \
                                        .after = after_text, \
                                        .output = make_span(out), \
                                    } \
    )

#define REP(before_text, in, prim, from_key, to_key, after_text, out) \
    run_case( \
        static_cast(u32, __LINE__), &(SurroundCase){ \
                                        .before = before_text, \
                                        .input = make_span(in), \
                                        .primary = prim, \
                                        .op = OP_REPLACE, \
                                        .key = from_key, \
                                        .target_key = to_key, \
                                        .after = after_text, \
                                        .output = make_span(out), \
                                    } \
    )

/**
 * verify surround addition across brackets, quotes, multibyte delimiters, and empty selections.
 */
static void test_add(void) {
    ADD("foo bar", SELS(fwd(0, 3), fwd(4, 7)), 1, '(', "(foo) (bar)", SELS(fwd(0, 5), fwd(6, 11)));
    ADD("foo bar", SELS(fwd(0, 3)), 0, ')', "(foo) bar", SELS(fwd(0, 5)));
    ADD("foo bar", SELS(fwd(0, 3)), 0, 'b', "(foo) bar", SELS(fwd(0, 5)));
    ADD("foo bar", SELS(fwd(0, 3)), 0, 'B', "{foo} bar", SELS(fwd(0, 5)));
    ADD("foo bar", SELS(fwd(0, 3)), 0, '[', "[foo] bar", SELS(fwd(0, 5)));
    ADD("foo bar", SELS(fwd(0, 3)), 0, '<', "<foo> bar", SELS(fwd(0, 5)));
    ADD("foo bar", SELS(bwd(0, 3)), 0, '[', "[foo] bar", SELS(bwd(0, 5)));
    ADD("foo bar", SELS(fwd(4, 7)), 0, '"', "foo \"bar\"", SELS(fwd(4, 9)));
    ADD("foo bar", SELS(fwd(4, 7)), 0, '*', "foo *bar*", SELS(fwd(4, 9)));
    ADD("ab", SELS(pt(1)), 0, '"', "a\"\"b", SELS(fwd(1, 3)));
    ADD("ab", SELS(pt(0), pt(2)), 1, '(', "()ab()", SELS(fwd(0, 2), fwd(4, 6)));
    ADD("abcd", SELS(fwd(0, 2), fwd(2, 4)), 0, '(', "(ab)(cd)", SELS(fwd(0, 4), fwd(4, 8)));
    ADD("abc", SELS(fwd(0, 1), fwd(1, 2), fwd(2, 3)), 2, '{', "{a}{b}{c}",
        SELS(fwd(0, 3), fwd(3, 6), fwd(6, 9)));
    ADD("foo", SELS(fwd(0, 3)), 0, 0xAB,
        "\xC2\xAB"
        "foo\xC2\xAB",
        SELS(fwd(0, 7)));
    ADD("a\xC3\xA9"
        "b",
        SELS(fwd(1, 3)), 0, '(', "a(\xC3\xA9)b", SELS(fwd(1, 5)));
    ADD("", SELS(pt(0)), 0, '(', "()", SELS(fwd(0, 2)));
    ADD("x\ny", SELS(fwd(0, 3)), 0, '(', "(x\ny)", SELS(fwd(0, 5)));
}

/**
 * verify surround addition preserves primary index and rejects invalid code points.
 */
static void test_add_invalid(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "ab cd");
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(0, 2), fwd(3, 5)), 1);
    TEST_ASSERT(surround_add(buf, set, '(', nullptr) == STATUS_OK);
    TEST_ASSERT(sel_set_primary_index(set) == 1);
    TEST_ASSERT(surround_add(buf, set, 0x110000, nullptr) == STATUS_ERR_INVALID);
    TEST_ASSERT(surround_add(buf, set, 0xD800, nullptr) == STATUS_ERR_INVALID);
    expect_text(buf, "(ab) (cd)");
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify surround deletion handles nested pairs, quotes, newlines, and multibyte characters.
 */
static void test_delete(void) {
    DEL("(foo) (bar)", SELS(fwd(1, 2), fwd(7, 8)), 1, '(', "foo bar", SELS(fwd(0, 1), fwd(4, 5)));
    DEL("(foo)", SELS(fwd(0, 5)), 0, '(', "foo", SELS(fwd(0, 3)));
    DEL("(foo)", SELS(fwd(1, 4)), 0, ')', "foo", SELS(fwd(0, 3)));
    DEL("(foo)", SELS(bwd(1, 4)), 0, 'b', "foo", SELS(bwd(0, 3)));
    DEL("((a))", SELS(fwd(2, 3)), 0, '(', "(a)", SELS(fwd(1, 2)));
    DEL("[(a)]", SELS(fwd(2, 3)), 0, '[', "(a)", SELS(fwd(1, 2)));
    DEL("(ab)", SELS(fwd(1, 2), fwd(2, 3)), 1, '(', "ab", SELS(fwd(0, 1), fwd(1, 2)));
    DEL("((a)(b))", SELS(fwd(2, 3), fwd(5, 6)), 0, '(', "(ab)", SELS(fwd(1, 2), fwd(2, 3)));
    DEL("(a)", SELS(fwd(0, 1)), 0, '(', "a", SELS(fwd(0, 1)));
    DEL("(a)", SELS(fwd(2, 3)), 0, '(', "a", SELS(pt(1)));
    DEL("x \"hi\" y", SELS(fwd(3, 4)), 0, '"', "x hi y", SELS(fwd(2, 3)));
    DEL("<a>", SELS(fwd(1, 2)), 0, '>', "a", SELS(fwd(0, 1)));
    DEL("{\n a\n}", SELS(fwd(3, 4)), 0, '{', "\n a\n", SELS(fwd(2, 3)));
    DEL("(\xC3\xA9)", SELS(fwd(1, 3)), 0, '(', "\xC3\xA9", SELS(fwd(0, 2)));
    DEL("*a*", SELS(fwd(1, 2)), 0, '*', "a", SELS(fwd(0, 1)));
    DEL("(a) (b)", SELS(fwd(1, 2)), 0, '(', "a (b)", SELS(fwd(0, 1)));
    DEL("(a) (b)", SELS(fwd(1, 2), fwd(5, 6)), 1, '(', "a b", SELS(fwd(0, 1), fwd(2, 3)));
}

/**
 * verify failed surround delete and replace leave buffer, selections, and undo tree unchanged.
 */
static void test_delete_not_found(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "(a) b");
    UndoId before = undo_tree_current(buffer_undo_tree(buf));
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(1, 2), fwd(4, 5)), 0);
    UndoId id = UNDO_NULL;
    TEST_ASSERT(surround_delete(buf, set, '(', &id) == STATUS_ERR_NOT_FOUND);
    expect_text(buf, "(a) b");
    expect_set(set, SELS(fwd(1, 2), fwd(4, 5)));
    TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(buf)), before));
    TEST_ASSERT(buffer_open_gen(buf) == 0);
    TEST_ASSERT(surround_delete(buf, set, 0xE9, &id) == STATUS_ERR_INVALID);
    TEST_ASSERT(surround_replace(buf, set, 0xE9, '(', &id) == STATUS_ERR_INVALID);
    TEST_ASSERT(surround_replace(buf, set, '(', 0x110000, &id) == STATUS_ERR_INVALID);
    TEST_ASSERT(surround_replace(buf, set, '(', '[', &id) == STATUS_ERR_NOT_FOUND);
    expect_text(buf, "(a) b");
    sel_set_destroy(set);
    buffer_destroy(buf);
}

/**
 * verify surround replacement updates delimiters and selections across pair kinds.
 */
static void test_replace(void) {
    REP("(a) (b)", SELS(fwd(1, 2), fwd(5, 6)), 1, '(', '[', "[a] [b]", SELS(fwd(1, 2), fwd(5, 6)));
    REP("(a)", SELS(fwd(0, 3)), 0, '(', ']', "[a]", SELS(fwd(0, 3)));
    REP("(a)", SELS(bwd(0, 3)), 0, ')', '{', "{a}", SELS(bwd(0, 3)));
    REP("(a)", SELS(fwd(1, 2)), 0, '(', 'B', "{a}", SELS(fwd(1, 2)));
    REP("\"hi\"", SELS(fwd(1, 3)), 0, '"', '(', "(hi)", SELS(fwd(1, 3)));
    REP("(hi)", SELS(fwd(1, 3)), 0, '(', '\'', "'hi'", SELS(fwd(1, 3)));
    REP("(a)", SELS(fwd(1, 2)), 0, '(', 0xAB,
        "\xC2\xAB"
        "a\xC2\xAB",
        SELS(fwd(2, 3)));
    REP("(a) (b)", SELS(fwd(1, 2), fwd(5, 6)), 0, '(', 0xAB,
        "\xC2\xAB"
        "a\xC2\xAB \xC2\xAB"
        "b\xC2\xAB",
        SELS(fwd(2, 3), fwd(8, 9)));
    REP("((a))", SELS(fwd(2, 3)), 0, '(', '[', "([a])", SELS(fwd(2, 3)));
    REP("(ab)", SELS(fwd(1, 2), fwd(2, 3)), 1, '(', '[', "[ab]", SELS(fwd(1, 2), fwd(2, 3)));
    REP("(a)", SELS(fwd(0, 1)), 0, '(', '[', "[a]", SELS(fwd(0, 1)));
    REP("(a)", SELS(fwd(2, 3)), 0, '(', '[', "[a]", SELS(fwd(2, 3)));
    REP("<a>", SELS(fwd(1, 2)), 0, '<', '(', "(a)", SELS(fwd(1, 2)));
    REP("*a*", SELS(fwd(1, 2)), 0, '*', '_', "_a_", SELS(fwd(1, 2)));
    REP("[x (a) y]", SELS(fwd(4, 5)), 0, '(', '{', "[x {a} y]", SELS(fwd(4, 5)));
}

/**
 * verify consecutive surround operations undo cleanly in reverse order.
 */
static void test_undo_branch(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "foo bar");
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(0, 3), fwd(4, 7)), 0);
    TEST_ASSERT(surround_add(buf, set, '(', nullptr) == STATUS_OK);
    sel_set_destroy(set);
    set_fill(&set, SELS(fwd(1, 2), fwd(7, 8)), 0);
    TEST_ASSERT(surround_replace(buf, set, '(', '[', nullptr) == STATUS_OK);
    expect_text(buf, "[foo] [bar]");
    TEST_ASSERT(surround_delete(buf, set, '[', nullptr) == STATUS_OK);
    expect_text(buf, "foo bar");
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    expect_text(buf, "[foo] [bar]");
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    expect_text(buf, "(foo) (bar)");
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    expect_text(buf, "foo bar");
    byte_buffer_destroy(steps);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

constexpr u64 OOM_MAX_STEPS = 200U;

/**
 * run one grouped selection edit that may run out of memory.
 *
 * @param index edit to run: add, delete, and replace a pair, or delete the selected text
 * @param buffer buffer holding "(ab) (cd)"
 * @param set selections inside both pairs
 * @return execution status of the edit
 */
static ExecStatus run_edit(u64 index, Buffer* buffer, SelectionSet* set) {
    const SelEditSpec spec = { SEL_EDIT_REPLACE, SEL_LAND_COVER };
    switch (index) {
    case 0U:
        return surround_add(buffer, set, '[', nullptr);
    case 1U:
        return surround_delete(buffer, set, '(', nullptr);
    case 2U:
        return surround_replace(buffer, set, '(', '[', nullptr);
    default:
        return sel_edit_apply(buffer, set, spec, (SelEditTexts){ nullptr, 0U }, nullptr);
    }
}

/**
 * run one grouped edit with memory failing at a chosen point and check a failure changes nothing.
 *
 * @param index edit passed to run_edit
 * @param point number of allocations to allow before failing
 * @return execution status of the edit
 */
static ExecStatus expect_atomic(u64 index, u64 point) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(fault_allocator_iface(&fault), &buf) == STATUS_OK);
    const BufferApplySpec fill = { .text = slice_from_cstr("(ab) (cd)") };
    TEST_ASSERT(buffer_apply_edit(buf, fill, nullptr) == STATUS_OK);
    SelectionSet* set = nullptr;
    set_fill(&set, SELS(fwd(1, 3), fwd(6, 8)), 1);
    fault_allocator_arm(&fault, point);
    const ExecStatus status = run_edit(index, buf, set);
    fault_allocator_disarm(&fault);
    TEST_ASSERT(status == STATUS_OK || status == STATUS_ERR_OOM);
    TEST_ASSERT(buffer_open_gen(buf) == 0U);
    if (status != STATUS_OK) {
        expect_text(buf, "(ab) (cd)");
        expect_set(set, SELS(fwd(1, 3), fwd(6, 8)));
        TEST_ASSERT(sel_set_primary_index(set) == 1U);
    }
    sel_set_destroy(set);
    buffer_destroy(buf);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    return status;
}

/**
 * verify grouped edits that run out of memory leave the text, selections, and undo group alone.
 */
static void test_edit_oom(void) {
    for (u64 index = 0U; index < 4U; index += 1U) {
        u64 point = 0U;
        while (expect_atomic(index, point) != STATUS_OK) {
            point += 1U;
            TEST_ASSERT(point < OOM_MAX_STEPS);
        }
        TEST_ASSERT(point > 0U);
    }
}

/**
 * register and execute all surround unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "add", test_add },           { "add_primary_and_invalid", test_add_invalid },
        { "delete", test_delete },     { "delete_not_found", test_delete_not_found },
        { "replace", test_replace },   { "undo_branch", test_undo_branch },
        { "edit_oom", test_edit_oom },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
