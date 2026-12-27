/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-27
 */
#include "buffer/change.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <stdint.h>

static void assert_change_eq(Change got, uint64_t pos, uint64_t del_len, uint64_t ins_len) {
    TEST_ASSERT(got.pos == pos);
    TEST_ASSERT(got.deleted_len == del_len);
    TEST_ASSERT(got.inserted_len == ins_len);
}

static void test_record_open_composition(void) {
    ChangeSet* cs = nullptr;
    TEST_ASSERT(change_set_create(allocator_heap(), &cs) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 0);
    TEST_ASSERT(change_map_pos(cs, 42, ASSOC_BEFORE) == 42);
    TEST_ASSERT(change_map_pos(cs, 42, ASSOC_AFTER) == 42);

    TEST_ASSERT(change_set_record_open(cs, 5, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 6, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 7, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 1);
    assert_change_eq(change_set_items(cs)[0], 5, 0, 3);

    TEST_ASSERT(change_set_record_open(cs, 6, 0, 2) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 1);
    assert_change_eq(change_set_items(cs)[0], 5, 0, 5);

    TEST_ASSERT(change_set_record_open(cs, 7, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 1);
    assert_change_eq(change_set_items(cs)[0], 5, 0, 3);

    TEST_ASSERT(change_set_record_open(cs, 5, 3, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 0);

    change_set_clear(cs);
    TEST_ASSERT(change_set_record_open(cs, 5, 3, 2) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 4, 4, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 1);
    assert_change_eq(change_set_items(cs)[0], 4, 5, 0);

    change_set_clear(cs);
    TEST_ASSERT(change_set_record_open(cs, 2, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 5, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 2);
    assert_change_eq(change_set_items(cs)[0], 2, 0, 1);
    assert_change_eq(change_set_items(cs)[1], 4, 0, 1);

    TEST_ASSERT(change_set_record_open(cs, 3, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 1);
    assert_change_eq(change_set_items(cs)[0], 2, 2, 2);

    change_set_clear(cs);
    TEST_ASSERT(change_set_record_open(cs, 20, 2, 5) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 2, 1, 0) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 9, 0, 3) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 3);
    assert_change_eq(change_set_items(cs)[0], 2, 1, 0);
    assert_change_eq(change_set_items(cs)[1], 10, 0, 3);
    assert_change_eq(change_set_items(cs)[2], 20, 2, 5);

    ChangeSet* cloned = nullptr;
    TEST_ASSERT(change_set_clone(allocator_heap(), cs, &cloned) == STATUS_OK);
    TEST_ASSERT(change_set_count(cloned) == 3);
    assert_change_eq(change_set_items(cloned)[0], 2, 1, 0);
    assert_change_eq(change_set_items(cloned)[1], 10, 0, 3);
    assert_change_eq(change_set_items(cloned)[2], 20, 2, 5);

    change_set_destroy(cloned);
    change_set_destroy(cs);
}

static void test_invert_and_mapping(void) {
    ChangeSet* cs = nullptr;
    TEST_ASSERT(change_set_create(allocator_heap(), &cs) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 3, 0, 4) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 14, 5, 2) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(cs, 20, 3, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(cs) == 3);
    assert_change_eq(change_set_items(cs)[0], 3, 0, 4);
    assert_change_eq(change_set_items(cs)[1], 10, 5, 2);
    assert_change_eq(change_set_items(cs)[2], 19, 3, 0);

    TEST_ASSERT(change_map_pos(cs, 0, ASSOC_BEFORE) == 0);
    TEST_ASSERT(change_map_pos(cs, 2, ASSOC_AFTER) == 2);
    TEST_ASSERT(change_map_pos(cs, 3, ASSOC_BEFORE) == 3);
    TEST_ASSERT(change_map_pos(cs, 3, ASSOC_AFTER) == 7);
    TEST_ASSERT(change_map_pos(cs, 4, ASSOC_BEFORE) == 8);
    TEST_ASSERT(change_map_pos(cs, 10, ASSOC_AFTER) == 14);
    TEST_ASSERT(change_map_pos(cs, 12, ASSOC_BEFORE) == 14);
    TEST_ASSERT(change_map_pos(cs, 12, ASSOC_AFTER) == 16);
    TEST_ASSERT(change_map_pos(cs, 15, ASSOC_BEFORE) == 16);
    TEST_ASSERT(change_map_pos(cs, 19, ASSOC_AFTER) == 20);
    TEST_ASSERT(change_map_pos(cs, 20, ASSOC_BEFORE) == 20);
    TEST_ASSERT(change_map_pos(cs, 20, ASSOC_AFTER) == 20);
    TEST_ASSERT(change_map_pos(cs, 22, ASSOC_BEFORE) == 20);
    TEST_ASSERT(change_map_pos(cs, 25, ASSOC_AFTER) == 23);

    uint64_t positions_before[] = { 0, 2, 3, 4, 10, 12, 15, 19, 20, 22, 25 };
    uint64_t expected_before[] = { 0, 2, 3, 8, 14, 14, 16, 20, 20, 20, 23 };
    uint64_t n_pos = (uint64_t)(sizeof(positions_before) / sizeof(positions_before[0]));
    change_map_positions(cs, positions_before, n_pos, ASSOC_BEFORE);
    for (uint64_t i = 0; i < n_pos; i += 1) {
        TEST_ASSERT(positions_before[i] == expected_before[i]);
    }

    uint64_t positions_after[] = { 0, 2, 3, 4, 10, 12, 15, 19, 20, 22, 25 };
    uint64_t expected_after[] = { 0, 2, 7, 8, 14, 16, 16, 20, 20, 20, 23 };
    change_map_positions(cs, positions_after, n_pos, ASSOC_AFTER);
    for (uint64_t i = 0; i < n_pos; i += 1) {
        TEST_ASSERT(positions_after[i] == expected_after[i]);
    }

    ChangeSet* inv = nullptr;
    ChangeSet* roundtrip = nullptr;
    TEST_ASSERT(change_set_invert(allocator_heap(), cs, &inv) == STATUS_OK);
    TEST_ASSERT(change_set_count(inv) == 3);
    assert_change_eq(change_set_items(inv)[0], 3, 4, 0);
    assert_change_eq(change_set_items(inv)[1], 14, 2, 5);
    assert_change_eq(change_set_items(inv)[2], 20, 0, 3);

    TEST_ASSERT(change_set_invert(allocator_heap(), inv, &roundtrip) == STATUS_OK);
    TEST_ASSERT(change_set_count(roundtrip) == 3);
    for (uint64_t i = 0; i < 3; i += 1) {
        Change a = change_set_items(cs)[i];
        Change b = change_set_items(roundtrip)[i];
        assert_change_eq(b, a.pos, a.deleted_len, a.inserted_len);
    }

    TEST_ASSERT(change_map_pos(inv, change_map_pos(cs, 0, ASSOC_BEFORE), ASSOC_BEFORE) == 0);
    TEST_ASSERT(change_map_pos(inv, change_map_pos(cs, 2, ASSOC_BEFORE), ASSOC_BEFORE) == 2);
    TEST_ASSERT(change_map_pos(inv, change_map_pos(cs, 17, ASSOC_BEFORE), ASSOC_BEFORE) == 17);
    TEST_ASSERT(change_map_pos(inv, change_map_pos(cs, 25, ASSOC_BEFORE), ASSOC_BEFORE) == 25);

    change_set_destroy(roundtrip);
    change_set_destroy(inv);
    change_set_destroy(cs);
}

constexpr uint32_t MODEL_INSERTED = UINT32_MAX;
constexpr uint64_t MODEL_LEN = 400;
constexpr uint32_t MODEL_EDITS = 120;

static uint64_t model_next(uint64_t* state) {
    *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
    return *state >> 33U;
}

static void model_apply(uint32_t* model, uint64_t* len, uint64_t pos, uint64_t del, uint64_t ins) {
    if (ins > del) {
        for (uint64_t i = *len; i > pos + del; i -= 1) {
            model[i - 1 - del + ins] = model[i - 1];
        }
    } else {
        for (uint64_t i = pos + del; i < *len; i += 1) {
            model[i - del + ins] = model[i];
        }
    }
    for (uint64_t i = 0; i < ins; i += 1) {
        model[pos + i] = MODEL_INSERTED;
    }
    *len = *len - del + ins;
}

static void verify_against_model(const ChangeSet* cs, const uint32_t* model, uint64_t model_len) {
    uint64_t count = change_set_count(cs);
    const Change* items = change_set_items(cs);
    const uint64_t* new_starts = change_set_new_starts(cs);
    TEST_ASSERT(new_starts != nullptr || count == 0);
    uint64_t acc_del = 0;
    uint64_t acc_ins = 0;
    for (uint64_t i = 0; i < count; i += 1) {
        TEST_ASSERT(items[i].deleted_len + items[i].inserted_len > 0);
        TEST_ASSERT(new_starts[i] == items[i].pos - acc_del + acc_ins);
        if (i > 0) {
            TEST_ASSERT(items[i].pos > items[i - 1].pos + items[i - 1].deleted_len);
        }
        acc_del += items[i].deleted_len;
        acc_ins += items[i].inserted_len;
    }
    TEST_ASSERT(MODEL_LEN - acc_del + acc_ins == model_len);

    ChangeCursor fwd_cursor = { 0 };
    change_cursor_init(&fwd_cursor, cs, false);
    for (uint64_t idx = 0; idx < model_len; idx += 1) {
        if (model[idx] == MODEL_INSERTED) {
            continue;
        }
        uint64_t pre = model[idx];
        TEST_ASSERT(change_map_pos(cs, pre, ASSOC_AFTER) == idx);
        TEST_ASSERT(change_cursor_map(&fwd_cursor, pre, ASSOC_AFTER) == idx);
    }

    ChangeCursor inv_cursor = { 0 };
    change_cursor_init(&inv_cursor, cs, true);
    uint64_t expected_pre = 0;
    for (uint64_t idx = 0; idx < model_len; idx += 1) {
        if (model[idx] != MODEL_INSERTED) {
            expected_pre = model[idx];
            TEST_ASSERT(change_map_pos_inverse(cs, idx, ASSOC_AFTER) == expected_pre);
            TEST_ASSERT(change_cursor_map(&inv_cursor, idx, ASSOC_AFTER) == expected_pre);
        } else {
            uint64_t via_cursor = change_cursor_map(&inv_cursor, idx, ASSOC_BEFORE);
            TEST_ASSERT(via_cursor == change_map_pos_inverse(cs, idx, ASSOC_BEFORE));
        }
    }
}

static void test_record_open_ascending_fast_path(void) {
    uint64_t state = 0x1234ABCDULL;
    for (uint32_t round = 0; round < 40; round += 1) {
        uint32_t model[MODEL_LEN * 2 + MODEL_EDITS * 8];
        uint64_t len = MODEL_LEN;
        for (uint64_t i = 0; i < len; i += 1) {
            model[i] = u32_from_u64(i);
        }
        ChangeSet* cs = nullptr;
        TEST_ASSERT(change_set_create(allocator_heap(), &cs) == STATUS_OK);
        uint64_t cursor = 0;
        bool ascending = round % 4U != 3U;
        for (uint32_t e = 0; e < MODEL_EDITS; e += 1) {
            uint64_t del = model_next(&state) % 3U == 0 ? model_next(&state) % 6U : 0;
            uint64_t ins = model_next(&state) % 4U == 0 ? 0 : model_next(&state) % 5U;
            uint64_t pos = 0;
            if (ascending) {
                cursor += model_next(&state) % 4U;
                pos = cursor < len ? cursor : len;
                del = del < len - pos ? del : len - pos;
                cursor = pos + ins;
            } else {
                pos = model_next(&state) % (len + 1U);
                del = del < len - pos ? del : len - pos;
            }
            model_apply(model, &len, pos, del, ins);
            TEST_ASSERT(change_set_record_open(cs, pos, del, ins) == STATUS_OK);
        }
        verify_against_model(cs, model, len);
        change_set_destroy(cs);
    }
}

int main(void) {
    const TestCase cases[] = {
        { "record_open_composition", test_record_open_composition },
        { "invert_and_mapping", test_invert_and_mapping },
        { "record_open_ascending_fast_path", test_record_open_ascending_fast_path },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
