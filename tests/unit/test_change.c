/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "buffer_test_internal.h"
#include "buffer/change.h"
#include "change_internal.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <string.h>

/**
 * assert that a recorded change matches the expected offset and lengths.
 *
 * @param got recorded change entry to inspect
 * @param offset expected starting byte offset
 * @param del_len expected deleted byte count
 * @param ins_len expected inserted byte count
 */
static void assert_change_eq(Change got, u64 offset, u64 del_len, u64 ins_len) {
    TEST_ASSERT(got.pos == offset);
    TEST_ASSERT(got.deleted_len == del_len);
    TEST_ASSERT(got.inserted_len == ins_len);
}

/**
 * verify composition of adjacent, overlapping, cancelling, and cloned open edits.
 */
static void test_record_open_composition(void) {
    ChangeSet* changes = nullptr;
    TEST_ASSERT(change_set_create(test_allocator(), &changes) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 0);
    TEST_ASSERT(change_map_pos(changes, 42, ASSOC_BEFORE) == 42);
    TEST_ASSERT(change_map_pos(changes, 42, ASSOC_AFTER) == 42);

    TEST_ASSERT(change_set_record_open(changes, 5, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 6, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 7, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 1);
    assert_change_eq(change_set_items(changes)[0], 5, 0, 3);

    TEST_ASSERT(change_set_record_open(changes, 6, 0, 2) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 1);
    assert_change_eq(change_set_items(changes)[0], 5, 0, 5);

    TEST_ASSERT(change_set_record_open(changes, 7, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 1);
    assert_change_eq(change_set_items(changes)[0], 5, 0, 3);

    TEST_ASSERT(change_set_record_open(changes, 5, 3, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 0);

    change_set_clear(changes);
    TEST_ASSERT(change_set_record_open(changes, 5, 3, 2) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 4, 4, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 1);
    assert_change_eq(change_set_items(changes)[0], 4, 5, 0);

    change_set_clear(changes);
    TEST_ASSERT(change_set_record_open(changes, 2, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 5, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 2);
    assert_change_eq(change_set_items(changes)[0], 2, 0, 1);
    assert_change_eq(change_set_items(changes)[1], 4, 0, 1);

    TEST_ASSERT(change_set_record_open(changes, 3, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 1);
    assert_change_eq(change_set_items(changes)[0], 2, 2, 2);

    change_set_clear(changes);
    TEST_ASSERT(change_set_record_open(changes, 20, 2, 5) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 2, 1, 0) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 9, 0, 3) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 3);
    assert_change_eq(change_set_items(changes)[0], 2, 1, 0);
    assert_change_eq(change_set_items(changes)[1], 10, 0, 3);
    assert_change_eq(change_set_items(changes)[2], 20, 2, 5);

    ChangeSet* cloned = nullptr;
    TEST_ASSERT(change_set_clone(test_allocator(), changes, &cloned) == STATUS_OK);
    TEST_ASSERT(change_set_count(cloned) == 3);
    assert_change_eq(change_set_items(cloned)[0], 2, 1, 0);
    assert_change_eq(change_set_items(cloned)[1], 10, 0, 3);
    assert_change_eq(change_set_items(cloned)[2], 20, 2, 5);

    change_set_destroy(cloned);
    change_set_destroy(changes);
}

/**
 * verify single and batch position mapping alongside change set inversion round trips.
 */
static void test_invert_and_mapping(void) {
    ChangeSet* changes = nullptr;
    TEST_ASSERT(change_set_create(test_allocator(), &changes) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 3, 0, 4) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 14, 5, 2) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 20, 3, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(changes) == 3);
    assert_change_eq(change_set_items(changes)[0], 3, 0, 4);
    assert_change_eq(change_set_items(changes)[1], 10, 5, 2);
    assert_change_eq(change_set_items(changes)[2], 19, 3, 0);

    TEST_ASSERT(change_map_pos(changes, 0, ASSOC_BEFORE) == 0);
    TEST_ASSERT(change_map_pos(changes, 2, ASSOC_AFTER) == 2);
    TEST_ASSERT(change_map_pos(changes, 3, ASSOC_BEFORE) == 3);
    TEST_ASSERT(change_map_pos(changes, 3, ASSOC_AFTER) == 7);
    TEST_ASSERT(change_map_pos(changes, 4, ASSOC_BEFORE) == 8);
    TEST_ASSERT(change_map_pos(changes, 10, ASSOC_AFTER) == 14);
    TEST_ASSERT(change_map_pos(changes, 12, ASSOC_BEFORE) == 14);
    TEST_ASSERT(change_map_pos(changes, 12, ASSOC_AFTER) == 16);
    TEST_ASSERT(change_map_pos(changes, 15, ASSOC_BEFORE) == 16);
    TEST_ASSERT(change_map_pos(changes, 19, ASSOC_AFTER) == 20);
    TEST_ASSERT(change_map_pos(changes, 20, ASSOC_BEFORE) == 20);
    TEST_ASSERT(change_map_pos(changes, 20, ASSOC_AFTER) == 20);
    TEST_ASSERT(change_map_pos(changes, 22, ASSOC_BEFORE) == 20);
    TEST_ASSERT(change_map_pos(changes, 25, ASSOC_AFTER) == 23);

    u64 positions_before[] = { 0, 2, 3, 4, 10, 12, 15, 19, 20, 22, 25 };
    u64 expected_before[] = { 0, 2, 3, 8, 14, 14, 16, 20, 20, 20, 23 };
    u64 n_pos = static_cast(u64, sizeof(positions_before) / sizeof(positions_before[0]));
    change_map_positions(changes, positions_before, n_pos, ASSOC_BEFORE);
    for (u64 index = 0; index < n_pos; index += 1) {
        TEST_ASSERT(positions_before[index] == expected_before[index]);
    }

    u64 positions_after[] = { 0, 2, 3, 4, 10, 12, 15, 19, 20, 22, 25 };
    u64 expected_after[] = { 0, 2, 7, 8, 14, 16, 16, 20, 20, 20, 23 };
    change_map_positions(changes, positions_after, n_pos, ASSOC_AFTER);
    for (u64 index = 0; index < n_pos; index += 1) {
        TEST_ASSERT(positions_after[index] == expected_after[index]);
    }

    ChangeSet* inv = nullptr;
    ChangeSet* roundtrip = nullptr;
    TEST_ASSERT(change_set_invert(test_allocator(), changes, &inv) == STATUS_OK);
    TEST_ASSERT(change_set_count(inv) == 3);
    assert_change_eq(change_set_items(inv)[0], 3, 4, 0);
    assert_change_eq(change_set_items(inv)[1], 14, 2, 5);
    assert_change_eq(change_set_items(inv)[2], 20, 0, 3);

    TEST_ASSERT(change_set_invert(test_allocator(), inv, &roundtrip) == STATUS_OK);
    TEST_ASSERT(change_set_count(roundtrip) == 3);
    for (u64 index = 0; index < 3; index += 1) {
        Change orig = change_set_items(changes)[index];
        Change back = change_set_items(roundtrip)[index];
        assert_change_eq(back, orig.pos, orig.deleted_len, orig.inserted_len);
    }

    TEST_ASSERT(change_map_pos(inv, change_map_pos(changes, 0, ASSOC_BEFORE), ASSOC_BEFORE) == 0);
    TEST_ASSERT(change_map_pos(inv, change_map_pos(changes, 2, ASSOC_BEFORE), ASSOC_BEFORE) == 2);
    TEST_ASSERT(change_map_pos(inv, change_map_pos(changes, 17, ASSOC_BEFORE), ASSOC_BEFORE) == 17);
    TEST_ASSERT(change_map_pos(inv, change_map_pos(changes, 25, ASSOC_BEFORE), ASSOC_BEFORE) == 25);

    change_set_destroy(roundtrip);
    change_set_destroy(inv);
    change_set_destroy(changes);
}

constexpr u32 MODEL_INSERTED = UINT32_MAX;
constexpr u64 MODEL_LEN = 400;
constexpr u32 MODEL_EDITS = 120;

/**
 * advance a deterministic LCG state for randomized edit model generation.
 *
 * @param state non-null generator state updated in place
 * @return next pseudo-random integer
 */
static u64 model_next(u64* state) {
    *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
    return *state >> 33U;
}

/**
 * apply one delete-and-insert edit directly to the reference origin-tracking model array.
 *
 * @param model array mapping each current offset to its origin offset or MODEL_INSERTED
 * @param length current model element count updated in place
 * @param offset starting index of the edit
 * @param del number of elements deleted
 * @param ins number of inserted marker elements added
 */
static void model_apply(u32* model, u64* length, u64 offset, u64 del, u64 ins) {
    if (ins > del) {
        for (u64 index = *length; index > offset + del; index -= 1) {
            model[index - 1 - del + ins] = model[index - 1];
        }
    } else {
        for (u64 index = offset + del; index < *length; index += 1) {
            model[index - del + ins] = model[index];
        }
    }
    for (u64 index = 0; index < ins; index += 1) {
        model[offset + index] = MODEL_INSERTED;
    }
    *length = *length - del + ins;
}

/**
 * assert that a recorded ChangeSet and its cursors agree with the reference model.
 *
 * @param changes recorded change set to validate
 * @param model reference model array after applying edits
 * @param model_len current number of elements in model
 */
static void verify_against_model(const ChangeSet* changes, const u32* model, u64 model_len) {
    u64 count = change_set_count(changes);
    const Change* items = change_set_items(changes);
    const u64* new_starts = change_set_new_starts(changes);
    TEST_ASSERT(new_starts != nullptr || count == 0);
    u64 acc_del = 0;
    u64 acc_ins = 0;
    for (u64 index = 0; index < count; index += 1) {
        TEST_ASSERT(items[index].deleted_len + items[index].inserted_len > 0);
        TEST_ASSERT(new_starts[index] == items[index].pos - acc_del + acc_ins);
        if (index > 0) {
            TEST_ASSERT(items[index].pos > items[index - 1].pos + items[index - 1].deleted_len);
        }
        acc_del += items[index].deleted_len;
        acc_ins += items[index].inserted_len;
    }
    TEST_ASSERT(MODEL_LEN - acc_del + acc_ins == model_len);

    ChangeCursor fwd_cursor = { 0 };
    change_cursor_init(&fwd_cursor, changes, false);
    for (u64 index = 0; index < model_len; index += 1) {
        if (model[index] == MODEL_INSERTED) {
            continue;
        }
        u64 pre = model[index];
        TEST_ASSERT(change_map_pos(changes, pre, ASSOC_AFTER) == index);
        TEST_ASSERT(change_cursor_map(&fwd_cursor, pre, ASSOC_AFTER) == index);
    }

    ChangeCursor inv_cursor = { 0 };
    change_cursor_init(&inv_cursor, changes, true);
    u64 expected_pre = 0;
    for (u64 index = 0; index < model_len; index += 1) {
        if (model[index] != MODEL_INSERTED) {
            expected_pre = model[index];
            TEST_ASSERT(change_map_inverse(changes, index, ASSOC_AFTER) == expected_pre);
            TEST_ASSERT(change_cursor_map(&inv_cursor, index, ASSOC_AFTER) == expected_pre);
        } else {
            u64 via_cursor = change_cursor_map(&inv_cursor, index, ASSOC_BEFORE);
            TEST_ASSERT(via_cursor == change_map_inverse(changes, index, ASSOC_BEFORE));
        }
    }
}

typedef struct {
    u64 state;
    u32* model;
    u64 length;
    u64 cursor;
    bool ascending;
} ModelState;

/**
 * sample one randomized edit against the model and record it into changes.
 *
 * @param model_state mutable pseudo-random generator, model array, and cursor state
 * @param changes change set receiving the recorded edit
 */
static void step_model_edit(ModelState* model_state, ChangeSet* changes) {
    u64 del = 0;
    if (model_next(&model_state->state) % 3U == 0) {
        del = model_next(&model_state->state) % 6U;
    }
    u64 ins = 0;
    if (model_next(&model_state->state) % 4U != 0) {
        ins = model_next(&model_state->state) % 5U;
    }
    u64 offset = 0;
    if (model_state->ascending) {
        model_state->cursor += model_next(&model_state->state) % 4U;
        offset = model_state->length;
        if (model_state->cursor < model_state->length) {
            offset = model_state->cursor;
        }
        if (del > model_state->length - offset) {
            del = model_state->length - offset;
        }
        model_state->cursor = offset + ins;
    } else {
        offset = model_next(&model_state->state) % (model_state->length + 1U);
        if (del > model_state->length - offset) {
            del = model_state->length - offset;
        }
    }
    model_apply(model_state->model, &model_state->length, offset, del, ins);
    TEST_ASSERT(change_set_record_open(changes, offset, del, ins) == STATUS_OK);
}

/**
 * fuzz ascending and arbitrary open-edit sequences against the reference model.
 */
static void test_record_ascending(void) {
    u64 state = 0x1234ABCDULL;
    for (u32 round = 0; round < 40; round += 1) {
        u32 model[MODEL_LEN * 2 + MODEL_EDITS * 8];
        for (u64 index = 0; index < MODEL_LEN; index += 1) {
            model[index] = u32_from_u64(index);
        }
        ChangeSet* changes = nullptr;
        TEST_ASSERT(change_set_create(test_allocator(), &changes) == STATUS_OK);
        ModelState model_state = {
            .state = state,
            .model = model,
            .length = MODEL_LEN,
            .cursor = 0,
            .ascending = round % 4U != 3U,
        };
        for (u32 edit = 0; edit < MODEL_EDITS; edit += 1) {
            step_model_edit(&model_state, changes);
        }
        state = model_state.state;
        verify_against_model(changes, model, model_state.length);
        change_set_destroy(changes);
    }
}

/**
 * verify composition rejects bad arguments, accepts an empty later set, and drops cancelled text.
 */
static void test_compose_edges(void) {
    ChangeSet* earlier = nullptr;
    ChangeSet* later = nullptr;
    TEST_ASSERT(change_set_create(test_allocator(), &earlier) == STATUS_OK);
    TEST_ASSERT(change_set_create(test_allocator(), &later) == STATUS_OK);
    TEST_ASSERT(change_set_compose(nullptr, later) == STATUS_ERR_INVALID);
    TEST_ASSERT(change_set_compose(earlier, nullptr) == STATUS_ERR_INVALID);
    TEST_ASSERT(change_set_compose(earlier, earlier) == STATUS_ERR_INVALID);
    TEST_ASSERT(change_set_reserve(nullptr, 1) == STATUS_ERR_INVALID);
    TEST_ASSERT(change_set_reserve(earlier, UINT64_MAX) == STATUS_ERR_OVERFLOW);

    TEST_ASSERT(change_set_record_open(earlier, 4, 0, 2) == STATUS_OK);
    TEST_ASSERT(change_set_compose(earlier, later) == STATUS_OK);
    assert_change_eq(change_set_items(earlier)[0], 4, 0, 2);

    TEST_ASSERT(change_set_record_open(later, 1, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(later, 5, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_compose(earlier, later) == STATUS_OK);
    TEST_ASSERT(change_set_count(earlier) == 1);
    assert_change_eq(change_set_items(earlier)[0], 1, 0, 1);

    change_set_destroy(later);
    change_set_destroy(earlier);
}

/**
 * verify a batch with adjacent edits and an edit inside a codepoint, then an empty batch.
 */
static void test_batch_edges(void) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    BufferApplySpec fill = { .text = SLICE_LIT(
                                 "ab\xE2\x82\xAC"
                                 "cd"
                             ) };
    TEST_ASSERT(buffer_apply_edit(buffer, fill, nullptr) == STATUS_OK);
    TEST_ASSERT(buffer_begin_edit(buffer, slice_empty()) == STATUS_OK);

    u64 revision = buffer_edit_rev(buffer);
    BufferBatchResult empty = buffer_edit_batch(buffer, (BufferBatch){ 0 });
    TEST_ASSERT(empty.status == STATUS_OK && empty.applied == 0);
    TEST_ASSERT(buffer_edit_rev(buffer) == revision);

    BufferReplaceSpec edits[] = {
        { .offset = 0, .delete_length = 1, .text = SLICE_LIT("A") },
        { .offset = 1, .delete_length = 1, .text = SLICE_LIT("B") },
        { .offset = 3, .delete_length = 1, .text = SLICE_LIT("!") },
    };
    BufferBatch batch = { .edits = edits, .count = 3 };
    BufferBatchResult result = buffer_edit_batch(buffer, batch);
    TEST_ASSERT(result.status == STATUS_OK && result.applied == 3);
    TEST_ASSERT(edits[2].offset == 2 && edits[2].delete_length == 3);
    u8 text[5] = { 0 };
    TEST_ASSERT(buffer_total_bytes(buffer) == sizeof(text));
    TEST_ASSERT(buffer_read(buffer, 0, sizeof(text), text) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(text, sizeof(text)), SLICE_LIT("AB!cd")));
    TEST_ASSERT(buffer_edit_rev(buffer) == revision + 3U);
    const ChangeSet* open = buffer_open_changes(buffer);
    TEST_ASSERT(change_set_count(open) == 1);
    assert_change_eq(change_set_items(open)[0], 0, 5, 3);
    TEST_ASSERT(buffer_commit_edit(buffer, slice_empty(), nullptr) == STATUS_OK);
    buffer_destroy(buffer);
}

constexpr u64 RUN_CURSORS = 3;
constexpr u64 RUN_TEXT_CAP = 512;

typedef struct {
    u8 bytes[RUN_TEXT_CAP];
    u64 length;
} Snapshot;

/**
 * copy the text of a small buffer.
 *
 * @param buffer source buffer
 * @return the whole text and its length
 */
static Snapshot snapshot(const Buffer* buffer) {
    Snapshot text = { .length = buffer_total_bytes(buffer) };
    TEST_ASSERT(text.length <= RUN_TEXT_CAP);
    TEST_ASSERT(buffer_read(buffer, 0, text.length, text.bytes) == STATUS_OK);
    return text;
}

/**
 * assert that a buffer holds the snapshot text.
 *
 * @param buffer buffer under test
 * @param expected text taken earlier
 */
static void assert_snapshot(const Buffer* buffer, const Snapshot* expected) {
    Snapshot actual = snapshot(buffer);
    TEST_ASSERT(actual.length == expected->length);
    TEST_ASSERT(memcmp(actual.bytes, expected->bytes, actual.length) == 0);
}

/**
 * type letters in one group at the end of each of the first lines, through batches, so that the
 * runs are recopied several times.
 *
 * @param buffer buffer whose first lines all have the same length
 * @param letters text to type one byte at a time
 * @return identifier of the committed group
 */
static UndoId type_group(Buffer* buffer, ByteSlice letters) {
    TEST_ASSERT(buffer_begin_edit(buffer, slice_empty()) == STATUS_OK);
    for (u64 key = 0; key < letters.len; key += 1U) {
        BufferReplaceSpec edits[RUN_CURSORS];
        u64 width = (buffer_total_bytes(buffer) / RUN_CURSORS) - 1U;
        for (u64 index = 0; index < RUN_CURSORS; index += 1U) {
            edits[index] = (BufferReplaceSpec){
                .offset = (index * (width + 1U)) + width,
                .text = slice_sub(letters, key, key + 1U),
            };
        }
        BufferBatch batch = { .edits = edits, .count = RUN_CURSORS };
        TEST_ASSERT(buffer_edit_batch(buffer, batch).status == STATUS_OK);
    }
    UndoId group = { 0 };
    TEST_ASSERT(buffer_commit_edit(buffer, slice_empty(), &group) == STATUS_OK);
    buffer_verify_invariants(buffer);
    return group;
}

/**
 * verify that typing after an undo leaves the older branch's recopied runs intact.
 */
static void test_runs_across_branches(void) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    BufferApplySpec fill = { .text = SLICE_LIT("a\nb\nc\n") };
    TEST_ASSERT(buffer_apply_edit(buffer, fill, nullptr) == STATUS_OK);

    UndoId first = type_group(buffer, SLICE_LIT("abcdefghijk"));
    Snapshot first_text = snapshot(buffer);
    UndoId older = type_group(buffer, SLICE_LIT("lmnopqrstuvwxyz0123456789"));
    Snapshot older_text = snapshot(buffer);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    assert_snapshot(buffer, &first_text);
    UndoId newer = type_group(buffer, SLICE_LIT("ZYXWVUTSRQPONMLKJ"));
    Snapshot newer_text = snapshot(buffer);

    TEST_ASSERT(buffer_checkout_undo(buffer, older, steps) == STATUS_OK);
    assert_snapshot(buffer, &older_text);
    TEST_ASSERT(buffer_checkout_undo(buffer, first, steps) == STATUS_OK);
    assert_snapshot(buffer, &first_text);
    TEST_ASSERT(buffer_checkout_undo(buffer, newer, steps) == STATUS_OK);
    assert_snapshot(buffer, &newer_text);

    byte_buffer_destroy(steps);
    buffer_destroy(buffer);
}

/**
 * run all change set unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "record_open_composition", test_record_open_composition },
        { "invert_and_mapping", test_invert_and_mapping },
        { "record_open_ascending_fast_path", test_record_ascending },
        { "compose_edges", test_compose_edges },
        { "batch_edges", test_batch_edges },
        { "runs_across_branches", test_runs_across_branches },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
