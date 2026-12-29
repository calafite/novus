/*
 * author: Walter Linhares
 * created: 2026-10-12
 * modified: 2026-12-29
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

constexpr u32 FUZZ_SEEDS = 12;
constexpr u32 FUZZ_OPS_PER_SEED = 2000;
constexpr u64 TEXT_SOFT_CAP = 300;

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
constexpr u64 TOKEN_COUNT = sizeof(TOKENS) / sizeof(TOKENS[0]);

static const char* const TARGETS[] = { "a", ",", "\xC3\xA9", "\xE6\x97\xA5", " ", "(", "o" };
constexpr u64 TARGET_COUNT = sizeof(TARGETS) / sizeof(TARGETS[0]);

/**
 * advance a splitmix64 PRNG state and return the next pseudo-random word.
 *
 * @param state non-null generator state
 * @return next 64-bit pseudo-random value
 */
static u64 splitmix64(u64* state) {
    u64 value = (*state += 0x9E3779B97F4A7C15ULL);
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

/**
 * sample a uniform pseudo-random integer strictly below bound.
 *
 * @param rng non-null generator state
 * @param bound exclusive upper bound, or zero to return zero
 * @return sampled integer in [0, bound)
 */
static u64 rng_range(u64* rng, u64 bound) {
    if (bound == 0U) {
        return 0U;
    }
    return splitmix64(rng) % bound;
}

/**
 * append a random sequence of text tokens into out.
 *
 * @param rng non-null generator state
 * @param out destination byte buffer
 */
static void random_text(u64* rng, ByteBuffer* out) {
    u64 tokens = 1U + rng_range(rng, 60U);
    for (u64 index = 0U; index < tokens; index += 1U) {
        const char* token = TOKENS[rng_range(rng, TOKEN_COUNT)];
        TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(token)) == STATUS_OK);
    }
}

/**
 * generate a normalized random selection set bounded by total.
 *
 * @param rng non-null generator state
 * @param total buffer length in bytes
 * @param out_set output receiving the allocated selection set
 */
static void random_set(u64* rng, u64 total, SelectionSet** out_set) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    u64 count = 1U + rng_range(rng, 4U);
    for (u64 index = 0U; index < count; index += 1U) {
        u64 anchor = rng_range(rng, total + 1U);
        u64 head = anchor;
        if (rng_range(rng, 3U) != 0U) {
            head = rng_range(rng, total + 1U);
        }
        TEST_ASSERT(sel_set_push(set, (Selection){ .anchor = anchor, .head = head }) == STATUS_OK);
    }
    sel_set_set_primary(set, rng_range(rng, count));
    TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
    *out_set = set;
}

/**
 * verify normalization, bounds, primary index, and optional grapheme boundary alignment.
 *
 * @param buffer target text buffer
 * @param set selection set under check
 * @param boundaries true to assert every endpoint lies on a grapheme cluster boundary
 */
static void check_set(const Buffer* buffer, const SelectionSet* set, bool boundaries) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(sel_set_count(set) >= 1U);
    TEST_ASSERT(sel_set_is_normalized(set));
    TEST_ASSERT(sel_set_primary_index(set) < sel_set_count(set));
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1ULL << 16, &arena) == STATUS_OK);
    for (u64 index = 0U; index < sel_set_count(set); index += 1U) {
        Selection selection = sel_set_items(set)[index];
        TEST_ASSERT(selection.anchor <= total && selection.head <= total);
        if (boundaries) {
            u64 snapped = 0U;
            TEST_ASSERT(sel_snap_grapheme(buffer, arena, selection.anchor, &snapped) == STATUS_OK);
            TEST_ASSERT(snapped == selection.anchor);
            TEST_ASSERT(sel_snap_grapheme(buffer, arena, selection.head, &snapped) == STATUS_OK);
            TEST_ASSERT(snapped == selection.head);
        }
    }
    arena_destroy(arena);
}

/**
 * copy all bytes from buffer into out, resizing out to match.
 *
 * @param buffer source text buffer
 * @param out destination byte buffer
 */
static void read_all(const Buffer* buffer, ByteBuffer* out) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0U) {
        TEST_ASSERT(buffer_read(buffer, 0U, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * cross-check a single-step horizontal motion against direct grapheme navigation.
 *
 * @param buffer source text buffer
 * @param before selection prior to motion
 * @param kind horizontal motion kind
 * @param after selection after motion
 */
static void differential_horizontal(
    const Buffer* buffer,
    Selection before,
    MotionKind kind,
    Selection after
) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &text) == STATUS_OK);
    read_all(buffer, text);
    ByteSlice all = byte_buffer_slice(text);
    u64 anchor = grapheme_snap_floor(all, before.anchor);
    u64 head = grapheme_snap_floor(all, before.head);
    u64 cursor = head;
    if (head > anchor) {
        cursor = grapheme_prev_break(all, head);
    }
    if (kind == MOTION_RIGHT) {
        cursor = grapheme_next_break(all, cursor);
    } else {
        cursor = grapheme_prev_break(all, cursor);
    }
    Selection want = { .anchor = cursor, .head = grapheme_next_break(all, cursor) };
    TEST_ASSERT(after.anchor == want.anchor && after.head == want.head);
    byte_buffer_destroy(text);
}

/**
 * generate a random motion specification.
 *
 * @param rng non-null generator state
 * @return randomized motion specification
 */
static MotionSpec random_motion(u64* rng) {
    u64 kind_raw = rng_range(rng, MOTION_GOTO_FIRST_NONBLANK + 1U);
    MotionSpec spec = {
        .kind = static_cast(MotionKind, kind_raw),
        .count = static_cast(u32, 1U + rng_range(rng, 3U)),
        .extend = rng_range(rng, 2U) == 0U,
        .target = slice_from_cstr(TARGETS[rng_range(rng, TARGET_COUNT)]),
    };
    return spec;
}

/**
 * report whether a non-extending motion always produces a non-empty selection before EOF.
 *
 * @param kind motion kind to classify
 * @return true when the motion always rewrites selections
 */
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

/**
 * apply a random motion and verify post-conditions and horizontal differential parity.
 *
 * @param rng non-null generator state
 * @param buffer target text buffer
 * @param set selection set mutated by the motion
 * @param goals goal columns tracker
 */
static void do_motion(u64* rng, Buffer* buffer, SelectionSet* set, GoalCols* goals) {
    MotionCtx context = make_ctx(buffer);
    MotionSpec spec = random_motion(rng);
    SelectionSet* before = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &before) == STATUS_OK);
    TEST_ASSERT(motion_apply(&context, set, goals, spec) == STATUS_OK);
    check_set(buffer, set, true);
    TEST_ASSERT(byte_buffer_length(goals->cols) == sel_set_count(set) * sizeof(u32));
    if (!spec.extend && always_rewrites(spec.kind)) {
        for (u64 index = 0U; index < sel_set_count(set); index += 1U) {
            Selection selection = sel_set_items(set)[index];
            bool non_empty = selection.anchor != selection.head;
            TEST_ASSERT(non_empty || selection.head == buffer_total_bytes(buffer));
        }
    }
    bool horizontal = spec.kind == MOTION_LEFT || spec.kind == MOTION_RIGHT;
    bool single_step = !spec.extend && spec.count == 1U;
    bool single_sel = sel_set_count(before) == 1U && sel_set_count(set) == 1U;
    if (horizontal && single_step) {
        if (single_sel) {
            differential_horizontal(
                buffer, sel_set_items(before)[0], spec.kind, sel_set_items(set)[0]
            );
        }
    }
    sel_set_destroy(before);
}

/**
 * apply a random selection geometry operation and verify invariants.
 *
 * @param rng non-null generator state
 * @param buffer target text buffer
 * @param set selection set mutated by the operation
 * @param goals goal columns tracker
 */
static void do_geometry(u64* rng, Buffer* buffer, SelectionSet* set, GoalCols* goals) {
    MotionCtx context = make_ctx(buffer);
    switch (rng_range(rng, 5U)) {
    case 0:
        TEST_ASSERT(sel_collapse_cursor(buffer, set) == STATUS_OK);
        check_set(buffer, set, true);
        break;
    case 1:
        TEST_ASSERT(sel_set_flip(set) == STATUS_OK);
        break;
    case 2:
        TEST_ASSERT(sel_keep_primary(set) == STATUS_OK);
        break;
    case 3:
        TEST_ASSERT(sel_select_all(buffer, set) == STATUS_OK);
        break;
    default:
        if (sel_set_count(set) < 40U) {
            SelCopyDir direction = SEL_COPY_UP;
            if (rng_range(rng, 2U) == 0U) {
                direction = SEL_COPY_DOWN;
            }
            u32 count = static_cast(u32, 1U + rng_range(rng, 3U));
            TEST_ASSERT(sel_copy_line(&context, set, direction, count) == STATUS_OK);
        }
        break;
    }
    check_set(buffer, set, false);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

/**
 * apply a random text-object or matching-bracket selection and verify invariants.
 *
 * @param rng non-null generator state
 * @param buffer target text buffer
 * @param set selection set mutated by the operation
 * @param goals goal columns tracker
 */
static void do_textobj(u64* rng, Buffer* buffer, SelectionSet* set, GoalCols* goals) {
    static const u32 keys[] = { 'w', 'W', 'p', '(', ')', '[', '{', '<', '"', '\'', '`' };
    TextObjSpec spec = { 0 };
    u32 key = keys[rng_range(rng, sizeof(keys) / sizeof(keys[0]))];
    TEST_ASSERT(textobj_from_char(key, &spec));
    spec.around = rng_range(rng, 2U) == 0U;
    spec.count = static_cast(u32, 1U + rng_range(rng, 3U));
    if (rng_range(rng, 5U) == 0U) {
        TEST_ASSERT(textobj_match_bracket(buffer, set, rng_range(rng, 2U) == 0U) == STATUS_OK);
    } else {
        TEST_ASSERT(textobj_select(buffer, set, spec) == STATUS_OK);
    }
    check_set(buffer, set, false);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

/**
 * assert that buffer contents match expected byte buffer verbatim.
 *
 * @param buffer target text buffer
 * @param expected expected byte buffer contents
 */
static void assert_text_match(const Buffer* buffer, const ByteBuffer* expected) {
    ByteBuffer* now = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &now) == STATUS_OK);
    read_all(buffer, now);
    TEST_ASSERT(byte_buffer_length(now) == byte_buffer_length(expected));
    TEST_ASSERT(
        byte_buffer_length(now) == 0U
        || slice_eq(byte_buffer_slice(now), byte_buffer_slice(expected))
    );
    byte_buffer_destroy(now);
}

/**
 * verify that undoing and redoing a surround edit restores both text and selections.
 *
 * @param buffer target text buffer
 * @param set selection set after surround edit
 * @param pre selection set before surround edit
 * @param text_before text before surround edit
 */
static void verify_surround_undo(
    Buffer* buffer,
    const SelectionSet* set,
    const SelectionSet* pre,
    const ByteBuffer* text_before
) {
    check_set(buffer, set, false);
    SelectionSet* post = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &post) == STATUS_OK);
    ByteBuffer* text_after = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &text_after) == STATUS_OK);
    read_all(buffer, text_after);
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &steps) == STATUS_OK);
    SelectionSet* restored = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &restored) == STATUS_OK);

    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    assert_text_match(buffer, text_before);
    TEST_ASSERT(restored_set(buffer, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, pre));

    TEST_ASSERT(buffer_redo(buffer, steps) == STATUS_OK);
    assert_text_match(buffer, text_after);
    TEST_ASSERT(restored_set(buffer, steps, restored));
    TEST_ASSERT(sel_set_equal(restored, post));

    sel_set_destroy(restored);
    byte_buffer_destroy(steps);
    byte_buffer_destroy(text_after);
    sel_set_destroy(post);
}

/**
 * apply a random surround add, delete, or replace operation and verify undo roundtrips.
 *
 * @param rng non-null generator state
 * @param buffer target text buffer
 * @param set selection set mutated by the operation
 * @param goals goal columns tracker
 */
static void do_surround(u64* rng, Buffer* buffer, SelectionSet* set, GoalCols* goals) {
    static const u32 keys[] = { '(', ')', '[', '{', '<', '"', '\'', '*', 0xAB };
    u32 key = keys[rng_range(rng, sizeof(keys) / sizeof(keys[0]))];
    u32 to_key = keys[rng_range(rng, sizeof(keys) / sizeof(keys[0]))];
    u64 op = rng_range(rng, 3U);
    ByteBuffer* text_before = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &text_before) == STATUS_OK);
    read_all(buffer, text_before);
    SelectionSet* pre = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), set, &pre) == STATUS_OK);
    UndoId undo_before = undo_tree_current(buffer_undo_tree(buffer));
    UndoId id = UNDO_NULL;
    ExecStatus status = STATUS_OK;
    if (op == 0U) {
        status = surround_add(buffer, set, key, &id);
    } else if (op == 1U) {
        u32 del_key = '(';
        if (key < 0x80U) {
            del_key = key;
        }
        status = surround_delete(buffer, set, del_key, &id);
    } else {
        u32 from_key = ')';
        if (key < 0x80U) {
            from_key = key;
        }
        status = surround_replace(buffer, set, from_key, to_key, &id);
    }
    TEST_ASSERT(status == STATUS_OK || status == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(buffer_open_gen(buffer) == 0U);
    if (status == STATUS_ERR_NOT_FOUND) {
        TEST_ASSERT(undo_id_eq(undo_tree_current(buffer_undo_tree(buffer)), undo_before));
    } else {
        verify_surround_undo(buffer, set, pre, text_before);
    }
    sel_set_destroy(pre);
    byte_buffer_destroy(text_before);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

/**
 * insert a random token or clear the selection when the buffer exceeds the soft cap.
 *
 * @param rng non-null generator state
 * @param buffer target text buffer
 * @param set selection set mutated by the edit
 * @param goals goal columns tracker
 */
static void do_edit(u64* rng, Buffer* buffer, SelectionSet* set, GoalCols* goals) {
    TEST_ASSERT(sel_collapse_cursor(buffer, set) == STATUS_OK);
    ByteSlice text = slice_from_cstr(TOKENS[rng_range(rng, TOKEN_COUNT)]);
    SelEditKind kind = SEL_EDIT_INSERT_AFTER;
    if (buffer_total_bytes(buffer) > TEXT_SOFT_CAP) {
        kind = SEL_EDIT_REPLACE;
        text = slice_empty();
    }
    TEST_ASSERT(
        sel_edit_apply(
            buffer, set, (SelEditSpec){ kind, SEL_LAND_AFTER }, (SelEditTexts){ &text, 1U }, nullptr
        )
        == STATUS_OK
    );
    check_set(buffer, set, false);
    TEST_ASSERT(goal_cols_reset(goals, sel_set_count(set)) == STATUS_OK);
}

/**
 * execute a randomized sequence of motions, geometry, text objects, surrounds, and edits.
 *
 * @param seed seed identifier
 */
static void run_seed(u64 seed) {
    u64 rng = seed * 0x1234567ULL + 99U;
    ByteBuffer* initial = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &initial) == STATUS_OK);
    random_text(&rng, initial);
    Buffer* buffer = nullptr;
    buf_from_bytes(&buffer, byte_buffer_slice(initial));
    byte_buffer_destroy(initial);
    SelectionSet* set = nullptr;
    random_set(&rng, buffer_total_bytes(buffer), &set);
    GoalCols goals = { 0 };
    goal_cols_init(&goals, allocator_heap());
    TEST_ASSERT(goal_cols_reset(&goals, sel_set_count(set)) == STATUS_OK);

    for (u32 op = 0U; op < FUZZ_OPS_PER_SEED; op += 1U) {
        u64 pick = rng_range(&rng, 100U);
        if (pick < 70U) {
            do_motion(&rng, buffer, set, &goals);
        } else if (pick < 80U) {
            do_geometry(&rng, buffer, set, &goals);
        } else if (pick < 90U) {
            do_textobj(&rng, buffer, set, &goals);
        } else if (pick < 96U) {
            do_surround(&rng, buffer, set, &goals);
        } else {
            do_edit(&rng, buffer, set, &goals);
        }
        if (sel_set_count(set) > 60U) {
            TEST_ASSERT(sel_keep_primary(set) == STATUS_OK);
            TEST_ASSERT(goal_cols_reset(&goals, 1U) == STATUS_OK);
        }
        if (buffer_total_bytes(buffer) > 4U * TEXT_SOFT_CAP) {
            TEST_ASSERT(sel_select_all(buffer, set) == STATUS_OK);
            SelEditSpec spec = { SEL_EDIT_REPLACE, SEL_LAND_AFTER };
            TEST_ASSERT(
                sel_edit_apply(buffer, set, spec, (SelEditTexts){ nullptr, 0U }, nullptr)
                == STATUS_OK
            );
            TEST_ASSERT(goal_cols_reset(&goals, sel_set_count(set)) == STATUS_OK);
        }
    }
    goal_cols_destroy(&goals);
    sel_set_destroy(set);
    buffer_destroy(buffer);
}

/**
 * execute the motion fuzzer across all configured seeds.
 */
static void test_random_motion_sequences(void) {
    for (u64 seed = 1U; seed <= FUZZ_SEEDS; seed += 1U) {
        run_seed(seed);
    }
}

/**
 * run the motion fuzz test suite.
 *
 * @return exit status code
 */
int main(void) {
    const TestCase cases[] = {
        { "random_motion_sequences", test_random_motion_sequences },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
