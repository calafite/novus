/*
 * author: Walter Linhares
 * created: 2026-10-11
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "selection/surround.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>

typedef enum : uint8_t {
    OP_ADD = 0,
    OP_DELETE,
    OP_REPLACE,
} Op;

static void run_case(
    uint32_t line,
    const char* before,
    const Selection* in,
    uint64_t in_count,
    uint64_t primary,
    Op op,
    uint32_t key,
    uint32_t to_key,
    const char* after,
    const Selection* out,
    uint64_t out_count
) {
    Buffer* buf = nullptr;
    buf_from(&buf, before);
    SelectionSet* set = nullptr;
    set_fill(&set, in, in_count, primary);
    SelectionSet* pre = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &pre) == STATUS_OK);
    UndoId id = UNDO_NULL;
    ExecStatus st = STATUS_OK;
    switch (op) {
    case OP_ADD:
        st = surround_add(buf, set, key, &id);
        break;
    case OP_DELETE:
        st = surround_delete(buf, set, key, &id);
        break;
    case OP_REPLACE:
        st = surround_replace(buf, set, key, to_key, &id);
        break;
    }
    TEST_ASSERT(st == STATUS_OK);
    expect_text_at(line, buf, after);
    expect_set_at(line, set, out, out_count);
    SelectionSet* post = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &post) == STATUS_OK);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    SelectionSet* restored = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &restored) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    expect_text_at(line, buf, before);
    TEST_ASSERT(restored_set(buf, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, pre));
    TEST_ASSERT(buffer_redo(buf, steps) == STATUS_OK);
    expect_text_at(line, buf, after);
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

#define ADD(before, in, primary, key, after, out) \
    run_case((uint32_t)__LINE__, before, in, primary, OP_ADD, key, 0, after, out)

#define DEL(before, in, primary, key, after, out) \
    run_case((uint32_t)__LINE__, before, in, primary, OP_DELETE, key, 0, after, out)

#define REP(before, in, primary, from, to, after, out) \
    run_case((uint32_t)__LINE__, before, in, primary, OP_REPLACE, from, to, after, out)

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

static void test_add_primary_and_invalid(void) {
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

static void test_undo_branch_after_surround(void) {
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
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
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

int main(void) {
    const TestCase cases[] = {
        { "add", test_add },         { "add_primary_and_invalid", test_add_primary_and_invalid },
        { "delete", test_delete },   { "delete_not_found", test_delete_not_found },
        { "replace", test_replace }, { "undo_branch", test_undo_branch_after_surround },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
