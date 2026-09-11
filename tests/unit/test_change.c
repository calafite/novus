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
    ChangeSet cs = { 0 };
    change_set_init(&cs);
    TEST_ASSERT(change_set_count(&cs) == 0);
    TEST_ASSERT(change_map_pos(&cs, 42, ASSOC_BEFORE) == 42);
    TEST_ASSERT(change_map_pos(&cs, 42, ASSOC_AFTER) == 42);

    TEST_ASSERT(change_set_record_open(&cs, 5, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 6, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 7, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 1);
    assert_change_eq(change_set_items(&cs)[0], 5, 0, 3);

    TEST_ASSERT(change_set_record_open(&cs, 6, 0, 2) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 1);
    assert_change_eq(change_set_items(&cs)[0], 5, 0, 5);

    TEST_ASSERT(change_set_record_open(&cs, 7, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 1);
    assert_change_eq(change_set_items(&cs)[0], 5, 0, 3);

    TEST_ASSERT(change_set_record_open(&cs, 5, 3, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 0);

    change_set_clear(&cs);
    TEST_ASSERT(change_set_record_open(&cs, 5, 3, 2) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 4, 4, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 1);
    assert_change_eq(change_set_items(&cs)[0], 4, 5, 0);

    change_set_clear(&cs);
    TEST_ASSERT(change_set_record_open(&cs, 2, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 5, 0, 1) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 2);
    assert_change_eq(change_set_items(&cs)[0], 2, 0, 1);
    assert_change_eq(change_set_items(&cs)[1], 4, 0, 1);

    TEST_ASSERT(change_set_record_open(&cs, 3, 2, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 1);
    assert_change_eq(change_set_items(&cs)[0], 2, 2, 2);

    change_set_clear(&cs);
    TEST_ASSERT(change_set_record_open(&cs, 20, 2, 5) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 2, 1, 0) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 9, 0, 3) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 3);
    assert_change_eq(change_set_items(&cs)[0], 2, 1, 0);
    assert_change_eq(change_set_items(&cs)[1], 10, 0, 3);
    assert_change_eq(change_set_items(&cs)[2], 20, 2, 5);

    ChangeSet cloned = { 0 };
    change_set_init(&cloned);
    TEST_ASSERT(change_set_clone(&cs, &cloned) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cloned) == 3);
    assert_change_eq(change_set_items(&cloned)[0], 2, 1, 0);
    assert_change_eq(change_set_items(&cloned)[1], 10, 0, 3);
    assert_change_eq(change_set_items(&cloned)[2], 20, 2, 5);

    change_set_destroy(&cloned);
    change_set_destroy(&cs);
}

static void test_invert_and_mapping(void) {
    ChangeSet cs = { 0 };
    change_set_init(&cs);
    TEST_ASSERT(change_set_record_open(&cs, 3, 0, 4) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 14, 5, 2) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(&cs, 20, 3, 0) == STATUS_OK);
    TEST_ASSERT(change_set_count(&cs) == 3);
    assert_change_eq(change_set_items(&cs)[0], 3, 0, 4);
    assert_change_eq(change_set_items(&cs)[1], 10, 5, 2);
    assert_change_eq(change_set_items(&cs)[2], 19, 3, 0);

    TEST_ASSERT(change_map_pos(&cs, 0, ASSOC_BEFORE) == 0);
    TEST_ASSERT(change_map_pos(&cs, 2, ASSOC_AFTER) == 2);
    TEST_ASSERT(change_map_pos(&cs, 3, ASSOC_BEFORE) == 3);
    TEST_ASSERT(change_map_pos(&cs, 3, ASSOC_AFTER) == 7);
    TEST_ASSERT(change_map_pos(&cs, 4, ASSOC_BEFORE) == 8);
    TEST_ASSERT(change_map_pos(&cs, 10, ASSOC_AFTER) == 14);
    TEST_ASSERT(change_map_pos(&cs, 12, ASSOC_BEFORE) == 14);
    TEST_ASSERT(change_map_pos(&cs, 12, ASSOC_AFTER) == 16);
    TEST_ASSERT(change_map_pos(&cs, 15, ASSOC_BEFORE) == 16);
    TEST_ASSERT(change_map_pos(&cs, 19, ASSOC_AFTER) == 20);
    TEST_ASSERT(change_map_pos(&cs, 20, ASSOC_BEFORE) == 20);
    TEST_ASSERT(change_map_pos(&cs, 20, ASSOC_AFTER) == 20);
    TEST_ASSERT(change_map_pos(&cs, 22, ASSOC_BEFORE) == 20);
    TEST_ASSERT(change_map_pos(&cs, 25, ASSOC_AFTER) == 23);

    uint64_t positions_before[] = { 0, 2, 3, 4, 10, 12, 15, 19, 20, 22, 25 };
    uint64_t expected_before[] = { 0, 2, 3, 8, 14, 14, 16, 20, 20, 20, 23 };
    uint64_t n_pos = (uint64_t)(sizeof(positions_before) / sizeof(positions_before[0]));
    change_map_positions(&cs, positions_before, n_pos, ASSOC_BEFORE);
    for (uint64_t i = 0; i < n_pos; i += 1) {
        TEST_ASSERT(positions_before[i] == expected_before[i]);
    }

    uint64_t positions_after[] = { 0, 2, 3, 4, 10, 12, 15, 19, 20, 22, 25 };
    uint64_t expected_after[] = { 0, 2, 7, 8, 14, 16, 16, 20, 20, 20, 23 };
    change_map_positions(&cs, positions_after, n_pos, ASSOC_AFTER);
    for (uint64_t i = 0; i < n_pos; i += 1) {
        TEST_ASSERT(positions_after[i] == expected_after[i]);
    }

    ChangeSet inv = { 0 };
    ChangeSet roundtrip = { 0 };
    change_set_init(&inv);
    change_set_init(&roundtrip);
    TEST_ASSERT(change_set_invert(&cs, &inv) == STATUS_OK);
    TEST_ASSERT(change_set_count(&inv) == 3);
    assert_change_eq(change_set_items(&inv)[0], 3, 4, 0);
    assert_change_eq(change_set_items(&inv)[1], 14, 2, 5);
    assert_change_eq(change_set_items(&inv)[2], 20, 0, 3);

    TEST_ASSERT(change_set_invert(&inv, &roundtrip) == STATUS_OK);
    TEST_ASSERT(change_set_count(&roundtrip) == 3);
    for (uint64_t i = 0; i < 3; i += 1) {
        Change a = change_set_items(&cs)[i];
        Change b = change_set_items(&roundtrip)[i];
        assert_change_eq(b, a.pos, a.deleted_len, a.inserted_len);
    }

    TEST_ASSERT(change_map_pos(&inv, change_map_pos(&cs, 0, ASSOC_BEFORE), ASSOC_BEFORE) == 0);
    TEST_ASSERT(change_map_pos(&inv, change_map_pos(&cs, 2, ASSOC_BEFORE), ASSOC_BEFORE) == 2);
    TEST_ASSERT(change_map_pos(&inv, change_map_pos(&cs, 17, ASSOC_BEFORE), ASSOC_BEFORE) == 17);
    TEST_ASSERT(change_map_pos(&inv, change_map_pos(&cs, 25, ASSOC_BEFORE), ASSOC_BEFORE) == 25);

    change_set_destroy(&roundtrip);
    change_set_destroy(&inv);
    change_set_destroy(&cs);
}

int main(void) {
    const TestCase cases[] = {
        { "record_open_composition", test_record_open_composition },
        { "invert_and_mapping", test_invert_and_mapping },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
