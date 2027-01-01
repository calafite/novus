/*
 * author: Walter Linhares
 * created: 2026-09-14
 * modified: 2026-12-31
 */
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "change_internal.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "buffer_test_internal.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 FUZZ_SEEDS = 4;
constexpr u32 FUZZ_OPS_PER_SEED = 1500;
constexpr u32 MARKER_COUNT = 8;
constexpr u32 COMPOSE_ROUNDS = 20000;
constexpr u64 COMPOSE_UNIVERSE = 48;
constexpr u32 BATCH_ROUNDS = 600;
constexpr u64 BATCH_MAX = 24;

typedef struct {
    UndoId id;
    ByteBuffer* text;
    bool alive;
} RefSnapshot;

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
 * apply a single replacement edit directly to the flat reference byte buffer.
 *
 * @param ref flat ground-truth byte buffer
 * @param offset starting byte offset of the replacement
 * @param del_len number of bytes to delete from offset
 * @param ins replacement bytes to insert
 */
static void ref_apply_edit(ByteBuffer* ref, u64 offset, u64 del_len, ByteSlice ins) {
    u64 old_len = byte_buffer_length(ref);
    u64 tail_len = old_len - (offset + del_len);
    u64 new_len = old_len - del_len + ins.len;
    if (ins.len <= del_len) {
        u8* data = byte_buffer_mutable_data(ref);
        if (ins.len > 0U) {
            core_memcpy(data + offset, ins.ptr, ins.len);
        }
        if (tail_len > 0U) {
            core_memmove(data + offset + ins.len, data + offset + del_len, tail_len);
        }
        if (new_len != old_len) {
            TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
        }
        return;
    }
    TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
    u8* data = byte_buffer_mutable_data(ref);
    if (tail_len > 0U) {
        core_memmove(data + offset + ins.len, data + offset + del_len, tail_len);
    }
    if (ins.len > 0U) {
        core_memcpy(data + offset, ins.ptr, ins.len);
    }
}

/**
 * map a byte position through a single replacement edit using the requested affinity.
 *
 * @param target byte position prior to the edit
 * @param offset edit start byte offset
 * @param del_len deleted byte count
 * @param ins_len inserted byte count
 * @param assoc tie-breaking affinity at insertion boundaries
 * @return mapped byte position after the edit
 */
static u64 flat_map_single_edit(u64 target, u64 offset, u64 del_len, u64 ins_len, PosAssoc assoc) {
    if (target < offset) {
        return target;
    }
    if (del_len == 0U && target == offset) {
        if (assoc == ASSOC_BEFORE) {
            return offset;
        }
        return offset + ins_len;
    }
    if (target >= offset + del_len) {
        return (target - del_len) + ins_len;
    }
    if (target == offset) {
        return offset;
    }
    if (assoc == ASSOC_BEFORE) {
        return offset;
    }
    return offset + ins_len;
}

/**
 * map a byte position forward through every edit in a change set sequentially.
 *
 * @param changes change set containing ordered edits
 * @param target starting byte position
 * @param assoc tie-breaking affinity
 * @return mapped byte position
 */
static u64 flat_map_changes_forward(const ChangeSet* changes, u64 target, PosAssoc assoc) {
    u64 count = change_set_count(changes);
    const Change* items = change_set_items(changes);
    u64 current = target;
    u64 acc_del = 0U;
    u64 acc_ins = 0U;
    for (u64 index = 0U; index < count; index += 1U) {
        u64 edit_pos = (items[index].pos - acc_del) + acc_ins;
        current = flat_map_single_edit(
            current, edit_pos, items[index].deleted_len, items[index].inserted_len, assoc
        );
        acc_del += items[index].deleted_len;
        acc_ins += items[index].inserted_len;
    }
    return current;
}

/**
 * map a byte position backward by inverting a change set and mapping forward.
 *
 * @param changes change set to invert
 * @param target post-edit byte position
 * @param assoc tie-breaking affinity
 * @return mapped pre-edit byte position
 */
static u64 flat_map_changes_inverse(const ChangeSet* changes, u64 target, PosAssoc assoc) {
    ChangeSet* inverted = nullptr;
    TEST_ASSERT(change_set_invert(test_allocator(), changes, &inverted) == STATUS_OK);
    u64 direct = change_map_pos(inverted, target, assoc);
    change_set_destroy(inverted);
    return direct;
}

/**
 * populate out with random valid and invalid UTF-8 fragments.
 *
 * @param rng non-null generator state
 * @param out destination byte buffer overwritten with generated text
 * @param large true to generate a multi-chunk payload above 64 KiB
 */
static void generate_payload(u64* rng, ByteBuffer* out, bool large) {
    static const u8* const SAMPLES[] = {
        reinterpret_cast(const u8*, "a"),
        reinterpret_cast(const u8*, "hello\nworld"),
        reinterpret_cast(const u8*, "\xE2\x82\xAC"),
        reinterpret_cast(const u8*, "\xF0\x9F\x98\x80"),
        reinterpret_cast(const u8*, "\n\n"),
        reinterpret_cast(const u8*, "\x80\xFF\xE2\x82"),
    };
    byte_buffer_clear(out);
    u64 target_len = rng_range(rng, 32ULL);
    if (large) {
        target_len = 65536ULL + rng_range(rng, 10000ULL);
    }
    while (byte_buffer_length(out) < target_len) {
        u64 pick = rng_range(rng, 6ULL);
        const u8* sample = SAMPLES[pick];
        u64 sample_len = 0U;
        while (sample[sample_len] != 0U) {
            sample_len += 1U;
        }
        TEST_ASSERT(byte_buffer_append(out, slice_from_parts(sample, sample_len)) == STATUS_OK);
    }
}

/**
 * verify that chunk iteration reproduces the exact flat reference byte sequence.
 *
 * @param buffer target buffer under test
 * @param ref ground-truth byte slice
 */
static void verify_chunk_reassembly(const Buffer* buffer, ByteSlice ref) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(total == ref.len);
    ByteBuffer* read_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &read_buf) == STATUS_OK);
    TextSource source = buffer_text_source(buffer);
    u64 walk = 0U;
    while (walk < total) {
        ByteOffset chunk_start = byte_offset(0U);
        ByteSlice chunk = text_source_chunk_at(source, byte_offset(walk), &chunk_start);
        TEST_ASSERT(chunk.len > 0U);
        TEST_ASSERT(chunk_start.raw <= walk);
        TEST_ASSERT(chunk_start.raw + chunk.len > walk);
        u64 rel = walk - chunk_start.raw;
        TEST_ASSERT(
            byte_buffer_append(read_buf, slice_from_parts(chunk.ptr + rel, chunk.len - rel))
            == STATUS_OK
        );
        walk = chunk_start.raw + chunk.len;
    }
    TEST_ASSERT(byte_buffer_length(read_buf) == ref.len);
    TEST_ASSERT(slice_eq(byte_buffer_slice(read_buf), ref));
    byte_buffer_destroy(read_buf);
}

/**
 * verify buffer structural invariants, exact bytes, and sampled line index queries.
 *
 * @param rng non-null generator state
 * @param buffer target buffer under test
 * @param ref ground-truth byte slice
 */
static void verify_buffer_and_lines(u64* rng, const Buffer* buffer, ByteSlice ref) {
    buffer_verify_invariants(buffer);
    verify_chunk_reassembly(buffer, ref);
    u64 ref_lines = 1U;
    for (u64 index = 0U; index < ref.len; index += 1U) {
        if (ref.ptr[index] == '\n') {
            ref_lines += 1U;
        }
    }
    TEST_ASSERT(buffer_line_count(buffer) == ref_lines);

    for (u32 query = 0U; query < 4U; query += 1U) {
        u64 target_line = rng_range(rng, ref_lines);
        u64 expected_start = 0U;
        u64 cur_line = 0U;
        u64 index = 0U;
        while (index < ref.len && cur_line < target_line) {
            if (ref.ptr[index] == '\n') {
                cur_line += 1U;
                expected_start = index + 1ULL;
            }
            index += 1U;
        }
        u64 expected_end = expected_start;
        while (expected_end < ref.len && ref.ptr[expected_end] != '\n') {
            expected_end += 1U;
        }
        u64 got_start = 0U;
        u64 got_end = 0U;
        TEST_ASSERT(buffer_line_start(buffer, target_line, &got_start) == STATUS_OK);
        TEST_ASSERT(got_start == expected_start);
        TEST_ASSERT(buffer_line_range(buffer, target_line, &got_start, &got_end) == STATUS_OK);
        TEST_ASSERT(got_start == expected_start && got_end == expected_end);
    }

    for (u32 query = 0U; query < 4U; query += 1U) {
        u64 byte_off = rng_range(rng, ref.len + 1ULL);
        u64 expected_line = 0U;
        u64 expected_start = 0U;
        for (u64 index = 0U; index < byte_off; index += 1U) {
            if (ref.ptr[index] == '\n') {
                expected_line += 1U;
                expected_start = index + 1ULL;
            }
        }
        u64 got_line = 0U;
        u64 got_start = 0U;
        TEST_ASSERT(buffer_line_at(buffer, byte_off, &got_line, &got_start) == STATUS_OK);
        TEST_ASSERT(got_line == expected_line && got_start == expected_start);
    }
}

/**
 * release any snapshot entries whose undo node is no longer live in buffer.
 *
 * @param buffer target buffer holding the undo tree
 * @param snaps_buf byte buffer storing RefSnapshot records
 */
static void sync_snapshots_alive(const Buffer* buffer, ByteBuffer* snaps_buf) {
    u64 count = byte_buffer_length(snaps_buf) / static_cast(u64, sizeof(RefSnapshot));
    RefSnapshot* snaps = reinterpret_cast(RefSnapshot*, byte_buffer_mutable_data(snaps_buf));
    for (u64 index = 0U; index < count; index += 1U) {
        if (snaps[index].alive && !undo_tree_is_live(buffer_undo_tree(buffer), snaps[index].id)) {
            snaps[index].alive = false;
            byte_buffer_destroy(snaps[index].text);
            snaps[index].text = nullptr;
        }
    }
}

/**
 * locate the live snapshot matching an undo node identifier.
 *
 * @param snaps_buf byte buffer storing RefSnapshot records
 * @param id undo node identifier to look up
 * @return pointer to the matching live snapshot
 */
static const RefSnapshot* find_snapshot(const ByteBuffer* snaps_buf, UndoId id) {
    u64 count = byte_buffer_length(snaps_buf) / static_cast(u64, sizeof(RefSnapshot));
    const RefSnapshot* snaps = reinterpret_cast(const RefSnapshot*, byte_buffer_data(snaps_buf));
    for (u64 index = 0U; index < count; index += 1U) {
        if (snaps[index].alive && undo_id_eq(snaps[index].id, id)) {
            return &snaps[index];
        }
    }
    TEST_ASSERT(false);
    return nullptr;
}

/**
 * record a copy of text associated with undo node id, reusing dead snapshot slots.
 *
 * @param snaps_buf byte buffer storing RefSnapshot records
 * @param id undo node identifier for this snapshot
 * @param text flat reference contents to clone
 */
static void add_snapshot(ByteBuffer* snaps_buf, UndoId id, const ByteBuffer* text) {
    u64 count = byte_buffer_length(snaps_buf) / static_cast(u64, sizeof(RefSnapshot));
    RefSnapshot* snaps = reinterpret_cast(RefSnapshot*, byte_buffer_mutable_data(snaps_buf));
    for (u64 index = 0U; index < count; index += 1U) {
        if (!snaps[index].alive) {
            snaps[index].id = id;
            snaps[index].alive = true;
            snaps[index].text = nullptr;
            TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &snaps[index].text) == STATUS_OK);
            TEST_ASSERT(
                byte_buffer_append(snaps[index].text, byte_buffer_slice(text)) == STATUS_OK
            );
            return;
        }
    }
    RefSnapshot snap = { .id = id, .alive = true };
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &snap.text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(snap.text, byte_buffer_slice(text)) == STATUS_OK);
    ByteSlice raw =
        slice_from_parts(reinterpret_cast(const u8*, &snap), static_cast(u64, sizeof(RefSnapshot)));
    TEST_ASSERT(byte_buffer_append(snaps_buf, raw) == STATUS_OK);
}

/**
 * cross-check undo step position mapping against sequential flat change-set mapping.
 *
 * @param rng non-null generator state
 * @param buffer target buffer holding the undo tree
 * @param steps_buf byte buffer containing UndoStep entries
 * @param start_len document byte length before the undo navigation
 */
static void verify_steps_mapping(
    u64* rng,
    const Buffer* buffer,
    const ByteBuffer* steps_buf,
    u64 start_len
) {
    const UndoStep* steps = reinterpret_cast(const UndoStep*, byte_buffer_data(steps_buf));
    u64 step_count = byte_buffer_length(steps_buf) / static_cast(u64, sizeof(UndoStep));
    for (u32 marker = 0U; marker < MARKER_COUNT; marker += 1U) {
        u64 initial = rng_range(rng, start_len + 1ULL);
        PosAssoc assoc = ASSOC_AFTER;
        if (marker % 2U == 0U) {
            assoc = ASSOC_BEFORE;
        }
        UndoStepSlice step_slice = { .items = steps, .count = step_count };
        u64 via_undo = undo_steps_map_pos(buffer_undo_tree(buffer), step_slice, initial, assoc);
        u64 manual = initial;
        for (u64 index = 0U; index < step_count; index += 1U) {
            const UndoNode* node =
                undo_tree_get_const(buffer_undo_tree(buffer), steps[index].node_id);
            if (steps[index].is_inverse) {
                manual = flat_map_changes_inverse(undo_node_changes(node), manual, assoc);
            } else {
                manual = flat_map_changes_forward(undo_node_changes(node), manual, assoc);
            }
        }
        TEST_ASSERT(via_undo == manual);
    }
}

typedef struct {
    u64* rng;
    Buffer* buffer;
    ByteBuffer* ref_text;
    ByteBuffer* payload;
    ByteBuffer* snaps;
    ByteBuffer* steps;
} FuzzState;

/**
 * execute one randomized multi-sub-edit transaction and verify marker mapping.
 *
 * @param state fuzzing context
 */
static void step_edit(FuzzState* state) {
    u64 sub_edits = 1ULL + rng_range(state->rng, 5ULL);
    u64 pre_len = byte_buffer_length(state->ref_text);
    u64 pre_before[MARKER_COUNT] = { 0 };
    u64 pre_after[MARKER_COUNT] = { 0 };
    u64 markers_before[MARKER_COUNT] = { 0 };
    u64 markers_after[MARKER_COUNT] = { 0 };
    for (u32 marker = 0U; marker < MARKER_COUNT; marker += 1U) {
        u64 target = rng_range(state->rng, pre_len + 1ULL);
        pre_before[marker] = target;
        pre_after[marker] = target;
        markers_before[marker] = target;
        markers_after[marker] = target;
    }
    TEST_ASSERT(buffer_begin_edit(state->buffer, slice_empty()) == STATUS_OK);
    for (u64 edit_index = 0U; edit_index < sub_edits; edit_index += 1U) {
        u64 ref_len = byte_buffer_length(state->ref_text);
        u64 offset = rng_range(state->rng, ref_len + 1ULL);
        u64 max_del = ref_len - offset;
        u64 del_len = max_del;
        if (rng_range(state->rng, 10ULL) != 0U) {
            del_len = rng_range(state->rng, min_u64(max_del, 24ULL) + 1ULL);
        }
        bool large = rng_range(state->rng, 60ULL) == 0U;
        generate_payload(state->rng, state->payload, large);
        ByteSlice ins = byte_buffer_slice(state->payload);
        BufferReplaceResult replaced = buffer_edit_replace(
            state->buffer,
            (BufferReplaceSpec){ .offset = offset, .delete_length = del_len, .text = ins }
        );
        TEST_ASSERT(replaced.status == STATUS_OK);
        ref_apply_edit(state->ref_text, replaced.actual_offset, replaced.actual_delete, ins);
        for (u32 marker = 0U; marker < MARKER_COUNT; marker += 1U) {
            markers_before[marker] = flat_map_single_edit(
                markers_before[marker], replaced.actual_offset, replaced.actual_delete, ins.len,
                ASSOC_BEFORE
            );
            markers_after[marker] = flat_map_single_edit(
                markers_after[marker], replaced.actual_offset, replaced.actual_delete, ins.len,
                ASSOC_AFTER
            );
        }
    }
    for (u32 marker = 0U; marker < MARKER_COUNT; marker += 1U) {
        const ChangeSet* open_changes = buffer_open_changes(state->buffer);
        u64 mapped_b = change_map_pos(open_changes, pre_before[marker], ASSOC_BEFORE);
        u64 mapped_a = change_map_pos(open_changes, pre_after[marker], ASSOC_AFTER);
        if (sub_edits == 1ULL) {
            TEST_ASSERT(mapped_b == markers_before[marker]);
            TEST_ASSERT(mapped_a == markers_after[marker]);
        }
        TEST_ASSERT(
            mapped_b == flat_map_changes_forward(open_changes, pre_before[marker], ASSOC_BEFORE)
        );
        TEST_ASSERT(
            mapped_a == flat_map_changes_forward(open_changes, pre_after[marker], ASSOC_AFTER)
        );
    }
    UndoId committed = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(state->buffer, slice_empty(), &committed) == STATUS_OK);
    add_snapshot(state->snaps, undo_tree_current(buffer_undo_tree(state->buffer)), state->ref_text);
    sync_snapshots_alive(state->buffer, state->snaps);
}

/**
 * execute an undo or redo navigation step and verify the restored snapshot and mapping.
 *
 * @param state fuzzing context
 * @param is_redo true to redo after optional branch selection, false to undo
 */
static void step_history(FuzzState* state, bool is_redo) {
    if (is_redo) {
        u32 children = undo_tree_child_count(
            buffer_undo_tree(state->buffer), undo_tree_current(buffer_undo_tree(state->buffer))
        );
        if (children > 1U) {
            u32 branch = u32_from_u64(rng_range(state->rng, static_cast(u64, children)));
            TEST_ASSERT(buffer_select_branch(state->buffer, branch) == STATUS_OK);
        }
    }
    u64 start_len = byte_buffer_length(state->ref_text);
    ExecStatus status = STATUS_OK;
    if (is_redo) {
        status = buffer_redo(state->buffer, state->steps);
    } else {
        status = buffer_undo(state->buffer, state->steps);
    }
    if (status == STATUS_OK) {
        verify_steps_mapping(state->rng, state->buffer, state->steps, start_len);
        const RefSnapshot* snap =
            find_snapshot(state->snaps, undo_tree_current(buffer_undo_tree(state->buffer)));
        byte_buffer_clear(state->ref_text);
        TEST_ASSERT(
            byte_buffer_append(state->ref_text, byte_buffer_slice(snap->text)) == STATUS_OK
        );
    } else {
        TEST_ASSERT(status == STATUS_ERR_NOT_FOUND);
    }
}

/**
 * check out a randomly chosen live undo snapshot and verify state and mapping.
 *
 * @param state fuzzing context
 */
static void step_checkout(FuzzState* state) {
    u64 count = byte_buffer_length(state->snaps) / static_cast(u64, sizeof(RefSnapshot));
    const RefSnapshot* snap_arr =
        reinterpret_cast(const RefSnapshot*, byte_buffer_data(state->snaps));
    u64 pick = rng_range(state->rng, count);
    for (u64 offset = 0U; offset < count; offset += 1U) {
        u64 index = (pick + offset) % count;
        if (snap_arr[index].alive) {
            u64 start_len = byte_buffer_length(state->ref_text);
            TEST_ASSERT(
                buffer_checkout_undo(state->buffer, snap_arr[index].id, state->steps) == STATUS_OK
            );
            verify_steps_mapping(state->rng, state->buffer, state->steps, start_len);
            byte_buffer_clear(state->ref_text);
            TEST_ASSERT(
                byte_buffer_append(state->ref_text, byte_buffer_slice(snap_arr[index].text))
                == STATUS_OK
            );
            break;
        }
    }
}

/**
 * run a full randomized fuzzing sequence for one deterministic seed.
 *
 * @param seed initial PRNG seed value
 */
static void run_seed(u64 seed) {
    u64 rng = seed;
    FuzzState state = { .rng = &rng };
    TEST_ASSERT(buffer_create_empty(test_allocator(), &state.buffer) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &state.ref_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &state.payload) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &state.snaps) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &state.steps) == STATUS_OK);
    add_snapshot(state.snaps, undo_tree_current(buffer_undo_tree(state.buffer)), state.ref_text);

    for (u32 op = 0U; op < FUZZ_OPS_PER_SEED; op += 1U) {
        u64 action = rng_range(&rng, 100ULL);
        if (action < 55ULL) {
            step_edit(&state);
        } else if (action < 72ULL) {
            step_history(&state, false);
        } else if (action < 84ULL) {
            step_history(&state, true);
        } else if (action < 92ULL) {
            step_checkout(&state);
        } else {
            u32 limit = u32_from_u64(5U + rng_range(&rng, 40ULL));
            TEST_ASSERT(buffer_cap_undo(state.buffer, limit) == STATUS_OK);
            sync_snapshots_alive(state.buffer, state.snaps);
            if (rng_range(&rng, 2ULL) == 0U) {
                TEST_ASSERT(buffer_compact_pieces(state.buffer) == STATUS_OK);
            }
        }
        verify_buffer_and_lines(&rng, state.buffer, byte_buffer_slice(state.ref_text));
    }

    u64 count = byte_buffer_length(state.snaps) / static_cast(u64, sizeof(RefSnapshot));
    RefSnapshot* snap_arr = reinterpret_cast(RefSnapshot*, byte_buffer_mutable_data(state.snaps));
    for (u64 index = 0U; index < count; index += 1U) {
        if (snap_arr[index].alive) {
            byte_buffer_destroy(snap_arr[index].text);
            snap_arr[index].text = nullptr;
        }
    }
    byte_buffer_destroy(state.steps);
    byte_buffer_destroy(state.snaps);
    byte_buffer_destroy(state.payload);
    byte_buffer_destroy(state.ref_text);
    buffer_destroy(state.buffer);
}

/**
 * execute the buffer differential fuzzer across all configured seeds.
 */
static void test_fuzz_buffer_seeds(void) {
    for (u32 index = 0U; index < FUZZ_SEEDS; index += 1U) {
        run_seed(0xC0FFEE1234567890ULL + static_cast(u64, index) * 7919ULL);
    }
}

/**
 * record a run of arbitrary edits into a change set and track the resulting text length.
 *
 * @param rng non-null generator state
 * @param changes change set receiving the edits
 * @param length text length updated in place
 */
static void record_random(u64* rng, ChangeSet* changes, u64* length) {
    u64 edits = rng_range(rng, 9ULL);
    for (u64 index = 0; index < edits; index += 1U) {
        u64 offset = rng_range(rng, *length + 1ULL);
        u64 deleted = rng_range(rng, min_u64(*length - offset, 5ULL) + 1ULL);
        u64 inserted = rng_range(rng, 5ULL);
        TEST_ASSERT(change_set_record_open(changes, offset, deleted, inserted) == STATUS_OK);
        *length = *length - deleted + inserted;
    }
}

/**
 * assert that two change sets hold the same records and post-edit starts.
 *
 * @param left first change set
 * @param right second change set
 */
static void assert_same_changes(const ChangeSet* left, const ChangeSet* right) {
    u64 count = change_set_count(left);
    TEST_ASSERT(count == change_set_count(right));
    for (u64 index = 0; index < count; index += 1U) {
        Change first = change_set_items(left)[index];
        Change second = change_set_items(right)[index];
        TEST_ASSERT(first.pos == second.pos);
        TEST_ASSERT(first.deleted_len == second.deleted_len);
        TEST_ASSERT(first.inserted_len == second.inserted_len);
        TEST_ASSERT(change_set_new_starts(left)[index] == change_set_new_starts(right)[index]);
    }
}

/**
 * compare composition with recording each later record in order, over touching, overlapping,
 * cancelling and disjoint edits.
 */
static void test_fuzz_compose(void) {
    u64 rng = 0x5EED0000C0307053ULL;
    ChangeSet* earlier = nullptr;
    ChangeSet* later = nullptr;
    TEST_ASSERT(change_set_create(test_allocator(), &earlier) == STATUS_OK);
    TEST_ASSERT(change_set_create(test_allocator(), &later) == STATUS_OK);
    for (u32 round = 0; round < COMPOSE_ROUNDS; round += 1U) {
        u64 length = COMPOSE_UNIVERSE;
        change_set_clear(earlier);
        change_set_clear(later);
        record_random(&rng, earlier, &length);
        record_random(&rng, later, &length);
        ChangeSet* expected = nullptr;
        TEST_ASSERT(change_set_clone(test_allocator(), earlier, &expected) == STATUS_OK);
        for (u64 index = 0; index < change_set_count(later); index += 1U) {
            Change record = change_set_items(later)[index];
            u64 offset = change_set_new_starts(later)[index];
            TEST_ASSERT(
                change_set_record_open(expected, offset, record.deleted_len, record.inserted_len)
                == STATUS_OK
            );
        }
        TEST_ASSERT(change_set_compose(earlier, later) == STATUS_OK);
        assert_same_changes(earlier, expected);
        change_set_destroy(expected);
    }
    change_set_destroy(later);
    change_set_destroy(earlier);
}

typedef struct {
    u64 rng;
    Buffer* batched;
    Buffer* single;
    ChangeSet* log;
    ChangeSet* expected;
} BatchFuzz;

/**
 * copy the whole text of a buffer into a byte buffer.
 *
 * @param buffer source buffer
 * @param out destination overwritten with the text
 */
static void read_all(const Buffer* buffer, ByteBuffer* out) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    TEST_ASSERT(buffer_read(buffer, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
}

/**
 * assert that both buffers hold the same text, pass their invariants and count the same edits.
 *
 * @param fuzz pair of buffers under comparison
 */
static void assert_same_buffers(const BatchFuzz* fuzz) {
    ByteBuffer* left = nullptr;
    ByteBuffer* right = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &left) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &right) == STATUS_OK);
    read_all(fuzz->batched, left);
    read_all(fuzz->single, right);
    TEST_ASSERT(slice_eq(byte_buffer_slice(left), byte_buffer_slice(right)));
    buffer_verify_invariants(fuzz->batched);
    TEST_ASSERT(buffer_line_count(fuzz->batched) == buffer_line_count(fuzz->single));
    TEST_ASSERT(buffer_edit_rev(fuzz->batched) == buffer_edit_rev(fuzz->single));
    byte_buffer_destroy(right);
    byte_buffer_destroy(left);
}

/**
 * generate ordered disjoint edits, mostly on codepoint boundaries, including adjacent ones,
 * empty ones and ones that split a codepoint.
 *
 * @param fuzz generator state and the buffer the edits apply to
 * @param edits output array of at most BATCH_MAX edits
 * @return number of edits generated
 */
static u64 gen_batch(BatchFuzz* fuzz, BufferReplaceSpec* edits) {
    static const char* const TEXTS[] = { "", "x", "y\n", "\xE2\x82\xAC", "\xE2", "\x82", "()" };
    u64 total = buffer_total_bytes(fuzz->batched);
    u64 wanted = rng_range(&fuzz->rng, BATCH_MAX + 1ULL);
    u64 stride = (total / (wanted + 1ULL)) + 2ULL;
    u64 offset = 0;
    u64 count = 0;
    while (count < wanted) {
        offset += rng_range(&fuzz->rng, stride);
        if (offset > total) {
            break;
        }
        if (rng_range(&fuzz->rng, 8ULL) != 0U) {
            u64 snapped = buffer_snap_codepoint_ceil(fuzz->batched, offset);
            offset = snapped;
        }
        u64 length = 0;
        if (rng_range(&fuzz->rng, 3ULL) == 0U) {
            length = rng_range(&fuzz->rng, min_u64(total - offset, 4ULL) + 1ULL);
        }
        edits[count] = (BufferReplaceSpec){
            .offset = offset,
            .delete_length = length,
            .text = slice_from_cstr(TEXTS[rng_range(&fuzz->rng, 7ULL)]),
        };
        offset += length;
        count += 1U;
    }
    return count;
}

/**
 * apply one batch to the first buffer and its edits one by one to the second, then compare.
 *
 * @param fuzz pair of buffers with open edit groups
 */
static void step_batch(BatchFuzz* fuzz) {
    BufferReplaceSpec edits[BATCH_MAX];
    BufferReplaceSpec applied[BATCH_MAX];
    u64 count = gen_batch(fuzz, edits);
    for (u64 index = 0; index < count; index += 1U) {
        applied[index] = edits[index];
    }
    change_set_clear(fuzz->expected);
    u64 inserted = 0;
    u64 deleted = 0;
    for (u64 index = 0; index < count; index += 1U) {
        BufferReplaceSpec spec = edits[index];
        spec.offset = spec.offset + inserted - deleted;
        BufferReplaceResult one = buffer_edit_replace(fuzz->single, spec);
        TEST_ASSERT(one.status == STATUS_OK);
        TEST_ASSERT(
            change_set_record_open(
                fuzz->expected, one.actual_offset, one.actual_delete, spec.text.len
            )
            == STATUS_OK
        );
        inserted += spec.text.len;
        deleted += one.actual_delete;
        edits[index].offset = one.actual_offset;
        edits[index].delete_length = one.actual_delete;
    }
    BufferBatch batch = { .edits = applied, .count = count, .changes = fuzz->log };
    BufferBatchResult result = buffer_edit_batch(fuzz->batched, batch);
    TEST_ASSERT(result.status == STATUS_OK && result.applied == count);
    for (u64 index = 0; index < count; index += 1U) {
        TEST_ASSERT(applied[index].offset == edits[index].offset);
        TEST_ASSERT(applied[index].delete_length == edits[index].delete_length);
    }
    assert_same_changes(fuzz->log, fuzz->expected);
    assert_same_changes(buffer_open_changes(fuzz->batched), buffer_open_changes(fuzz->single));
    assert_same_buffers(fuzz);
}

/**
 * fill both buffers with mixed-width text, optionally scattered over many pieces so that small
 * batches take the per-edit path.
 *
 * @param fuzz pair of empty buffers
 * @param scattered number of separate committed insertions
 */
static void seed_batch_buffers(BatchFuzz* fuzz, u32 scattered) {
    Buffer* buffers[] = { fuzz->batched, fuzz->single };
    for (u32 which = 0; which < 2U; which += 1U) {
        BufferApplySpec fill = { .text = SLICE_LIT("ab\xE2\x82\xAC\ncd\x82\nef gh ij\n") };
        TEST_ASSERT(buffer_apply_edit(buffers[which], fill, nullptr) == STATUS_OK);
        for (u32 index = 0; index < scattered; index += 1U) {
            BufferApplySpec piece = { .offset = 2ULL, .text = SLICE_LIT("k\n") };
            TEST_ASSERT(buffer_apply_edit(buffers[which], piece, nullptr) == STATUS_OK);
        }
    }
}

/**
 * assert that undo and redo give the same text in both buffers.
 *
 * @param fuzz pair of buffers with committed groups
 */
static void check_round_trip(const BatchFuzz* fuzz) {
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    ExecStatus batched = buffer_undo(fuzz->batched, steps);
    TEST_ASSERT(buffer_undo(fuzz->single, steps) == batched);
    assert_same_buffers(fuzz);
    batched = buffer_redo(fuzz->batched, steps);
    TEST_ASSERT(buffer_redo(fuzz->single, steps) == batched);
    assert_same_buffers(fuzz);
    byte_buffer_destroy(steps);
}

/**
 * compare batches with sequential replacements over both the rebuild and the per-edit path.
 */
static void test_fuzz_batch(void) {
    BatchFuzz fuzz = { .rng = 0xBA7C4ULL };
    TEST_ASSERT(change_set_create(test_allocator(), &fuzz.log) == STATUS_OK);
    TEST_ASSERT(change_set_create(test_allocator(), &fuzz.expected) == STATUS_OK);
    for (u32 round = 0; round < BATCH_ROUNDS; round += 1U) {
        TEST_ASSERT(buffer_create_empty(test_allocator(), &fuzz.batched) == STATUS_OK);
        TEST_ASSERT(buffer_create_empty(test_allocator(), &fuzz.single) == STATUS_OK);
        u32 scattered = 0;
        if (round % 3U == 0U) {
            scattered = 600U;
        }
        seed_batch_buffers(&fuzz, scattered);
        for (u32 group = 0; group < 2U; group += 1U) {
            TEST_ASSERT(buffer_begin_edit(fuzz.batched, slice_empty()) == STATUS_OK);
            TEST_ASSERT(buffer_begin_edit(fuzz.single, slice_empty()) == STATUS_OK);
            for (u32 key = 0; key < 4U; key += 1U) {
                step_batch(&fuzz);
            }
            TEST_ASSERT(buffer_commit_edit(fuzz.batched, slice_empty(), nullptr) == STATUS_OK);
            TEST_ASSERT(buffer_commit_edit(fuzz.single, slice_empty(), nullptr) == STATUS_OK);
        }
        check_round_trip(&fuzz);
        buffer_destroy(fuzz.single);
        buffer_destroy(fuzz.batched);
    }
    change_set_destroy(fuzz.expected);
    change_set_destroy(fuzz.log);
}

/**
 * run the buffer fuzz test suite.
 *
 * @return exit status code
 */
int main(void) {
    const TestCase cases[] = {
        { "fuzz_buffer_seeds", test_fuzz_buffer_seeds },
        { "fuzz_compose", test_fuzz_compose },
        { "fuzz_batch", test_fuzz_batch },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
