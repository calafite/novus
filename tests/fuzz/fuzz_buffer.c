/*
 * author: Walter Linhares
 * created: 2026-09-14
 * modified: 2026-12-28
 */
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "buffer_test_internal.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t FUZZ_SEEDS = 4;
constexpr uint32_t FUZZ_OPS_PER_SEED = 1500;
constexpr uint32_t MARKER_COUNT = 8;

typedef struct {
    UndoId id;
    ByteBuffer* text;
    bool alive;
} RefSnapshot;

static uint64_t splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t rng_range(uint64_t* rng, uint64_t bound) {
    if (bound == 0) {
        return 0;
    }
    return splitmix64(rng) % bound;
}

static void ref_apply_edit(ByteBuffer* ref, uint64_t pos, uint64_t del_len, ByteSlice ins) {
    uint64_t old_len = byte_buffer_length(ref);
    uint64_t tail_len = old_len - (pos + del_len);
    uint64_t new_len = old_len - del_len + ins.len;
    if (ins.len <= del_len) {
        u8* data = byte_buffer_mutable_data(ref);
        if (ins.len > 0) {
            core_memcpy(data + pos, ins.ptr, ins.len);
        }
        if (tail_len > 0) {
            core_memmove(data + pos + ins.len, data + pos + del_len, tail_len);
        }
        if (new_len != old_len) {
            TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
        }
        return;
    }
    TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
    u8* data = byte_buffer_mutable_data(ref);
    if (tail_len > 0) {
        core_memmove(data + pos + ins.len, data + pos + del_len, tail_len);
    }
    if (ins.len > 0) {
        core_memcpy(data + pos, ins.ptr, ins.len);
    }
}

static uint64_t flat_map_single_edit(
    uint64_t p,
    uint64_t pos,
    uint64_t del_len,
    uint64_t ins_len,
    PosAssoc assoc
) {
    if (p < pos) {
        return p;
    }
    if (del_len == 0 && p == pos) {
        return assoc == ASSOC_BEFORE ? pos : pos + ins_len;
    }
    if (p >= pos + del_len) {
        return (p - del_len) + ins_len;
    }
    if (p == pos) {
        return pos;
    }
    return assoc == ASSOC_BEFORE ? pos : pos + ins_len;
}

static uint64_t flat_map_changes_forward(const ChangeSet* cs, uint64_t p, PosAssoc assoc) {
    uint64_t count = change_set_count(cs);
    const Change* items = change_set_items(cs);
    uint64_t cur = p;
    uint64_t acc_del = 0;
    uint64_t acc_ins = 0;
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t c_pos = (items[i].pos - acc_del) + acc_ins;
        cur = flat_map_single_edit(cur, c_pos, items[i].deleted_len, items[i].inserted_len, assoc);
        acc_del += items[i].deleted_len;
        acc_ins += items[i].inserted_len;
    }
    return cur;
}

static uint64_t flat_map_changes_inverse(const ChangeSet* cs, uint64_t p, PosAssoc assoc) {
    ChangeSet* inv = nullptr;
    TEST_ASSERT(change_set_invert(allocator_heap(), cs, &inv) == STATUS_OK);
    uint64_t direct = change_map_pos(inv, p, assoc);
    change_set_destroy(inv);
    return direct;
}

static void generate_payload(uint64_t* rng, ByteBuffer* out, bool large) {
    static const uint8_t* const SAMPLES[] = {
        (const uint8_t*)"a",
        (const uint8_t*)"hello\nworld",
        (const uint8_t*)"\xE2\x82\xAC",
        (const uint8_t*)"\xF0\x9F\x98\x80",
        (const uint8_t*)"\n\n",
        (const uint8_t*)"\x80\xFF\xE2\x82",
    };
    byte_buffer_clear(out);
    uint64_t target_len = large ? (65536ULL + rng_range(rng, 10000ULL)) : rng_range(rng, 32ULL);
    while (byte_buffer_length(out) < target_len) {
        uint64_t pick = rng_range(rng, 6ULL);
        const uint8_t* s = SAMPLES[pick];
        uint64_t slen = 0;
        while (s[slen] != 0) {
            slen += 1;
        }
        TEST_ASSERT(byte_buffer_append(out, slice_from_parts(s, slen)) == STATUS_OK);
    }
}

static void verify_buffer_and_lines(uint64_t* rng, const Buffer* buf, ByteSlice ref) {
    buffer_verify_invariants(buf);
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(total == ref.len);

    ByteBuffer* read_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &read_buf) == STATUS_OK);
    TextSource src = buffer_text_source(buf);
    uint64_t walk = 0;
    while (walk < total) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(src, byte_offset(walk), &chunk_start);
        TEST_ASSERT(chunk.len > 0);
        TEST_ASSERT(chunk_start.raw <= walk);
        TEST_ASSERT(chunk_start.raw + chunk.len > walk);
        uint64_t rel = walk - chunk_start.raw;
        TEST_ASSERT(
            byte_buffer_append(read_buf, slice_from_parts(chunk.ptr + rel, chunk.len - rel))
            == STATUS_OK
        );
        walk = chunk_start.raw + chunk.len;
    }
    TEST_ASSERT(byte_buffer_length(read_buf) == ref.len);
    TEST_ASSERT(slice_eq(byte_buffer_slice(read_buf), ref));
    byte_buffer_destroy(read_buf);

    uint64_t ref_lines = 1;
    for (uint64_t i = 0; i < ref.len; i += 1) {
        if (ref.ptr[i] == '\n') {
            ref_lines += 1;
        }
    }
    TEST_ASSERT(buffer_line_count(buf) == ref_lines);

    for (uint32_t q = 0; q < 4; q += 1) {
        uint64_t l_idx = rng_range(rng, ref_lines);
        uint64_t expected_start = 0;
        uint64_t cur_line = 0;
        uint64_t i = 0;
        while (i < ref.len && cur_line < l_idx) {
            if (ref.ptr[i] == '\n') {
                cur_line += 1;
                expected_start = i + 1ULL;
            }
            i += 1;
        }
        uint64_t expected_end = expected_start;
        while (expected_end < ref.len && ref.ptr[expected_end] != '\n') {
            expected_end += 1;
        }
        uint64_t got_start = 0;
        uint64_t got_end = 0;
        TEST_ASSERT(buffer_line_start(buf, l_idx, &got_start) == STATUS_OK);
        TEST_ASSERT(got_start == expected_start);
        TEST_ASSERT(buffer_line_range(buf, l_idx, &got_start, &got_end) == STATUS_OK);
        TEST_ASSERT(got_start == expected_start && got_end == expected_end);
    }

    for (uint32_t q = 0; q < 4; q += 1) {
        uint64_t byte_off = rng_range(rng, ref.len + 1ULL);
        uint64_t expected_line = 0;
        uint64_t expected_start = 0;
        for (uint64_t i = 0; i < byte_off; i += 1) {
            if (ref.ptr[i] == '\n') {
                expected_line += 1;
                expected_start = i + 1ULL;
            }
        }
        uint64_t got_line = 0;
        uint64_t got_start = 0;
        TEST_ASSERT(buffer_line_at(buf, byte_off, &got_line, &got_start) == STATUS_OK);
        TEST_ASSERT(got_line == expected_line && got_start == expected_start);
    }
}

static void sync_snapshots_alive(const Buffer* buf, ByteBuffer* snaps_buf) {
    uint64_t count = byte_buffer_length(snaps_buf) / (uint64_t)sizeof(RefSnapshot);
    RefSnapshot* snaps = (RefSnapshot*)byte_buffer_mutable_data(snaps_buf);
    for (uint64_t i = 0; i < count; i += 1) {
        if (snaps[i].alive && !undo_tree_is_live(buffer_undo_tree(buf), snaps[i].id)) {
            snaps[i].alive = false;
            byte_buffer_destroy(snaps[i].text);
            snaps[i].text = nullptr;
        }
    }
}

static const RefSnapshot* find_snapshot(const ByteBuffer* snaps_buf, UndoId id) {
    uint64_t count = byte_buffer_length(snaps_buf) / (uint64_t)sizeof(RefSnapshot);
    const RefSnapshot* snaps = (const RefSnapshot*)byte_buffer_data(snaps_buf);
    for (uint64_t i = 0; i < count; i += 1) {
        if (snaps[i].alive && undo_id_eq(snaps[i].id, id)) {
            return &snaps[i];
        }
    }
    TEST_ASSERT(false);
    return nullptr;
}

static void add_snapshot(ByteBuffer* snaps_buf, UndoId id, const ByteBuffer* text) {
    uint64_t count = byte_buffer_length(snaps_buf) / (uint64_t)sizeof(RefSnapshot);
    RefSnapshot* snaps = (RefSnapshot*)byte_buffer_mutable_data(snaps_buf);
    for (uint64_t i = 0; i < count; i += 1) {
        if (!snaps[i].alive) {
            snaps[i].id = id;
            snaps[i].alive = true;
            snaps[i].text = nullptr;
            TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &snaps[i].text) == STATUS_OK);
            TEST_ASSERT(byte_buffer_append(snaps[i].text, byte_buffer_slice(text)) == STATUS_OK);
            return;
        }
    }
    RefSnapshot snap = { .id = id, .alive = true };
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &snap.text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(snap.text, byte_buffer_slice(text)) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(
            snaps_buf, slice_from_parts((const u8*)&snap, (uint64_t)sizeof(RefSnapshot))
        )
        == STATUS_OK
    );
}

static void verify_steps_mapping(
    uint64_t* rng,
    const Buffer* buf,
    const ByteBuffer* steps_buf,
    uint64_t start_len
) {
    const UndoStep* steps = (const UndoStep*)byte_buffer_data(steps_buf);
    uint64_t step_count = byte_buffer_length(steps_buf) / (uint64_t)sizeof(UndoStep);
    for (uint32_t m = 0; m < MARKER_COUNT; m += 1) {
        uint64_t p0 = rng_range(rng, start_len + 1ULL);
        PosAssoc assoc = (m % 2U == 0U) ? ASSOC_BEFORE : ASSOC_AFTER;
        UndoStepSlice step_slice = { .items = steps, .count = step_count };
        uint64_t via_undo = undo_steps_map_pos(buffer_undo_tree(buf), step_slice, p0, assoc);
        uint64_t manual = p0;
        for (uint64_t s = 0; s < step_count; s += 1) {
            const UndoNode* un = undo_tree_get_const(buffer_undo_tree(buf), steps[s].node_id);
            if (steps[s].is_inverse) {
                manual = flat_map_changes_inverse(undo_node_changes(un), manual, assoc);
            } else {
                manual = flat_map_changes_forward(undo_node_changes(un), manual, assoc);
            }
        }
        TEST_ASSERT(via_undo == manual);
    }
}

static void run_seed(uint64_t seed) {
    uint64_t rng = seed;
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);

    ByteBuffer* ref_text = nullptr;
    ByteBuffer* payload = nullptr;
    ByteBuffer* snaps = nullptr;
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &ref_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &payload) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &snaps) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    add_snapshot(snaps, undo_tree_current(buffer_undo_tree(buf)), ref_text);

    uint64_t markers_before[MARKER_COUNT] = { 0 };
    uint64_t markers_after[MARKER_COUNT] = { 0 };

    for (uint32_t op = 0; op < FUZZ_OPS_PER_SEED; op += 1) {
        uint64_t action = rng_range(&rng, 100ULL);
        if (action < 55ULL) {
            uint64_t sub_edits = 1ULL + rng_range(&rng, 5ULL);
            uint64_t pre_len = byte_buffer_length(ref_text);
            uint64_t pre_before[MARKER_COUNT] = { 0 };
            uint64_t pre_after[MARKER_COUNT] = { 0 };
            for (uint32_t m = 0; m < MARKER_COUNT; m += 1) {
                uint64_t p = rng_range(&rng, pre_len + 1ULL);
                pre_before[m] = p;
                pre_after[m] = p;
                markers_before[m] = p;
                markers_after[m] = p;
            }
            TEST_ASSERT(buffer_begin_edit(buf, slice_empty()) == STATUS_OK);
            for (uint64_t e = 0; e < sub_edits; e += 1) {
                uint64_t ref_len = byte_buffer_length(ref_text);
                uint64_t pos = rng_range(&rng, ref_len + 1ULL);
                uint64_t max_del = ref_len - pos;
                uint64_t del_len = rng_range(&rng, 10ULL) == 0
                                       ? max_del
                                       : rng_range(&rng, min_u64(max_del, 24ULL) + 1ULL);
                bool large = rng_range(&rng, 60ULL) == 0;
                generate_payload(&rng, payload, large);
                ByteSlice ins = byte_buffer_slice(payload);

                BufferReplaceResult replaced = buffer_edit_replace(
                    buf, (BufferReplaceSpec){ .offset = pos, .delete_length = del_len, .text = ins }
                );
                TEST_ASSERT(replaced.status == STATUS_OK);
                uint64_t actual_pos = replaced.actual_offset;
                uint64_t actual_del = replaced.actual_delete;
                ref_apply_edit(ref_text, actual_pos, actual_del, ins);
                for (uint32_t m = 0; m < MARKER_COUNT; m += 1) {
                    markers_before[m] = flat_map_single_edit(
                        markers_before[m], actual_pos, actual_del, ins.len, ASSOC_BEFORE
                    );
                    markers_after[m] = flat_map_single_edit(
                        markers_after[m], actual_pos, actual_del, ins.len, ASSOC_AFTER
                    );
                }
            }
            for (uint32_t m = 0; m < MARKER_COUNT; m += 1) {
                uint64_t cs_b =
                    change_map_pos(buffer_open_changes(buf), pre_before[m], ASSOC_BEFORE);
                uint64_t cs_a = change_map_pos(buffer_open_changes(buf), pre_after[m], ASSOC_AFTER);
                if (sub_edits == 1ULL) {
                    TEST_ASSERT(cs_b == markers_before[m]);
                    TEST_ASSERT(cs_a == markers_after[m]);
                }
                TEST_ASSERT(
                    cs_b
                    == flat_map_changes_forward(
                        buffer_open_changes(buf), pre_before[m], ASSOC_BEFORE
                    )
                );
                TEST_ASSERT(
                    cs_a
                    == flat_map_changes_forward(buffer_open_changes(buf), pre_after[m], ASSOC_AFTER)
                );
            }
            UndoId committed = UNDO_NULL;
            TEST_ASSERT(buffer_commit_edit(buf, slice_empty(), &committed) == STATUS_OK);
            add_snapshot(snaps, undo_tree_current(buffer_undo_tree(buf)), ref_text);
            sync_snapshots_alive(buf, snaps);
        } else if (action < 72ULL) {
            uint64_t start_len = byte_buffer_length(ref_text);
            ExecStatus st = buffer_undo(buf, steps);
            if (st == STATUS_OK) {
                verify_steps_mapping(&rng, buf, steps, start_len);
                const RefSnapshot* snap =
                    find_snapshot(snaps, undo_tree_current(buffer_undo_tree(buf)));
                byte_buffer_clear(ref_text);
                TEST_ASSERT(
                    byte_buffer_append(ref_text, byte_buffer_slice(snap->text)) == STATUS_OK
                );
            } else {
                TEST_ASSERT(st == STATUS_ERR_NOT_FOUND);
            }
        } else if (action < 84ULL) {
            uint32_t cc = undo_tree_child_count(
                buffer_undo_tree(buf), undo_tree_current(buffer_undo_tree(buf))
            );
            if (cc > 1U) {
                uint32_t branch = u32_from_u64(rng_range(&rng, (uint64_t)cc));
                TEST_ASSERT(buffer_select_branch(buf, branch) == STATUS_OK);
            }
            uint64_t start_len = byte_buffer_length(ref_text);
            ExecStatus st = buffer_redo(buf, steps);
            if (st == STATUS_OK) {
                verify_steps_mapping(&rng, buf, steps, start_len);
                const RefSnapshot* snap =
                    find_snapshot(snaps, undo_tree_current(buffer_undo_tree(buf)));
                byte_buffer_clear(ref_text);
                TEST_ASSERT(
                    byte_buffer_append(ref_text, byte_buffer_slice(snap->text)) == STATUS_OK
                );
            } else {
                TEST_ASSERT(st == STATUS_ERR_NOT_FOUND);
            }
        } else if (action < 92ULL) {
            uint64_t count = byte_buffer_length(snaps) / (uint64_t)sizeof(RefSnapshot);
            const RefSnapshot* snap_arr = (const RefSnapshot*)byte_buffer_data(snaps);
            uint64_t pick = rng_range(&rng, count);
            for (uint64_t off = 0; off < count; off += 1) {
                uint64_t idx = (pick + off) % count;
                if (snap_arr[idx].alive) {
                    uint64_t start_len = byte_buffer_length(ref_text);
                    TEST_ASSERT(buffer_checkout_undo(buf, snap_arr[idx].id, steps) == STATUS_OK);
                    verify_steps_mapping(&rng, buf, steps, start_len);
                    byte_buffer_clear(ref_text);
                    TEST_ASSERT(
                        byte_buffer_append(ref_text, byte_buffer_slice(snap_arr[idx].text))
                        == STATUS_OK
                    );
                    break;
                }
            }
        } else {
            uint32_t limit = u32_from_u64(5U + rng_range(&rng, 40ULL));
            TEST_ASSERT(buffer_cap_undo(buf, limit) == STATUS_OK);
            sync_snapshots_alive(buf, snaps);
            if (rng_range(&rng, 2ULL) == 0) {
                TEST_ASSERT(buffer_compact_pieces(buf) == STATUS_OK);
            }
        }
        verify_buffer_and_lines(&rng, buf, byte_buffer_slice(ref_text));
    }

    uint64_t count = byte_buffer_length(snaps) / (uint64_t)sizeof(RefSnapshot);
    RefSnapshot* snap_arr = (RefSnapshot*)byte_buffer_mutable_data(snaps);
    for (uint64_t i = 0; i < count; i += 1) {
        if (snap_arr[i].alive) {
            byte_buffer_destroy(snap_arr[i].text);
            snap_arr[i].text = nullptr;
        }
    }
    byte_buffer_destroy(steps);
    byte_buffer_destroy(snaps);
    byte_buffer_destroy(payload);
    byte_buffer_destroy(ref_text);
    buffer_destroy(buf);
}

static void test_fuzz_buffer_seeds(void) {
    for (uint32_t i = 0; i < FUZZ_SEEDS; i += 1) {
        run_seed(0xC0FFEE1234567890ULL + (uint64_t)i * 7919ULL);
    }
}

int main(void) {
    const TestCase cases[] = {
        { "fuzz_buffer_seeds", test_fuzz_buffer_seeds },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
