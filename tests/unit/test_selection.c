/*
 * author: Walter Linhares
 * created: 2026-10-03
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/cursor.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "test_harness.h"

#include <stdint.h>

constexpr uint64_t ARENA_CAP = 1ULL << 16;

static Selection fwd(uint64_t start, uint64_t end) {
    return (Selection){ .anchor = start, .head = end };
}

static Selection bwd(uint64_t start, uint64_t end) {
    return (Selection){ .anchor = end, .head = start };
}

static Selection pt(uint64_t pos) {
    return sel_point(pos);
}

static void set_fill(
    SelectionSet** out_set,
    const Selection* sels,
    uint64_t count,
    uint64_t primary
) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (uint64_t i = 0; i < count; i += 1) {
        TEST_ASSERT(sel_set_push(set, sels[i]) == STATUS_OK);
    }
    if (count > 0) {
        sel_set_set_primary(set, primary);
    }
    *out_set = set;
}

static void expect_set(
    const SelectionSet* set,
    const Selection* expected,
    uint64_t count,
    uint64_t primary
) {
    TEST_ASSERT(sel_set_count(set) == count);
    TEST_ASSERT(sel_set_primary_index(set) == primary);
    const Selection* got = sel_set_items(set);
    for (uint64_t i = 0; i < count; i += 1) {
        TEST_ASSERT(got[i].anchor == expected[i].anchor);
        TEST_ASSERT(got[i].head == expected[i].head);
    }
    TEST_ASSERT(sel_set_is_normalized(set));
}

#define SELS(...) \
    (const Selection[]){ __VA_ARGS__ }, \
        (sizeof((const Selection[]){ __VA_ARGS__ }) / sizeof(Selection))

static void normalize_case(
    const Selection* in,
    uint64_t in_count,
    uint64_t in_primary,
    const Selection* out,
    uint64_t out_count,
    uint64_t out_primary
) {
    SelectionSet* set = nullptr;
    set_fill(&set, in, in_count, in_primary);
    TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
    expect_set(set, out, out_count, out_primary);
    TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
    expect_set(set, out, out_count, out_primary);
    sel_set_destroy(set);
}

static void buf_from(Buffer** buf_out, const char* text) {
    TEST_ASSERT(buffer_create_empty(allocator_heap(), buf_out) == STATUS_OK);
    Buffer* buf = *buf_out;
    ByteSlice s = slice_from_cstr(text);
    if (s.len > 0) {
        TEST_ASSERT(buffer_apply_edit(buf, (BufferApplySpec){ .text = s }, nullptr) == STATUS_OK);
    }
}

static void expect_text(const Buffer* buf, const char* expected) {
    ByteSlice want = slice_from_cstr(expected);
    TEST_ASSERT(buffer_total_bytes(buf) == want.len);
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &got) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(got, want.len) == STATUS_OK);
    TEST_ASSERT(buffer_read(buf, 0, want.len, byte_buffer_mutable_data(got)) == STATUS_OK);
    TEST_ASSERT(want.len == 0 || slice_eq(byte_buffer_slice(got), want));
    byte_buffer_destroy(got);
}

static void test_selection_basics(void) {
    Selection f = fwd(3, 7);
    Selection b = bwd(3, 7);
    TEST_ASSERT(sel_start(f) == 3 && sel_end(f) == 7 && sel_len(f) == 4);
    TEST_ASSERT(sel_start(b) == 3 && sel_end(b) == 7 && sel_len(b) == 4);
    TEST_ASSERT(sel_is_forward(f) && !sel_is_forward(b));
    TEST_ASSERT(sel_is_empty(pt(5)) && sel_is_forward(pt(5)) && sel_len(pt(5)) == 0);
    Selection r = sel_from_range(2, 9, false);
    TEST_ASSERT(r.anchor == 9 && r.head == 2);
    Selection collapsed = sel_collapse(f);
    TEST_ASSERT(collapsed.anchor == 7 && collapsed.head == 7);
    Selection extended = sel_extend(f, 12);
    TEST_ASSERT(extended.anchor == 3 && extended.head == 12);
    Selection flipped = sel_flip(f);
    TEST_ASSERT(flipped.anchor == 7 && flipped.head == 3);
    ByteRange rng = sel_range(b);
    TEST_ASSERT(rng.start.raw == 3 && rng.end.raw == 7);
    TEST_ASSERT(sel_contains(f, 3) && sel_contains(f, 6) && !sel_contains(f, 7));
    TEST_ASSERT(!sel_contains(pt(5), 5));
}

static void test_normalize_sort_merge_adjacency(void) {
    normalize_case(
        SELS(fwd(10, 12), fwd(0, 3), fwd(5, 6)), 0, SELS(fwd(0, 3), fwd(5, 6), fwd(10, 12)), 2
    );
    normalize_case(SELS(fwd(0, 5), fwd(3, 8)), 0, SELS(fwd(0, 8)), 0);
    normalize_case(SELS(fwd(3, 8), fwd(0, 5)), 0, SELS(fwd(0, 8)), 0);
    normalize_case(SELS(fwd(0, 5), fwd(5, 8)), 1, SELS(fwd(0, 5), fwd(5, 8)), 1);
    normalize_case(SELS(fwd(0, 10), fwd(2, 4)), 1, SELS(fwd(0, 10)), 0);
    normalize_case(SELS(fwd(2, 4), fwd(0, 10)), 0, SELS(fwd(0, 10)), 0);
    normalize_case(SELS(fwd(0, 3), fwd(2, 5), fwd(4, 8)), 2, SELS(fwd(0, 8)), 0);
    normalize_case(
        SELS(fwd(0, 4), fwd(1, 3), fwd(2, 6), fwd(9, 10)), 3, SELS(fwd(0, 6), fwd(9, 10)), 1
    );
    normalize_case(
        SELS(fwd(5, 9), fwd(0, 5), fwd(9, 12)), 2, SELS(fwd(0, 5), fwd(5, 9), fwd(9, 12)), 2
    );
    normalize_case(SELS(fwd(0, 3), fwd(2, 5), fwd(10, 11)), 1, SELS(fwd(0, 5), fwd(10, 11)), 0);
    normalize_case(SELS(fwd(0, 3), fwd(2, 5), fwd(10, 11)), 2, SELS(fwd(0, 5), fwd(10, 11)), 1);

    SelectionSet* empty = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &empty) == STATUS_OK);
    TEST_ASSERT(sel_set_normalize(empty) == STATUS_OK);
    TEST_ASSERT(sel_set_count(empty) == 0 && sel_set_is_normalized(empty));
    sel_set_destroy(empty);
}

/**
 * verify normalization preserves order and primary beyond inline storage.
 */
static void test_large_sort(void) {
    constexpr u64 count = 65U;
    constexpr u64 primary = 7U;
    Selection input[count] = { 0 };
    for (u64 index = 0U; index < count; index += 1U) {
        const u64 start = (count - index) * 2U;
        input[index] = fwd(start, start + 1U);
    }

    SelectionSet* set = nullptr;
    set_fill(&set, input, count, primary);
    TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
    TEST_ASSERT(sel_set_count(set) == count);
    TEST_ASSERT(sel_set_primary_index(set) == count - 1U - primary);
    const Selection* items = sel_set_items(set);
    for (u64 index = 0U; index < count; index += 1U) {
        const u64 start = (index + 1U) * 2U;
        TEST_ASSERT(items[index].anchor == start);
        TEST_ASSERT(items[index].head == start + 1U);
    }
    TEST_ASSERT(sel_set_is_normalized(set));
    sel_set_destroy(set);
}

static void test_normalize_direction(void) {
    normalize_case(SELS(bwd(0, 5), bwd(3, 8)), 0, SELS(bwd(0, 8)), 0);
    normalize_case(SELS(fwd(0, 5), fwd(3, 8)), 1, SELS(fwd(0, 8)), 0);
    normalize_case(SELS(fwd(0, 5), bwd(3, 8), fwd(20, 21)), 2, SELS(bwd(0, 8), fwd(20, 21)), 1);
    normalize_case(SELS(bwd(0, 5), fwd(3, 8), fwd(20, 21)), 2, SELS(fwd(0, 8), fwd(20, 21)), 1);
    normalize_case(SELS(fwd(0, 5), bwd(3, 8)), 0, SELS(fwd(0, 8)), 0);
    normalize_case(SELS(fwd(0, 5), bwd(3, 8)), 1, SELS(bwd(0, 8)), 0);
    normalize_case(SELS(fwd(0, 5), bwd(3, 5)), 0, SELS(fwd(0, 5)), 0);
    normalize_case(SELS(fwd(0, 3), bwd(0, 3)), 1, SELS(bwd(0, 3)), 0);
    normalize_case(SELS(bwd(0, 3), fwd(0, 3), fwd(9, 10)), 2, SELS(fwd(0, 3), fwd(9, 10)), 1);
    normalize_case(SELS(bwd(0, 10), pt(4)), 1, SELS(bwd(0, 10)), 0);
    normalize_case(SELS(fwd(0, 10), pt(4)), 1, SELS(fwd(0, 10)), 0);
}

static void test_normalize_zero_width(void) {
    normalize_case(SELS(pt(4), pt(4)), 1, SELS(pt(4)), 0);
    normalize_case(SELS(pt(4), pt(4), pt(4)), 2, SELS(pt(4)), 0);
    normalize_case(SELS(pt(1), pt(4), pt(4), pt(9)), 3, SELS(pt(1), pt(4), pt(9)), 2);
    normalize_case(SELS(pt(1), pt(2)), 1, SELS(pt(1), pt(2)), 1);
    normalize_case(SELS(fwd(0, 4), pt(4)), 1, SELS(fwd(0, 4), pt(4)), 1);
    normalize_case(SELS(pt(4), fwd(0, 4)), 0, SELS(fwd(0, 4), pt(4)), 1);
    normalize_case(SELS(pt(0), fwd(0, 4)), 1, SELS(pt(0), fwd(0, 4)), 1);
    normalize_case(SELS(fwd(0, 4), pt(0)), 0, SELS(pt(0), fwd(0, 4)), 1);
    normalize_case(SELS(fwd(0, 4), pt(2)), 1, SELS(fwd(0, 4)), 0);
    normalize_case(SELS(pt(2), fwd(0, 4)), 0, SELS(fwd(0, 4)), 0);
    normalize_case(SELS(fwd(0, 4), pt(4), fwd(4, 8)), 2, SELS(fwd(0, 4), pt(4), fwd(4, 8)), 2);
    normalize_case(
        SELS(fwd(0, 4), pt(4), pt(4), fwd(4, 8)), 2, SELS(fwd(0, 4), pt(4), fwd(4, 8)), 1
    );
    normalize_case(SELS(fwd(0, 4), pt(5)), 1, SELS(fwd(0, 4), pt(5)), 1);
}

static void test_normalize_is_normalized_predicate(void) {
    const Selection ok[] = { fwd(0, 2), pt(2), fwd(2, 4), pt(4) };
    const Selection overlap[] = { fwd(0, 3), fwd(2, 4) };
    const Selection unsorted[] = { fwd(3, 4), fwd(0, 1) };
    const Selection dup_points[] = { pt(3), pt(3) };
    const Selection inner_point[] = { fwd(0, 4), pt(2) };
    SelectionSet* set = nullptr;
    set_fill(&set, ok, 4, 3);
    TEST_ASSERT(sel_set_is_normalized(set));
    sel_set_destroy(set);
    set_fill(&set, overlap, 2, 0);
    TEST_ASSERT(!sel_set_is_normalized(set));
    sel_set_destroy(set);
    set_fill(&set, unsorted, 2, 0);
    TEST_ASSERT(!sel_set_is_normalized(set));
    sel_set_destroy(set);
    set_fill(&set, dup_points, 2, 0);
    TEST_ASSERT(!sel_set_is_normalized(set));
    sel_set_destroy(set);
    set_fill(&set, inner_point, 2, 0);
    TEST_ASSERT(!sel_set_is_normalized(set));
    sel_set_destroy(set);
}

static void test_clamp_and_clone(void) {
    const Selection in[] = { fwd(2, 5), fwd(8, 9), bwd(9, 12) };
    SelectionSet* set = nullptr;
    set_fill(&set, in, 3, 2);
    SelectionSet* copy = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &copy) == STATUS_OK);
    TEST_ASSERT(sel_set_equal(set, copy));
    TEST_ASSERT(sel_set_clamp(set, 6) == STATUS_OK);
    const Selection want[] = { fwd(2, 5), pt(6) };
    expect_set(set, want, 2, 1);
    TEST_ASSERT(!sel_set_equal(set, copy));
    sel_set_destroy(copy);
    sel_set_destroy(set);
}

static void expect_cell(
    const Buffer* buf,
    Arena* arena,
    Selection sel,
    uint64_t start,
    uint64_t end,
    bool is_eof
) {
    CursorCell cell = { 0 };
    TEST_ASSERT(sel_cursor_cell(buf, arena, sel, &cell) == STATUS_OK);
    TEST_ASSERT(cell.start == start);
    TEST_ASSERT(cell.end == end);
    TEST_ASSERT(cell.is_eof == is_eof);
}

static void expect_snap(const Buffer* buf, Arena* arena, uint64_t pos, uint64_t want) {
    uint64_t got = 0;
    TEST_ASSERT(sel_snap_grapheme(buf, arena, pos, &got) == STATUS_OK);
    TEST_ASSERT(got == want);
}

#define CURSOR_TEXT \
    "a" \
    "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7" \
    "\xE6\x97\xA5\xE6\x9C\xAC" \
    "\xFF" \
    "b" \
    "\r\n"

static void test_cursor_cells(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, CURSOR_TEXT);
    TEST_ASSERT(buffer_total_bytes(buf) == 29);
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &arena) == STATUS_OK);

    expect_cell(buf, arena, fwd(0, 1), 0, 1, false);
    expect_cell(buf, arena, fwd(0, 19), 1, 19, false);
    expect_cell(buf, arena, fwd(0, 22), 19, 22, false);
    expect_cell(buf, arena, fwd(19, 25), 22, 25, false);
    expect_cell(buf, arena, fwd(0, 26), 25, 26, false);
    expect_cell(buf, arena, fwd(26, 29), 27, 29, false);

    expect_cell(buf, arena, bwd(0, 5), 0, 1, false);
    expect_cell(buf, arena, bwd(1, 19), 1, 19, false);
    expect_cell(buf, arena, bwd(19, 25), 19, 22, false);
    expect_cell(buf, arena, bwd(25, 27), 25, 26, false);
    expect_cell(buf, arena, bwd(27, 29), 27, 29, false);
    expect_cell(buf, arena, bwd(26, 29), 26, 27, false);

    expect_cell(buf, arena, pt(19), 19, 22, false);
    expect_cell(buf, arena, pt(1), 1, 19, false);

    expect_cell(buf, arena, bwd(27, 29), 27, 29, false);
    expect_cell(buf, arena, pt(29), 29, 29, true);
    expect_cell(buf, arena, fwd(0, 100), 27, 29, false);

    expect_cell(buf, arena, fwd(0, 10), 0, 1, false);
    expect_cell(buf, arena, bwd(10, 20), 1, 19, false);
    expect_cell(buf, arena, bwd(28, 29), 27, 29, false);

    arena_destroy(arena);
    buffer_destroy(buf);
}

static void test_cursor_eof_and_empty(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "");
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &arena) == STATUS_OK);
    expect_cell(buf, arena, pt(0), 0, 0, true);
    expect_cell(buf, arena, bwd(0, 0), 0, 0, true);
    arena_destroy(arena);
    buffer_destroy(buf);

    buf_from(&buf, "ab\n");
    TEST_ASSERT(arena_create(ARENA_CAP, &arena) == STATUS_OK);
    expect_cell(buf, arena, fwd(0, 3), 2, 3, false);
    expect_cell(buf, arena, pt(3), 3, 3, true);
    expect_cell(buf, arena, bwd(2, 3), 2, 3, false);
    arena_destroy(arena);
    buffer_destroy(buf);
}

static void test_snap_grapheme(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, CURSOR_TEXT);
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &arena) == STATUS_OK);
    expect_snap(buf, arena, 0, 0);
    expect_snap(buf, arena, 1, 1);
    expect_snap(buf, arena, 3, 1);
    expect_snap(buf, arena, 8, 1);
    expect_snap(buf, arena, 18, 1);
    expect_snap(buf, arena, 19, 19);
    expect_snap(buf, arena, 20, 19);
    expect_snap(buf, arena, 23, 22);
    expect_snap(buf, arena, 25, 25);
    expect_snap(buf, arena, 28, 27);
    expect_snap(buf, arena, 29, 29);
    expect_snap(buf, arena, 500, 29);

    Selection sel = fwd(3, 20);
    TEST_ASSERT(sel_snap(buf, arena, &sel) == STATUS_OK);
    TEST_ASSERT(sel.anchor == 1 && sel.head == 19);
    arena_destroy(arena);
    buffer_destroy(buf);
}

static void test_cursor_long_cluster_grows_window(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("a")) == STATUS_OK);
    for (uint32_t i = 0; i < 400; i += 1) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("\xCC\x81")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("b")) == STATUS_OK);
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .text = byte_buffer_slice(text) }, nullptr)
        == STATUS_OK
    );
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &arena) == STATUS_OK);
    expect_snap(buf, arena, 400, 0);
    expect_cell(buf, arena, bwd(0, 802), 0, 801, false);
    expect_cell(buf, arena, fwd(0, 801), 0, 801, false);
    arena_destroy(arena);
    buffer_destroy(buf);
    byte_buffer_destroy(text);
}

static ChangeSet* make_changes(const Change* items, uint64_t count) {
    ChangeSet* cs = nullptr;
    TEST_ASSERT(change_set_create(allocator_heap(), &cs) == STATUS_OK);
    uint64_t acc_ins = 0;
    uint64_t acc_del = 0;
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t cur_pos = items[i].pos + acc_ins - acc_del;
        TEST_ASSERT(
            change_set_record_open(cs, cur_pos, items[i].deleted_len, items[i].inserted_len)
            == STATUS_OK
        );
        acc_ins += items[i].inserted_len;
        acc_del += items[i].deleted_len;
    }
    return cs;
}

static void map_case(
    const Change* changes,
    uint64_t change_count,
    SelMapDir dir,
    PosAssoc point_assoc,
    const Selection* in,
    uint64_t in_count,
    uint64_t in_primary,
    const Selection* want,
    uint64_t want_count,
    uint64_t want_primary
) {
    ChangeSet* cs = make_changes(changes, change_count);
    SelectionSet* set = nullptr;
    set_fill(&set, in, in_count, in_primary);
    TEST_ASSERT(sel_set_map(set, cs, dir, point_assoc) == STATUS_OK);
    expect_set(set, want, want_count, want_primary);
    sel_set_destroy(set);
    change_set_destroy(cs);
}

static void map_one(
    const Change* changes,
    uint64_t change_count,
    PosAssoc point_assoc,
    Selection in,
    Selection want
) {
    map_case(changes, change_count, SEL_MAP_FORWARD, point_assoc, &in, 1, 0, &want, 1, 0);
}

static void test_map_insert_boundaries(void) {
    const Change ins[] = { { .pos = 5, .deleted_len = 0, .inserted_len = 3 } };
    map_one(ins, 1, ASSOC_AFTER, fwd(2, 5), fwd(2, 5));
    map_one(ins, 1, ASSOC_AFTER, fwd(5, 8), fwd(8, 11));
    map_one(ins, 1, ASSOC_AFTER, fwd(3, 7), fwd(3, 10));
    map_one(ins, 1, ASSOC_AFTER, fwd(9, 11), fwd(12, 14));
    map_one(ins, 1, ASSOC_AFTER, fwd(0, 4), fwd(0, 4));
    map_one(ins, 1, ASSOC_AFTER, bwd(2, 5), bwd(2, 5));
    map_one(ins, 1, ASSOC_AFTER, bwd(5, 8), bwd(8, 11));
    map_one(ins, 1, ASSOC_AFTER, bwd(3, 7), bwd(3, 10));

    map_one(ins, 1, ASSOC_AFTER, pt(4), pt(4));
    map_one(ins, 1, ASSOC_AFTER, pt(5), pt(8));
    map_one(ins, 1, ASSOC_AFTER, pt(6), pt(9));
    map_one(ins, 1, ASSOC_BEFORE, pt(4), pt(4));
    map_one(ins, 1, ASSOC_BEFORE, pt(5), pt(5));
    map_one(ins, 1, ASSOC_BEFORE, pt(6), pt(9));

    const Selection both[] = { fwd(2, 5), fwd(5, 8) };
    const Selection both_want[] = { fwd(2, 5), fwd(8, 11) };
    map_case(ins, 1, SEL_MAP_FORWARD, ASSOC_AFTER, both, 2, 1, both_want, 2, 1);
}

static void test_map_delete_and_replace(void) {
    const Change del[] = { { .pos = 5, .deleted_len = 3, .inserted_len = 0 } };
    map_one(del, 1, ASSOC_AFTER, fwd(2, 6), fwd(2, 5));
    map_one(del, 1, ASSOC_AFTER, fwd(6, 9), fwd(5, 6));
    map_one(del, 1, ASSOC_AFTER, fwd(6, 8), pt(5));
    map_one(del, 1, ASSOC_AFTER, bwd(4, 10), bwd(4, 7));
    map_one(del, 1, ASSOC_AFTER, fwd(5, 8), pt(5));
    map_one(del, 1, ASSOC_AFTER, fwd(1, 3), fwd(1, 3));
    map_one(del, 1, ASSOC_AFTER, fwd(8, 12), fwd(5, 9));
    map_one(del, 1, ASSOC_AFTER, fwd(5, 6), pt(5));
    map_one(del, 1, ASSOC_BEFORE, pt(6), pt(5));

    const Change rep[] = { { .pos = 5, .deleted_len = 4, .inserted_len = 2 } };
    map_one(rep, 1, ASSOC_AFTER, fwd(6, 8), fwd(5, 7));
    map_one(rep, 1, ASSOC_AFTER, bwd(6, 8), bwd(5, 7));
    map_one(rep, 1, ASSOC_AFTER, fwd(3, 7), fwd(3, 5));
    map_one(rep, 1, ASSOC_AFTER, fwd(7, 12), fwd(7, 10));
    map_one(rep, 1, ASSOC_AFTER, fwd(5, 9), fwd(5, 7));
    map_one(rep, 1, ASSOC_AFTER, fwd(0, 12), fwd(0, 10));
}

static void test_map_collapse_merges(void) {
    const Change del[] = { { .pos = 2, .deleted_len = 8, .inserted_len = 0 } };
    const Selection in[] = { fwd(0, 1), fwd(3, 5), fwd(6, 8), fwd(12, 14) };
    const Selection want[] = { fwd(0, 1), pt(2), fwd(4, 6) };
    map_case(del, 1, SEL_MAP_FORWARD, ASSOC_AFTER, in, 4, 2, want, 3, 1);

    const Selection pts[] = { pt(1), pt(4), pt(7), pt(10) };
    const Selection pts_want[] = { pt(1), pt(2) };
    map_case(del, 1, SEL_MAP_FORWARD, ASSOC_BEFORE, pts, 4, 3, pts_want, 2, 1);
}

static void test_map_multiple_changes_and_inverse(void) {
    const Change changes[] = {
        { .pos = 2, .deleted_len = 0, .inserted_len = 1 },
        { .pos = 6, .deleted_len = 2, .inserted_len = 0 },
        { .pos = 12, .deleted_len = 1, .inserted_len = 4 },
    };
    const Selection in[] = {
        pt(0), fwd(1, 2), fwd(2, 4), bwd(5, 7), fwd(8, 12), fwd(12, 13), pt(20)
    };
    ChangeSet* cs = make_changes(changes, 3);
    SelectionSet* set = nullptr;
    set_fill(&set, in, 7, 4);
    TEST_ASSERT(sel_set_map(set, cs, SEL_MAP_FORWARD, ASSOC_AFTER) == STATUS_OK);
    const Selection* got = sel_set_items(set);
    TEST_ASSERT(sel_set_count(set) == 7);
    TEST_ASSERT(got[0].head == 0);
    TEST_ASSERT(got[1].anchor == 1 && got[1].head == 2);
    TEST_ASSERT(got[2].anchor == 3 && got[2].head == 5);
    TEST_ASSERT(got[3].anchor == 7 && got[3].head == 6);
    TEST_ASSERT(got[4].anchor == 7 && got[4].head == 11);
    TEST_ASSERT(got[5].anchor == 11 && got[5].head == 15);
    TEST_ASSERT(got[6].head == 22);
    TEST_ASSERT(sel_set_primary_index(set) == 4);
    sel_set_destroy(set);
    change_set_destroy(cs);
}

static void test_map_inverse(void) {
    const Change ins[] = { { .pos = 5, .deleted_len = 0, .inserted_len = 3 } };
    const Selection in[] = { fwd(8, 11) };
    const Selection want[] = { fwd(5, 8) };
    map_case(ins, 1, SEL_MAP_INVERSE, ASSOC_AFTER, in, 1, 0, want, 1, 0);
    const Selection inside[] = { fwd(6, 7) };
    const Selection collapsed[] = { pt(5) };
    map_case(ins, 1, SEL_MAP_INVERSE, ASSOC_AFTER, inside, 1, 0, collapsed, 1, 0);
    const Selection over[] = { fwd(4, 9) };
    const Selection over_want[] = { fwd(4, 6) };
    map_case(ins, 1, SEL_MAP_INVERSE, ASSOC_AFTER, over, 1, 0, over_want, 1, 0);

    const Change mixed[] = {
        { .pos = 1, .deleted_len = 2, .inserted_len = 0 },
        { .pos = 6, .deleted_len = 0, .inserted_len = 2 },
    };
    ChangeSet* cs = make_changes(mixed, 2);
    ChangeSet* inv = nullptr;
    TEST_ASSERT(change_set_invert(allocator_heap(), cs, &inv) == STATUS_OK);
    const Selection probe[] = { fwd(0, 1), fwd(1, 4), fwd(4, 5), bwd(6, 9), pt(12) };
    SelectionSet* via_inverse_mode = nullptr;
    SelectionSet* via_inverse_set = nullptr;
    set_fill(&via_inverse_mode, probe, 5, 3);
    set_fill(&via_inverse_set, probe, 5, 3);
    TEST_ASSERT(sel_set_map(via_inverse_mode, cs, SEL_MAP_INVERSE, ASSOC_BEFORE) == STATUS_OK);
    TEST_ASSERT(sel_set_map(via_inverse_set, inv, SEL_MAP_FORWARD, ASSOC_BEFORE) == STATUS_OK);
    TEST_ASSERT(sel_set_equal(via_inverse_mode, via_inverse_set));
    sel_set_destroy(via_inverse_mode);
    sel_set_destroy(via_inverse_set);
    change_set_destroy(inv);
    change_set_destroy(cs);
}

static void test_serialization_roundtrip(void) {
    const Selection sels[] = { pt(0),         fwd(0, 3),        bwd(3, 9),
                               pt(9),         fwd(100, 100000), bwd(100000, 1ULL << 40),
                               pt(1ULL << 41) };
    for (uint64_t primary = 0; primary < 7; primary += 1) {
        SelectionSet* set = nullptr;
        set_fill(&set, sels, 7, primary);
        TEST_ASSERT(sel_set_is_normalized(set));
        ByteBuffer* blob = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &blob) == STATUS_OK);
        TEST_ASSERT(sel_set_encode(set, blob) == STATUS_OK);
        SelectionSet* back = nullptr;
        TEST_ASSERT(sel_set_create(allocator_heap(), &back) == STATUS_OK);
        TEST_ASSERT(sel_set_decode(back, byte_buffer_slice(blob)) == STATUS_OK);
        TEST_ASSERT(sel_set_equal(set, back));
        byte_buffer_destroy(blob);
        sel_set_destroy(back);
        sel_set_destroy(set);
    }

    SelectionSet* empty = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &empty) == STATUS_OK);
    ByteBuffer* blob = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &blob) == STATUS_OK);
    TEST_ASSERT(sel_set_encode(empty, blob) == STATUS_OK);
    SelectionSet* back = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &back) == STATUS_OK);
    TEST_ASSERT(sel_set_decode(back, byte_buffer_slice(blob)) == STATUS_OK);
    TEST_ASSERT(sel_set_count(back) == 0);

    sel_set_clear(empty);
    TEST_ASSERT(sel_set_push(empty, pt(5)) == STATUS_OK);
    byte_buffer_clear(blob);
    TEST_ASSERT(sel_set_encode(empty, blob) == STATUS_OK);
    TEST_ASSERT(byte_buffer_length(blob) == 5);
    byte_buffer_destroy(blob);
    sel_set_destroy(back);
    sel_set_destroy(empty);
}

static void expect_decode_invalid(const uint8_t* bytes, uint64_t len) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    TEST_ASSERT(sel_set_decode(set, slice_from_parts(bytes, len)) == STATUS_ERR_INVALID);
    TEST_ASSERT(sel_set_count(set) == 0);
    sel_set_destroy(set);
}

static void test_serialization_rejects_malformed(void) {
    const uint8_t empty_blob[] = { 0 };
    expect_decode_invalid(empty_blob, 0);
    const uint8_t bad_version[] = { 2, 1, 0, 0, 0 };
    expect_decode_invalid(bad_version, sizeof(bad_version));
    const uint8_t legacy_cursor[] = { 5, 0, 0, 0, 0, 0, 0, 0 };
    expect_decode_invalid(legacy_cursor, sizeof(legacy_cursor));
    const uint8_t truncated[] = { 1, 1, 0, 5 };
    expect_decode_invalid(truncated, sizeof(truncated));
    const uint8_t trailing[] = { 1, 1, 0, 5, 0, 0 };
    expect_decode_invalid(trailing, sizeof(trailing));
    const uint8_t primary_oob[] = { 1, 1, 1, 5, 0 };
    expect_decode_invalid(primary_oob, sizeof(primary_oob));
    const uint8_t empty_primary[] = { 1, 0, 1 };
    expect_decode_invalid(empty_primary, sizeof(empty_primary));
    const uint8_t huge_count[] = { 1, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0, 5, 0 };
    expect_decode_invalid(huge_count, sizeof(huge_count));
    const uint8_t dup_points[] = { 1, 2, 0, 5, 0, 0, 0 };
    expect_decode_invalid(dup_points, sizeof(dup_points));
    const uint8_t noncanonical[] = { 1, 1, 0, 0x85, 0x00, 0 };
    expect_decode_invalid(noncanonical, sizeof(noncanonical));
    const uint8_t overflow_gap[] = { 1,    2,    0,    0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                     0xFF, 0xFF, 0xFF, 0x7F, 0,    0xFF, 0xFF, 0xFF,
                                     0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 0 };
    expect_decode_invalid(overflow_gap, sizeof(overflow_gap));
    const uint8_t varint_too_long[] = { 1,    1,    0,    0xFF, 0xFF, 0xFF, 0xFF,
                                        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 0 };
    expect_decode_invalid(varint_too_long, sizeof(varint_too_long));
}

static void expect_sweep(
    const char* text,
    const Selection* in,
    uint64_t count,
    uint64_t primary,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count,
    const char* want_text,
    const Selection* want,
    uint64_t want_count,
    uint64_t want_primary
) {
    Buffer* buf = nullptr;
    buf_from(&buf, text);
    SelectionSet* set = nullptr;
    set_fill(&set, in, count, primary);
    TEST_ASSERT(
        sel_edit_apply(buf, set, spec, (SelEditTexts){ texts, text_count }, nullptr) == STATUS_OK
    );
    expect_text(buf, want_text);
    expect_set(set, want, want_count, want_primary);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

static void test_sweep_replace(void) {
    const Selection in[] = { fwd(0, 5), bwd(6, 11) };
    const ByteSlice texts[] = { slice_from_cstr("HI"), slice_from_cstr("EARTH!!") };
    const Selection cover[] = { fwd(0, 2), bwd(3, 10) };
    expect_sweep(
        "hello world", in, 2, 1, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, texts, 2,
        "HI EARTH!!", cover, 2, 1
    );
    const Selection before[] = { pt(0), pt(3) };
    expect_sweep(
        "hello world", in, 2, 0, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_BEFORE }, texts, 2,
        "HI EARTH!!", before, 2, 0
    );
    const Selection after[] = { pt(2), pt(10) };
    expect_sweep(
        "hello world", in, 2, 0, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_AFTER }, texts, 2,
        "HI EARTH!!", after, 2, 0
    );
    expect_sweep(
        "hello world", in, 2, 1, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_KEEP }, texts, 2,
        "HI EARTH!!", cover, 2, 1
    );
}

static void test_sweep_uniform_text_and_mixed_sizes(void) {
    const Selection in[] = { fwd(0, 1), fwd(2, 6), pt(7), fwd(9, 10) };
    const ByteSlice one[] = { slice_from_cstr("<->") };
    const Selection want[] = { fwd(0, 3), fwd(4, 7), fwd(8, 11), fwd(13, 16) };
    expect_sweep(
        "a-bcde-f-g", in, 4, 2, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, one, 1,
        "<->-<->-<->f-<->", want, 4, 2
    );
}

static void test_sweep_deletes_and_collapse(void) {
    const Selection in[] = { fwd(0, 5), fwd(6, 11) };
    const Selection want[] = { pt(0), pt(1) };
    expect_sweep(
        "hello world", in, 2, 1, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0, " ",
        want, 2, 1
    );

    const Selection adjacent[] = { fwd(0, 2), fwd(2, 4), fwd(5, 6) };
    const Selection collapsed[] = { pt(0), pt(1) };
    expect_sweep(
        "abcdefg", adjacent, 3, 1, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0,
        "eg", collapsed, 2, 0
    );

    const Selection everything[] = { fwd(0, 3), fwd(3, 6) };
    const Selection one_point[] = { pt(0) };
    expect_sweep(
        "abcdef", everything, 2, 1, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, nullptr, 0,
        "", one_point, 1, 0
    );
}

static void test_sweep_insert_variants(void) {
    const Selection in[] = { fwd(0, 2), fwd(2, 4) };
    const ByteSlice texts[] = { slice_from_cstr("X"), slice_from_cstr("Y") };
    const Selection after_keep[] = { fwd(0, 2), fwd(3, 5) };
    expect_sweep(
        "abcd", in, 2, 0, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_KEEP }, texts, 2, "abXcdY",
        after_keep, 2, 0
    );
    const Selection after_collapse[] = { pt(3), pt(6) };
    expect_sweep(
        "abcd", in, 2, 1, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_AFTER }, texts, 2,
        "abXcdY", after_collapse, 2, 1
    );
    const Selection after_cover[] = { fwd(2, 3), fwd(5, 6) };
    expect_sweep(
        "abcd", in, 2, 1, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_COVER }, texts, 2,
        "abXcdY", after_cover, 2, 1
    );

    const Selection before_keep[] = { fwd(1, 3), fwd(4, 6) };
    expect_sweep(
        "abcd", in, 2, 1, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, texts, 2,
        "XabYcd", before_keep, 2, 1
    );
    const Selection before_collapse[] = { pt(0), pt(3) };
    expect_sweep(
        "abcd", in, 2, 0, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_BEFORE }, texts, 2,
        "XabYcd", before_collapse, 2, 0
    );
    const Selection before_cover[] = { fwd(0, 1), fwd(3, 4) };
    expect_sweep(
        "abcd", in, 2, 0, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_COVER }, texts, 2,
        "XabYcd", before_cover, 2, 0
    );

    const Selection backward[] = { bwd(0, 2), bwd(3, 4) };
    const Selection backward_keep[] = { bwd(1, 3), bwd(5, 6) };
    expect_sweep(
        "abcd", backward, 2, 1, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, texts, 2,
        "XabcYd", backward_keep, 2, 1
    );
}

static void test_sweep_points_insert_everywhere(void) {
    const Selection in[] = { pt(0), pt(1), pt(3), pt(4) };
    const ByteSlice one[] = { slice_from_cstr("-") };
    const Selection want[] = { pt(1), pt(3), pt(6), pt(8) };
    expect_sweep(
        "abcd", in, 4, 2, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_AFTER }, one, 1,
        "-a-bc-d-", want, 4, 2
    );

    const Selection empty_text[] = { fwd(0, 2), pt(4) };
    expect_sweep(
        "abcd", empty_text, 2, 0, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_KEEP }, nullptr, 0,
        "abcd", empty_text, 2, 0
    );
}

static void test_sweep_multibyte_payloads(void) {
    const Selection in[] = { fwd(0, 3), fwd(3, 4) };
    const ByteSlice texts[] = { slice_from_cstr("\xF0\x9F\x98\x80"), slice_from_cstr("") };
    const Selection want[] = { fwd(0, 4), pt(4) };
    expect_sweep(
        "\xE2\x82\xAC"
        "x"
        "tail",
        in, 2, 1, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, texts, 2,
        "\xF0\x9F\x98\x80"
        "tail",
        want, 2, 1
    );
}

static void test_sweep_change_set_and_open_group(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abcdef");
    const Selection in[] = { fwd(0, 2), fwd(4, 5) };
    SelectionSet* set = nullptr;
    set_fill(&set, in, 2, 0);
    const ByteSlice texts[] = { slice_from_cstr("XYZ"), slice_from_cstr("") };
    ChangeSet* changes = nullptr;
    TEST_ASSERT(change_set_create(allocator_heap(), &changes) == STATUS_OK);
    SelEditSpec spec = { SEL_EDIT_REPLACE, SEL_LAND_COVER };
    TEST_ASSERT(buffer_begin_edit(buf, slice_empty()) == STATUS_OK);
    TEST_ASSERT(sel_edit_sweep(buf, set, spec, (SelEditTexts){ texts, 2 }, changes) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 2);
    const Change* items = change_set_items(changes);
    TEST_ASSERT(items[0].pos == 0 && items[0].deleted_len == 2 && items[0].inserted_len == 3);
    TEST_ASSERT(items[1].pos == 4 && items[1].deleted_len == 1 && items[1].inserted_len == 0);
    TEST_ASSERT(change_set_count(buffer_open_changes(buf)) == 2);

    const ByteSlice bang[] = { slice_from_cstr("!") };
    SelEditSpec typing = { SEL_EDIT_INSERT_AFTER, SEL_LAND_AFTER };
    TEST_ASSERT(sel_edit_sweep(buf, set, typing, (SelEditTexts){ bang, 1 }, nullptr) == STATUS_OK);
    expect_text(buf, "XYZ!cd!f");
    const Selection typed[] = { pt(4), pt(7) };
    expect_set(set, typed, 2, 0);
    TEST_ASSERT(buffer_commit_edit(buf, slice_empty(), nullptr) == STATUS_OK);
    expect_text(buf, "XYZ!cd!f");
    change_set_destroy(changes);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

static void test_sweep_adjacent_changes_merge_in_buffer(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abcdef");
    const Selection in[] = { fwd(0, 2), fwd(2, 4) };
    SelectionSet* set = nullptr;
    set_fill(&set, in, 2, 0);
    const ByteSlice texts[] = { slice_from_cstr("1"), slice_from_cstr("22") };
    UndoId id = UNDO_NULL;
    TEST_ASSERT(
        sel_edit_apply(
            buf, set, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, (SelEditTexts){ texts, 2 },
            &id
        )
        == STATUS_OK
    );
    expect_text(buf, "122ef");
    const ChangeSet* cs = undo_node_changes(undo_tree_get_const(buffer_undo_tree(buf), id));
    TEST_ASSERT(change_set_count(cs) == 1);
    TEST_ASSERT(change_set_items(cs)[0].deleted_len == 4);
    TEST_ASSERT(change_set_items(cs)[0].inserted_len == 3);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

static bool restored_set(const Buffer* buf, const ByteBuffer* steps, SelectionSet* out) {
    uint64_t count = byte_buffer_length(steps) / (uint64_t)sizeof(UndoStep);
    if (count == 0) {
        return false;
    }
    const UndoStep* last = &((const UndoStep*)byte_buffer_data(steps))[count - 1];
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), last->node_id);
    ByteSlice blob =
        last->is_inverse ? undo_node_pre_selection(node) : undo_node_post_selection(node);
    return sel_set_decode(out, blob) == STATUS_OK;
}

static void test_undo_restores_selection_sets(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "one two three four");
    const Selection start[] = { fwd(0, 3), bwd(4, 7), fwd(8, 13), pt(18) };
    SelectionSet* set = nullptr;
    set_fill(&set, start, 4, 2);
    SelectionSet* pre = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &pre) == STATUS_OK);
    const ByteSlice texts[] = { slice_from_cstr("1"), slice_from_cstr("22"), slice_from_cstr("333"),
                                slice_from_cstr("4444") };
    TEST_ASSERT(
        sel_edit_apply(
            buf, set, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, (SelEditTexts){ texts, 4 },
            nullptr
        )
        == STATUS_OK
    );
    expect_text(buf, "1 22 333 four4444");
    SelectionSet* post = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &post) == STATUS_OK);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    SelectionSet* restored = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &restored) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    expect_text(buf, "one two three four");
    TEST_ASSERT(restored_set(buf, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, pre));
    TEST_ASSERT(buffer_redo(buf, steps) == STATUS_OK);
    expect_text(buf, "1 22 333 four4444");
    TEST_ASSERT(restored_set(buf, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, post));

    byte_buffer_destroy(steps);
    sel_set_destroy(restored);
    sel_set_destroy(post);
    sel_set_destroy(pre);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

static void test_no_op_sweep_creates_no_node(void) {
    Buffer* buf = nullptr;
    buf_from(&buf, "abc");
    UndoId before = undo_tree_current(buffer_undo_tree(buf));
    const Selection in[] = { fwd(0, 1), pt(2) };
    SelectionSet* set = nullptr;
    set_fill(&set, in, 2, 0);
    UndoId id = UNDO_NULL;
    TEST_ASSERT(
        sel_edit_apply(
            buf, set, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_KEEP },
            (SelEditTexts){ nullptr, 0 }, &id
        )
        == STATUS_OK
    );
    TEST_ASSERT(undo_id_eq(id, before));
    sel_set_destroy(set);
    buffer_destroy(buf);
}

static void test_sweep_large_k_linear(void) {
    constexpr uint64_t K = 20000;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    for (uint64_t i = 0; i < K; i += 1) {
        TEST_ASSERT(byte_buffer_append(text, SLICE_LIT("ab ")) == STATUS_OK);
    }
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .text = byte_buffer_slice(text) }, nullptr)
        == STATUS_OK
    );
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (uint64_t i = 0; i < K; i += 1) {
        TEST_ASSERT(sel_set_push(set, fwd(i * 3, i * 3 + 2)) == STATUS_OK);
    }
    const ByteSlice one[] = { slice_from_cstr("XYZ") };
    UndoId id = UNDO_NULL;
    TEST_ASSERT(
        sel_edit_apply(
            buf, set, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, (SelEditTexts){ one, 1 },
            &id
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_total_bytes(buf) == K * 4);
    TEST_ASSERT(
        change_set_count(undo_node_changes(undo_tree_get_const(buffer_undo_tree(buf), id))) == K
    );
    const Selection* items = sel_set_items(set);
    TEST_ASSERT(items[K - 1].anchor == (K - 1) * 4 && items[K - 1].head == (K - 1) * 4 + 3);
    sel_set_destroy(set);
    buffer_destroy(buf);
    byte_buffer_destroy(text);
}

int main(void) {
    const TestCase cases[] = {
        { "selection_basics", test_selection_basics },
        { "normalize_sort_merge_adjacency", test_normalize_sort_merge_adjacency },
        { "large_sort", test_large_sort },
        { "normalize_direction", test_normalize_direction },
        { "normalize_zero_width", test_normalize_zero_width },
        { "normalize_predicate", test_normalize_is_normalized_predicate },
        { "clamp_and_clone", test_clamp_and_clone },
        { "cursor_cells", test_cursor_cells },
        { "cursor_eof_and_empty", test_cursor_eof_and_empty },
        { "snap_grapheme", test_snap_grapheme },
        { "cursor_long_cluster", test_cursor_long_cluster_grows_window },
        { "map_insert_boundaries", test_map_insert_boundaries },
        { "map_delete_and_replace", test_map_delete_and_replace },
        { "map_collapse_merges", test_map_collapse_merges },
        { "map_multiple_changes", test_map_multiple_changes_and_inverse },
        { "map_inverse", test_map_inverse },
        { "serialization_roundtrip", test_serialization_roundtrip },
        { "serialization_malformed", test_serialization_rejects_malformed },
        { "sweep_replace", test_sweep_replace },
        { "sweep_uniform_text", test_sweep_uniform_text_and_mixed_sizes },
        { "sweep_deletes_collapse", test_sweep_deletes_and_collapse },
        { "sweep_insert_variants", test_sweep_insert_variants },
        { "sweep_points", test_sweep_points_insert_everywhere },
        { "sweep_multibyte", test_sweep_multibyte_payloads },
        { "sweep_change_set_open_group", test_sweep_change_set_and_open_group },
        { "sweep_adjacent_merge", test_sweep_adjacent_changes_merge_in_buffer },
        { "undo_restores_sets", test_undo_restores_selection_sets },
        { "no_op_sweep", test_no_op_sweep_creates_no_node },
        { "sweep_large_k", test_sweep_large_k_linear },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
