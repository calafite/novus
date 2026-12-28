/*
 * author: Walter Linhares
 * created: 2026-10-12
 * modified: 2026-12-28
 */
#include "../unit/selection_test_util.h"
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/cursor.h"
#include "selection/edit.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "selection/surround.h"
#include "selection/textobj.h"
#include "text/grapheme.h"

#include <stdint.h>

constexpr uint32_t FUZZ_SEEDS = 12;
constexpr uint32_t FUZZ_OPS_PER_SEED = 2000;
constexpr uint64_t TEXT_SOFT_CAP = 300;

static const char* const TOKENS[] = {
    "a",
    "b",
    "foo",
    "bar_baz",
    " ",
    "  ",
    "\t",
    "\n",
    "\n",
    "\r\n",
    "\xC3\xA9",
    "\xE6\x97\xA5",
    "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9",
    "\xFF",
    "\xC3\x28",
    "(",
    ")",
    "[",
    "]",
    "{",
    "}",
    "<",
    ">",
    "\"",
    "'",
    "`",
    ".",
    ",",
    "e\xCC\x81",
    "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8",
};
constexpr uint64_t TOKEN_COUNT = sizeof(TOKENS) / sizeof(TOKENS[0]);

static const char* const TARGETS[] = { "a", ",", "\xC3\xA9", "\xE6\x97\xA5", " ", "(", "o" };
constexpr uint64_t TARGET_COUNT = sizeof(TARGETS) / sizeof(TARGETS[0]);

static uint64_t splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t rng_range(uint64_t* rng, uint64_t bound) {
    return bound == 0 ? 0 : splitmix64(rng) % bound;
}

static void random_text(uint64_t* rng, ByteBuffer* out) {
    uint64_t tokens = 1 + rng_range(rng, 60);
    for (uint64_t i = 0; i < tokens; i += 1) {
        const char* t = TOKENS[rng_range(rng, TOKEN_COUNT)];
        TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(t)) == STATUS_OK);
    }
}

static void random_set(uint64_t* rng, uint64_t total, SelectionSet** out_set) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    uint64_t count = 1 + rng_range(rng, 4);
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t a = rng_range(rng, total + 1);
        uint64_t h = rng_range(rng, 3) == 0 ? a : rng_range(rng, total + 1);
        TEST_ASSERT(sel_set_push(set, (Selection){ .anchor = a, .head = h }) == STATUS_OK);
    }
    sel_set_set_primary(set, rng_range(rng, count));
    TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
    *out_set = set;
}

static void check_set(const Buffer* buf, const SelectionSet* set, bool boundaries) {
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(sel_set_count(set) >= 1);
    TEST_ASSERT(sel_set_is_normalized(set));
    TEST_ASSERT(sel_set_primary_index(set) < sel_set_count(set));
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1ULL << 16, &arena) == STATUS_OK);
    for (uint64_t i = 0; i < sel_set_count(set); i += 1) {
        Selection s = sel_set_items(set)[i];
        TEST_ASSERT(s.anchor <= total && s.head <= total);
        if (boundaries) {
            uint64_t snapped = 0;
            TEST_ASSERT(sel_snap_grapheme(buf, arena, s.anchor, &snapped) == STATUS_OK);
            TEST_ASSERT(snapped == s.anchor);
            TEST_ASSERT(sel_snap_grapheme(buf, arena, s.head, &snapped) == STATUS_OK);
            TEST_ASSERT(snapped == s.head);
        }
    }
    arena_destroy(arena);
}

static void read_all(const Buffer* buf, ByteBuffer* out) {
    u64 total = buffer_total_bytes(buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

static void differential_horizontal(
    const Buffer* buf,
    Selection before,
    MotionKind kind,
    Selection after
) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    read_all(buf, text);
    ByteSlice all = byte_buffer_slice(text);
    uint64_t anchor = grapheme_snap_floor(all, before.anchor);
    uint64_t head = grapheme_snap_floor(all, before.head);
    uint64_t c = head > anchor ? grapheme_prev_break(all, head) : head;
    c = kind == MOTION_RIGHT ? grapheme_next_break(all, c) : grapheme_prev_break(all, c);
    Selection want = { .anchor = c, .head = grapheme_next_break(all, c) };
    TEST_ASSERT(after.anchor == want.anchor && after.head == want.head);
    byte_buffer_destroy(text);
}

static MotionSpec random_motion(uint64_t* rng) {
    uint64_t kind_raw = rng_range(rng, MOTION_GOTO_FIRST_NONBLANK + 1);
    MotionSpec spec = {
        .kind = (MotionKind)kind_raw,
        .count = (uint32_t)(1 + rng_range(rng, 3)),
        .extend = rng_range(rng, 2) == 0,
        .target = slice_from_cstr(TARGETS[rng_range(rng, TARGET_COUNT)]),
    };
    return spec;
}

static bool always_rewrites(MotionKind kind) {
    switch (kind) {
    case MOTION_LEFT:
    case MOTION_RIGHT:
    case MOTION_UP:
    case MOTION_DOWN:
    case MOTION_GOTO_LINE:
    case MOTION_GOTO_LAST_LINE:
    case MOTION_GOTO_LINE_START:
    case MOTION_GOTO_LINE_END:
    case MOTION_GOTO_FIRST_NONBLANK:
        return true;
    case MOTION_WORD_NEXT_START:
    case MOTION_WORD_NEXT_END:
    case MOTION_WORD_PREV_START:
    case MOTION_LONG_WORD_NEXT_START:
    case MOTION_LONG_WORD_NEXT_END:
    case MOTION_LONG_WORD_PREV_START:
    case MOTION_FIND_NEXT:
    case MOTION_TILL_NEXT:
    case MOTION_FIND_PREV:
    case MOTION_TILL_PREV:
    case MOTION_SELECT_LINE:
        return false;
    }
    return false;
}

static void do_motion(uint64_t* rng, Buffer* buf, SelectionSet* set, GoalCols* goals) {
    MotionCtx ctx = make_ctx(buf);
    MotionSpec spec = random_motion(rng);
    SelectionSet* before = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &before) == STATUS_OK);
    TEST_ASSERT(motion_apply(&ctx, set, goals, spec) == STATUS_OK);
    check_set(buf, set, true);
    TEST_ASSERT(byte_buffer_length(goals->cols) == sel_set_count(set) * sizeof(uint32_t));
    if (!spec.extend && always_rewrites(spec.kind)) {
        for (uint64_t i = 0; i < sel_set_count(set); i += 1) {
            Selection s = sel_set_items(set)[i];
            TEST_ASSERT(s.anchor != s.head || s.head == buffer_total_bytes(buf));
        }
    }
    bool horizontal = spec.kind == MOTION_LEFT || spec.kind == MOTION_RIGHT;
    if (horizontal && !spec.extend && spec.count == 1 && sel_set_count(before) == 1
        && sel_set_count(set) == 1) {
        differential_horizontal(buf, sel_set_items(before)[0], spec.kind, sel_set_items(set)[0]);
    }
    sel_set_destroy(before);
}

static void do_geometry(uint64_t* rng, Buffer* buf, SelectionSet* set, GoalCols* goals) {
    MotionCtx ctx = make_ctx(buf);
    switch (rng_range(rng, 5)) {
    case 0:
        TEST_ASSERT(sel_collapse_cursor(buf, set) == STATUS_OK);
        check_set(buf, set, true);
        break;
    case 1:
        TEST_ASSERT(sel_set_flip(set) == STATUS_OK);
        break;
    case 2:
        TEST_ASSERT(sel_keep_primary(set) == STATUS_OK);
        break;
    case 3:
        TEST_ASSERT(sel_select_all(buf, set) == STATUS_OK);
        break;
    default:
        if (sel_set_count(set) < 40) {
            SelCopyDir dir = rng_range(rng, 2) == 0 ? SEL_COPY_DOWN : SEL_COPY_UP;
            TEST_ASSERT(
                sel_copy_line(&ctx, set, dir, (uint32_t)(1 + rng_range(rng, 3))) == STATUS_OK
            );
        }
        break;
    }
    check_set(buf, set, false);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

static void do_textobj(uint64_t* rng, Buffer* buf, SelectionSet* set, GoalCols* goals) {
    static const uint32_t keys[] = { 'w', 'W', 'p', '(', ')', '[', '{', '<', '"', '\'', '`' };
    TextObjSpec spec = { 0 };
    uint32_t key = keys[rng_range(rng, sizeof(keys) / sizeof(keys[0]))];
    TEST_ASSERT(textobj_from_char(key, &spec));
    spec.around = rng_range(rng, 2) == 0;
    spec.count = (uint32_t)(1 + rng_range(rng, 3));
    if (rng_range(rng, 5) == 0) {
        TEST_ASSERT(textobj_match_bracket(buf, set, rng_range(rng, 2) == 0) == STATUS_OK);
    } else {
        TEST_ASSERT(textobj_select(buf, set, spec) == STATUS_OK);
    }
    check_set(buf, set, false);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

static void do_surround(uint64_t* rng, Buffer* buf, SelectionSet* set, GoalCols* goals) {
    static const uint32_t keys[] = { '(', ')', '[', '{', '<', '"', '\'', '*', 0xAB };
    uint32_t key = keys[rng_range(rng, sizeof(keys) / sizeof(keys[0]))];
    uint32_t to_key = keys[rng_range(rng, sizeof(keys) / sizeof(keys[0]))];
    uint64_t op = rng_range(rng, 3);
    ByteBuffer* text_before = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text_before) == STATUS_OK);
    read_all(buf, text_before);
    SelectionSet* pre = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &pre) == STATUS_OK);
    UndoId undo_before = undo_tree_current(buffer_undo_tree(buf));
    UndoId id = UNDO_NULL;
    ExecStatus st = STATUS_OK;
    if (op == 0) {
        st = surround_add(buf, set, key, &id);
    } else if (op == 1) {
        st = surround_delete(buf, set, key < 0x80 ? key : '(', &id);
    } else {
        st = surround_replace(buf, set, key < 0x80 ? key : ')', to_key, &id);
    }
    TEST_ASSERT(st == STATUS_OK || st == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(buffer_open_gen(buf) == 0);
    if (st == STATUS_ERR_NOT_FOUND) {
        TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(buf)), undo_before));
    } else {
        check_set(buf, set, false);
        SelectionSet* post = nullptr;
        TEST_ASSERT(sel_set_clone(allocator_heap(), set, &post) == STATUS_OK);
        ByteBuffer* text_after = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text_after) == STATUS_OK);
        read_all(buf, text_after);
        ByteBuffer* steps = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
        SelectionSet* restored = nullptr;
        TEST_ASSERT(sel_set_create(allocator_heap(), &restored) == STATUS_OK);
        TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
        ByteBuffer* now = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &now) == STATUS_OK);
        read_all(buf, now);
        TEST_ASSERT(byte_buffer_length(now) == byte_buffer_length(text_before));
        TEST_ASSERT(
            byte_buffer_length(now) == 0
            || slice_eq(byte_buffer_slice(now), byte_buffer_slice(text_before))
        );
        TEST_ASSERT(restored_set(buf, steps, restored));
        TEST_ASSERT(sel_set_equal(restored, pre));
        TEST_ASSERT(buffer_redo(buf, steps) == STATUS_OK);
        read_all(buf, now);
        TEST_ASSERT(byte_buffer_length(now) == byte_buffer_length(text_after));
        TEST_ASSERT(
            byte_buffer_length(now) == 0
            || slice_eq(byte_buffer_slice(now), byte_buffer_slice(text_after))
        );
        TEST_ASSERT(restored_set(buf, steps, restored));
        TEST_ASSERT(sel_set_equal(restored, post));
        byte_buffer_destroy(now);
        sel_set_destroy(restored);
        byte_buffer_destroy(steps);
        byte_buffer_destroy(text_after);
        sel_set_destroy(post);
    }
    sel_set_destroy(pre);
    byte_buffer_destroy(text_before);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

static void do_edit(uint64_t* rng, Buffer* buf, SelectionSet* set, GoalCols* goals) {
    TEST_ASSERT(sel_collapse_cursor(buf, set) == STATUS_OK);
    ByteSlice text = slice_from_cstr(TOKENS[rng_range(rng, TOKEN_COUNT)]);
    SelEditKind kind = SEL_EDIT_INSERT_AFTER;
    if (buffer_total_bytes(buf) > TEXT_SOFT_CAP) {
        kind = SEL_EDIT_REPLACE;
        text = slice_empty();
    }
    TEST_ASSERT(
        sel_edit_apply(
            buf, set, (SelEditSpec){ kind, SEL_LAND_AFTER }, (SelEditTexts){ &text, 1 }, nullptr
        )
        == STATUS_OK
    );
    check_set(buf, set, false);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

static void run_seed(uint64_t seed) {
    uint64_t rng = seed * 0x1234567ULL + 99;
    ByteBuffer* initial = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &initial) == STATUS_OK);
    random_text(&rng, initial);
    Buffer* buf = nullptr;
    buf_from_bytes(&buf, byte_buffer_slice(initial));
    byte_buffer_destroy(initial);
    SelectionSet* set = nullptr;
    random_set(&rng, buffer_total_bytes(buf), &set);
    GoalCols goals = { 0 };
    goal_cols_init(&goals, allocator_heap());
    TEST_ASSERT(goal_cols_reset(&goals, sel_set_count(set)) == STATUS_OK);

    for (uint32_t op = 0; op < FUZZ_OPS_PER_SEED; op += 1) {
        uint64_t pick = rng_range(&rng, 100);
        if (pick < 70) {
            do_motion(&rng, buf, set, &goals);
        } else if (pick < 80) {
            do_geometry(&rng, buf, set, &goals);
        } else if (pick < 90) {
            do_textobj(&rng, buf, set, &goals);
        } else if (pick < 96) {
            do_surround(&rng, buf, set, &goals);
        } else {
            do_edit(&rng, buf, set, &goals);
        }
        if (sel_set_count(set) > 60) {
            TEST_ASSERT(sel_keep_primary(set) == STATUS_OK);
            TEST_ASSERT(goal_cols_reset(&goals, 1) == STATUS_OK);
        }
        if (buffer_total_bytes(buf) > 4 * TEXT_SOFT_CAP) {
            TEST_ASSERT(sel_select_all(buf, set) == STATUS_OK);
            SelEditSpec spec = { SEL_EDIT_REPLACE, SEL_LAND_AFTER };
            TEST_ASSERT(
                sel_edit_apply(buf, set, spec, (SelEditTexts){ nullptr, 0 }, nullptr) == STATUS_OK
            );
            TEST_ASSERT(goal_cols_reset(&goals, sel_set_count(set)) == STATUS_OK);
        }
    }
    goal_cols_destroy(&goals);
    sel_set_destroy(set);
    buffer_destroy(buf);
}

static void test_random_motion_sequences(void) {
    for (uint64_t seed = 1; seed <= FUZZ_SEEDS; seed += 1) {
        run_seed(seed);
    }
}

int main(void) {
    const TestCase cases[] = {
        { "random_motion_sequences", test_random_motion_sequences },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
