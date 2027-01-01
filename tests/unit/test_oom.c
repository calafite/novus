/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "change_internal.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "buffer_test_internal.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "textedit.h"
#include "workspace.h"
#include "fault_allocator.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"
#include "regex/regex.h"
#include "selection/selection.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <inttypes.h>
#include <stdio.h>

constexpr u64 OOM_MAX_STEPS = 4096U;
constexpr u64 PIECE_BYTES = 40000;
constexpr u64 REPLACE_LENGTHS = 40;
constexpr u64 APPLY_EDITS = 300;

/**
 * run a single change set lifecycle exercising record, clone, and invert under allocator.
 *
 * cleans up all created objects on every return path.
 *
 * @param allocator allocator under test
 * @return execution status; STATUS_OK when the full sequence succeeds, or an error status on
 * failure
 */
static ExecStatus run_change_set_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    ChangeSet* primary = nullptr;
    ChangeSet* cloned = nullptr;
    ChangeSet* inverted = nullptr;

    TRY_CLEANUP(change_set_create(allocator, &primary));
    for (u64 index = 0; index < 24U; index += 1U) {
        TRY_CLEANUP(change_set_record_open(primary, index * 4U, 1U, 3U));
    }
    TRY_CLEANUP(change_set_record_open(primary, 8U, 5U, 2U));
    TRY_CLEANUP(change_set_record_open(primary, 12U, 2U, 0U));
    TRY_CLEANUP(change_set_clone(allocator, primary, &cloned));
    TRY_CLEANUP(change_set_invert(allocator, primary, &inverted));

cleanup:
    change_set_destroy(inverted);
    change_set_destroy(cloned);
    change_set_destroy(primary);
    return status;
}

/**
 * sweep OOM fail points across ChangeSet create, compose, clone, invert, and destroy.
 */
static void test_oom_change_set(void) {
    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_change_set_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep change_set: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * populate a heap change set used as stable input for undo tree and selection sweeps.
 *
 * @param out_changes non-null output receiving the heap-allocated change set
 */
static void make_sample_changes(ChangeSet** out_changes) {
    ChangeSet* changes = nullptr;
    TEST_ASSERT(change_set_create(test_allocator(), &changes) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 2U, 1U, 4U) == STATUS_OK);
    TEST_ASSERT(change_set_record_open(changes, 10U, 0U, 3U) == STATUS_OK);
    *out_changes = changes;
}

/**
 * run an undo tree lifecycle exercising commits, branching, navigation, root collection, and
 * pruning.
 *
 * cleans up all allocated handles on every exit path.
 *
 * @param allocator allocator under test
 * @param sample heap-owned sample change set copied into committed nodes
 * @return execution status; STATUS_OK when the full sequence succeeds, or an error status on
 * failure
 */
static ExecStatus run_undo_tree_cycle(Allocator allocator, const ChangeSet* sample) {
    ExecStatus status = STATUS_OK;
    UndoTree* tree = nullptr;
    ByteBuffer* steps = nullptr;
    ByteBuffer* roots = nullptr;
    UndoCommitSpec spec = {
        .frozen_root = { .raw = 1U },
        .gen_id = 1U,
        .timestamp_ns = 100U,
        .changes = sample,
        .pre_selection = SLICE_LIT("pre-sel"),
        .post_selection = SLICE_LIT("post-sel"),
    };

    TRY_CLEANUP(undo_tree_create(allocator, (NodeId){ .raw = 0U }, &tree));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &steps));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &roots));

    UndoId first_id = UNDO_NULL;
    for (u32 step = 1U; step <= 8U; step += 1U) {
        spec.frozen_root = (NodeId){ .raw = step };
        spec.gen_id = step;
        spec.timestamp_ns = static_cast(u64, step) * 100U;
        UndoId committed = UNDO_NULL;
        TRY_CLEANUP(undo_tree_commit(tree, spec, &committed));
        if (step == 3U) {
            first_id = committed;
        }
    }
    TRY_CLEANUP(undo_tree_navigate(tree, first_id, steps));
    spec.frozen_root = (NodeId){ .raw = 99U };
    spec.gen_id = 99U;
    TRY_CLEANUP(undo_tree_commit(tree, spec, nullptr));
    TRY_CLEANUP(undo_tree_collect_roots(tree, (NodeId){ .raw = 42U }, roots));
    undo_tree_prune(tree, 4U);

cleanup:
    byte_buffer_destroy(roots);
    byte_buffer_destroy(steps);
    undo_tree_destroy(tree);
    return status;
}

/**
 * sweep OOM fail points across UndoTree commit, navigate, root collection, and prune paths.
 */
static void test_oom_undo_tree(void) {
    ChangeSet* sample = nullptr;
    make_sample_changes(&sample);

    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_undo_tree_cycle(fault_allocator_iface(&fault), sample);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            change_set_destroy(sample);
            fprintf(stdout, "  oom sweep undo_tree: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    change_set_destroy(sample);
    TEST_ASSERT(false);
}

/**
 * apply a sequence of edits, explicit transactions, undo/redo, and compaction to a Buffer.
 *
 * aborts any active transaction and releases owned handles on every exit path.
 *
 * @param allocator allocator under test
 * @return execution status; STATUS_OK when the full sequence succeeds, or an error status on
 * failure
 */
static ExecStatus run_buffer_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    Buffer* buffer = nullptr;
    ByteBuffer* steps = nullptr;
    BufferEdit edit = { 0 };
    ByteSlice payload = SLICE_LIT("alpha beta gamma delta epsilon\nsecond line of text\n");

    TRY_CLEANUP(buffer_create_empty(allocator, &buffer));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &steps));
    TRY_CLEANUP(buffer_set_path(buffer, SLICE_LIT("/tmp/novus_oom_sample.txt")));
    TRY_CLEANUP(buffer_apply_edit(buffer, (BufferApplySpec){ .text = payload }, nullptr));
    TRY_CLEANUP(buffer_apply_edit(
        buffer,
        (BufferApplySpec){
            .offset = 6U,
            .delete_length = 4U,
            .text = SLICE_LIT("BETA-REPLACED-WITH-LONGER-TEXT"),
        },
        nullptr
    ));
    TRY_CLEANUP(buffer_edit_begin(buffer, SLICE_LIT("s1"), &edit));
    BufferReplaceResult replaced = buffer_edit_replace_in(
        &edit, (BufferReplaceSpec){ .offset = 0, .delete_length = 5U, .text = SLICE_LIT("OMEGA") }
    );
    TRY_CLEANUP(replaced.status);
    TRY_CLEANUP(buffer_edit_commit(&edit, SLICE_LIT("s2"), nullptr));
    TRY_CLEANUP(buffer_undo(buffer, steps));
    TRY_CLEANUP(buffer_redo(buffer, steps));
    TRY_CLEANUP(buffer_compact_pieces(buffer));

cleanup:
    buffer_edit_abort(&edit);
    byte_buffer_destroy(steps);
    buffer_destroy(buffer);
    return status;
}

/**
 * sweep OOM fail points across Buffer create, insert, replace, undo, redo, and compact.
 */
static void test_oom_buffer(void) {
    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_buffer_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep buffer: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * assert that the text equals the original with the open changes applied to it.
 *
 * inserted bytes are all the letter x, so the changes describe the whole difference.
 *
 * @param buffer buffer with an open edit group
 * @param original text before the group started
 */
static void assert_batch_agreement(const Buffer* buffer, ByteSlice original) {
    const ChangeSet* changes = buffer_open_changes(buffer);
    u64 count = change_set_count(changes);
    u64 before = 0;
    u64 after = 0;
    for (u64 index = 0; index <= count; index += 1U) {
        u64 end = original.len;
        if (index < count) {
            end = change_set_items(changes)[index].pos;
        }
        for (; before < end; before += 1U) {
            u8 byte = 0;
            TEST_ASSERT(buffer_read(buffer, after, 1, &byte) == STATUS_OK);
            TEST_ASSERT(byte == original.ptr[before]);
            after += 1U;
        }
        if (index < count) {
            Change change = change_set_items(changes)[index];
            for (u64 inserted = 0; inserted < change.inserted_len; inserted += 1U) {
                u8 byte = 0;
                TEST_ASSERT(buffer_read(buffer, after, 1, &byte) == STATUS_OK);
                TEST_ASSERT(byte == 'x');
                after += 1U;
            }
            before += change.deleted_len;
        }
    }
    TEST_ASSERT(buffer_total_bytes(buffer) == after);
    buffer_verify_invariants(buffer);
}

typedef struct {
    u64 cursors;
    u64 delete_length;
    u64 text_length;
} BatchCase;

/**
 * type twice at several cursors, failing one allocation made by the batches, and check that the
 * text, the open changes and the revision still agree.
 *
 * @param fault unarmed fault allocator, armed once the buffer is ready
 * @param fail_point number of batch allocations to let through
 * @param shape cursor count and the replacement made at each
 * @return execution status of the first failing batch, or STATUS_OK
 */
static ExecStatus run_batch_cycle(FaultAllocator* fault, u64 fail_point, BatchCase shape) {
    static u8 typed[PIECE_BYTES];
    core_memset(typed, 'x', sizeof(typed));
    u8 lines[200];
    for (u64 index = 0; index < sizeof(lines); index += 2U) {
        lines[index] = 'a';
        lines[index + 1U] = '\n';
    }
    ByteSlice original = slice_from_parts(lines, sizeof(lines));
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(fault_allocator_iface(fault), &buffer) == STATUS_OK);
    for (u64 index = original.len; index > 0; index -= 1U) {
        BufferApplySpec piece = { .text = slice_sub(original, index - 1U, index) };
        TEST_ASSERT(buffer_apply_edit(buffer, piece, nullptr) == STATUS_OK);
    }
    TEST_ASSERT(buffer_begin_edit(buffer, slice_empty()) == STATUS_OK);
    u64 revision = buffer_edit_rev(buffer);
    u64 applied = 0;
    ExecStatus status = STATUS_OK;
    BufferReplaceSpec edits[8];
    fault_allocator_arm(fault, fail_point);
    for (u64 key = 0; key < 2U && status == STATUS_OK; key += 1U) {
        u64 stride = 2U + (key * (shape.text_length - shape.delete_length));
        for (u64 index = 0; index < shape.cursors; index += 1U) {
            edits[index] = (BufferReplaceSpec){
                .offset = index * stride,
                .delete_length = shape.delete_length,
                .text = slice_from_parts(typed, shape.text_length),
            };
        }
        BufferBatch batch = { .edits = edits, .count = shape.cursors };
        BufferBatchResult result = buffer_edit_batch(buffer, batch);
        status = result.status;
        applied += result.applied;
    }
    TEST_ASSERT(buffer_edit_rev(buffer) == revision + applied);
    assert_batch_agreement(buffer, original);
    buffer_destroy(buffer);
    return status;
}

/**
 * sweep OOM fail points across the allocations of one batch shape.
 *
 * @param shape cursor count and replacement, which select the rebuild or the per-edit path
 */
static void sweep_batch_shape(BatchCase shape) {
    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        ExecStatus status = run_batch_cycle(&fault, fail_point, shape);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep batch: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * sweep OOM fail points against a tree of about two hundred pieces. eight edits are dense enough
 * to rebuild it and four copy paths. the larger ones insert whole add pages, so that memory can
 * run out between one edit and the next.
 */
static void test_oom_batch(void) {
    sweep_batch_shape((BatchCase){ .cursors = 8, .delete_length = 1, .text_length = 2 });
    sweep_batch_shape((BatchCase){ .cursors = 4, .text_length = PIECE_BYTES });
    sweep_batch_shape((BatchCase){ .cursors = 4, .delete_length = 1, .text_length = PIECE_BYTES });
}

/**
 * replace every fourth byte of a document made of one-byte pieces until an allocation fails.
 *
 * @param fault unarmed fault allocator, armed once the buffer is ready
 * @param fail_point number of replacement allocations to let through
 * @param length document length, which sets how full the node pool is
 * @return execution status of the first failing replacement, or STATUS_OK
 */
static ExecStatus run_replace_cycle(FaultAllocator* fault, u64 fail_point, u64 length) {
    u8 letters[REPLACE_LENGTHS];
    core_memset(letters, 'a', sizeof(letters));
    ByteSlice original = slice_from_parts(letters, length);
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(fault_allocator_iface(fault), &buffer) == STATUS_OK);
    for (u64 index = 0; index < length; index += 1U) {
        BufferApplySpec piece = { .text = slice_sub(original, index, index + 1U) };
        TEST_ASSERT(buffer_apply_edit(buffer, piece, nullptr) == STATUS_OK);
    }
    TEST_ASSERT(buffer_begin_edit(buffer, slice_empty()) == STATUS_OK);
    u64 revision = buffer_edit_rev(buffer);
    u64 applied = 0;
    ExecStatus status = STATUS_OK;
    fault_allocator_arm(fault, fail_point);
    for (u64 offset = 0; offset < length && status == STATUS_OK; offset += 4U) {
        BufferReplaceSpec spec = {
            .offset = offset + applied,
            .delete_length = 1,
            .text = slice_from_cstr("xx"),
        };
        status = buffer_edit_replace(buffer, spec).status;
        if (status == STATUS_OK) {
            applied += 1U;
        }
    }
    TEST_ASSERT(buffer_total_bytes(buffer) == length + applied);
    TEST_ASSERT(change_set_count(buffer_open_changes(buffer)) == applied);
    TEST_ASSERT(buffer_edit_rev(buffer) == revision + applied);
    assert_batch_agreement(buffer, original);
    buffer_destroy(buffer);
    return status;
}

/**
 * check that a replacement which runs out of memory changes neither the text nor the open changes.
 */
static void test_oom_replace(void) {
    for (u64 length = 1; length <= REPLACE_LENGTHS; length += 1U) {
        u64 fail_point = 0;
        ExecStatus status = STATUS_ERR_OOM;
        while (status != STATUS_OK) {
            TEST_ASSERT(fail_point < OOM_MAX_STEPS);
            FaultAllocator fault;
            fault_allocator_init(&fault, nullptr);
            status = run_replace_cycle(&fault, fail_point, length);
            TEST_ASSERT(fault_allocator_is_clean(&fault));
            TEST_ASSERT(status == STATUS_OK || status == STATUS_ERR_OOM);
            fail_point += 1U;
        }
    }
}

/**
 * apply edits that each run out of memory at one point, with an undo limit that compacts pieces.
 *
 * @param fault initialized fault allocator the buffer uses
 * @param fail_point allocations each edit may make before one fails
 * @return number of edits that failed
 */
static u64 run_apply_cycle(FaultAllocator* fault, u64 fail_point) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(fault_allocator_iface(fault), &buffer) == STATUS_OK);
    TEST_ASSERT(buffer_cap_undo(buffer, 2U) == STATUS_OK);
    TEST_ASSERT(buffer_compact_pieces(buffer) == STATUS_OK);
    u64 failed = 0;
    u64 length = 0;
    for (u64 index = 0; index < APPLY_EDITS; index += 1U) {
        fault_allocator_arm(fault, fail_point);
        const BufferApplySpec spec = { .text = slice_from_cstr("x") };
        const ExecStatus status = buffer_apply_edit(buffer, spec, nullptr);
        fault_allocator_disarm(fault);
        TEST_ASSERT(status == STATUS_OK || status == STATUS_ERR_OOM);
        if (status == STATUS_OK) {
            length += 1U;
        } else {
            failed += 1U;
        }
        TEST_ASSERT(buffer_total_bytes(buffer) == length);
        TEST_ASSERT(change_set_count(buffer_open_changes(buffer)) == 0U);
    }
    buffer_destroy(buffer);
    return failed;
}

/**
 * check that an edit which runs out of memory changes nothing and leaves the buffer usable.
 */
static void test_oom_apply(void) {
    u64 fail_point = 0;
    u64 failed = 1;
    while (failed > 0) {
        TEST_ASSERT(fail_point < OOM_MAX_STEPS);
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        failed = run_apply_cycle(&fault, fail_point);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        fail_point += 1U;
    }
}

/**
 * sweep OOM fail points across composing one change set into another.
 */
static void test_oom_compose(void) {
    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        ChangeSet* earlier = nullptr;
        ChangeSet* later = nullptr;
        TEST_ASSERT(change_set_create(fault_allocator_iface(&fault), &earlier) == STATUS_OK);
        TEST_ASSERT(change_set_create(test_allocator(), &later) == STATUS_OK);
        TEST_ASSERT(change_set_record_open(earlier, 0, 0, 1) == STATUS_OK);
        for (u64 index = 0; index < 64U; index += 1U) {
            TEST_ASSERT(change_set_record_open(later, (index * 3U) + 2U, 0, 1) == STATUS_OK);
        }
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = change_set_compose(earlier, later);
        u64 count = change_set_count(earlier);
        change_set_destroy(later);
        change_set_destroy(earlier);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (status == STATUS_OK) {
            TEST_ASSERT(count == 65U);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM && count == 1U);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * exercise SelectionSet push, normalize, clamp, map, clone, encode, and decode under allocator.
 *
 * cleans up all allocated handles on every return path.
 *
 * @param allocator allocator under test
 * @param sample heap-owned sample change set used for coordinate mapping
 * @return execution status; STATUS_OK when the full sequence succeeds, or an error status on
 * failure
 */
static ExecStatus run_selection_cycle(Allocator allocator, const ChangeSet* sample) {
    ExecStatus status = STATUS_OK;
    SelectionSet* set = nullptr;
    SelectionSet* cloned = nullptr;
    SelectionSet* decoded = nullptr;
    ByteBuffer* encoded = nullptr;

    TRY_CLEANUP(sel_set_create(allocator, &set));
    for (u64 index = 0; index < 20U; index += 1U) {
        u64 start = (20U - index) * 3U;
        TRY_CLEANUP(sel_set_push(set, sel_from_range(start, start + 4U, true)));
    }
    TRY_CLEANUP(sel_set_normalize(set));
    TRY_CLEANUP(sel_set_clamp(set, 50U));
    TRY_CLEANUP(sel_set_map(set, sample, SEL_MAP_FORWARD, ASSOC_AFTER));
    TRY_CLEANUP(sel_set_clone(allocator, set, &cloned));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &encoded));
    TRY_CLEANUP(sel_set_encode(set, encoded));
    TRY_CLEANUP(sel_set_create(allocator, &decoded));
    TRY_CLEANUP(sel_set_decode(decoded, byte_buffer_slice(encoded)));

cleanup:
    sel_set_destroy(decoded);
    byte_buffer_destroy(encoded);
    sel_set_destroy(cloned);
    sel_set_destroy(set);
    return status;
}

/**
 * sweep OOM fail points across SelectionSet operations and codec round-trips.
 */
static void test_oom_selection(void) {
    ChangeSet* sample = nullptr;
    make_sample_changes(&sample);

    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_selection_cycle(fault_allocator_iface(&fault), sample);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            change_set_destroy(sample);
            fprintf(stdout, "  oom sweep selection: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    change_set_destroy(sample);
    TEST_ASSERT(false);
}

/**
 * sweep OOM fail points across Regex compilation of a multi-feature pattern.
 */
static void test_oom_regex_compile(void) {
    ByteSlice pattern = SLICE_LIT("ab([a-z0-9_]{2,5})+(foo|bar|baz)[0-9]*");
    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        Regex* compiled = nullptr;
        RegexError error = { 0 };
        ExecStatus status =
            regex_compile(fault_allocator_iface(&fault), pattern, &compiled, &error);
        if (status != STATUS_OK) {
            TEST_ASSERT(compiled == nullptr);
        }
        regex_destroy(compiled);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep regex_compile: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * run resumable, blocking forward/backward, and iterator regex searches under allocator.
 *
 * cleans up owned cursor and iterator handles on every exit path.
 *
 * @param allocator allocator under test
 * @param compiled heap-owned compiled pattern
 * @param source text source populated in a heap buffer
 * @return execution status; STATUS_OK when every search succeeds, or an error status on failure
 */
static ExecStatus run_regex_search_cycle(
    Allocator allocator,
    const Regex* compiled,
    TextSource source
) {
    ExecStatus status = STATUS_OK;
    RegexSearch* search = nullptr;
    RegexIter* iter = nullptr;
    u64 total = text_source_total_bytes(source);
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = 0,
        .bound_offset = total,
        .anchored = false,
    };

    TRY_CLEANUP(regex_search_create(allocator, compiled, spec, &search));
    RegexStep step = REGEX_STEP_MORE;
    while (step == REGEX_STEP_MORE) {
        step = regex_search_step(search, source, REGEX_BUDGET_UNLIMITED);
    }
    if (step != REGEX_STEP_FOUND) {
        status = STATUS_ERR_NOT_FOUND;
        goto cleanup;
    }

    RegexMatch found = { 0 };
    RegexRangeSpec forward = { .from_offset = 0, .bound_offset = total };
    RegexRangeSpec backward = { .from_offset = total, .bound_offset = 0 };
    TRY_CLEANUP(regex_find_next(allocator, compiled, source, forward, &found));
    TRY_CLEANUP(regex_find_prev(allocator, compiled, source, backward, &found));

    TRY_CLEANUP(regex_iter_create(allocator, compiled, 0, total, &iter));
    RegexStep iter_step = REGEX_STEP_MORE;
    while (iter_step != REGEX_STEP_NOT_FOUND) {
        iter_step = regex_iter_next(iter, source, REGEX_BUDGET_UNLIMITED, &found);
    }

cleanup:
    regex_iter_destroy(iter);
    regex_search_destroy(search);
    return status;
}

/**
 * sweep OOM fail points across Regex search, find_next, find_prev, and iterator operations.
 */
static void test_oom_regex_search(void) {
    ByteSlice pattern = SLICE_LIT("ab([a-z0-9_]{2,5})+(foo|bar|baz)[0-9]*");
    Regex* compiled = nullptr;
    RegexError error = { 0 };
    TEST_ASSERT(regex_compile(test_allocator(), pattern, &compiled, &error) == STATUS_OK);

    Buffer* text_buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &text_buffer) == STATUS_OK);
    ByteSlice text = SLICE_LIT("xx abhello_12foo99 yy abworldbar12 zz ab_testbaz");
    TEST_ASSERT(
        buffer_apply_edit(text_buffer, (BufferApplySpec){ .text = text }, nullptr) == STATUS_OK
    );
    TextSource source = buffer_text_source(text_buffer);

    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_regex_search_cycle(fault_allocator_iface(&fault), compiled, source);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            buffer_destroy(text_buffer);
            regex_destroy(compiled);
            fprintf(stdout, "  oom sweep regex_search: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    buffer_destroy(text_buffer);
    regex_destroy(compiled);
    TEST_ASSERT(false);
}

/**
 * create and tear down Lsp, LspUi, and LspDoc handles under allocator.
 *
 * @param allocator allocator under test
 * @return execution status; STATUS_OK when every object is created, or an error status on failure
 */
static ExecStatus run_lsp_lifecycle_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    Lsp* lsp = nullptr;
    LspUi* ui = nullptr;
    LspDoc* doc = nullptr;

    TRY_CLEANUP(lsp_create(allocator, &lsp));
    TRY_CLEANUP(lsp_ui_create(allocator, &ui));
    TRY_CLEANUP(lsp_doc_create(allocator, &doc));

cleanup:
    lsp_doc_destroy(doc);
    lsp_ui_destroy(ui);
    lsp_destroy(lsp);
    return status;
}

/**
 * sweep OOM fail points across Lsp, LspUi, and LspDoc create and destroy paths.
 */
static void test_oom_lsp_lifecycle(void) {
    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_lsp_lifecycle_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep lsp_lifecycle: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * sweep OOM fail points across Workspace open (scratch buffer) and destroy lifecycle.
 */
static void test_oom_workspace(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);

    u64 fail_point = 0;
    while (fail_point < OOM_MAX_STEPS) {
        arena_reset(scratch);
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        Workspace* workspace = nullptr;
        ExecStatus status = ws_create(
            fault_allocator_iface(&fault), scratch, (WsOpenSpec){ .rows = 24, .cols = 80 },
            &workspace
        );
        if (status == STATUS_OK) {
            ws_destroy(workspace);
        }
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            arena_destroy(scratch);
            fprintf(stdout, "  oom sweep workspace: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    arena_destroy(scratch);
    TEST_ASSERT(false);
}

/**
 * check that a batch of text edits which runs out of memory leaves no edit group open.
 */
static void test_oom_textedit(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    ExecStatus status = STATUS_ERR_OOM;
    for (u64 fail_point = 0; status != STATUS_OK; fail_point += 1U) {
        TEST_ASSERT(fail_point < OOM_MAX_STEPS);
        arena_reset(scratch);
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        Workspace* workspace = nullptr;
        const WsOpenSpec spec = { .rows = 24, .cols = 80 };
        TEST_ASSERT(
            ws_create(fault_allocator_iface(&fault), scratch, spec, &workspace) == STATUS_OK
        );
        const BufferId id = ws_focused_view_const(workspace)->buffer;
        TextEditList list = { 0 };
        tedit_init(&list, test_allocator());
        TEST_ASSERT(tedit_push(&list, 0, 0, slice_from_cstr("x"), 0) == STATUS_OK);
        fault_allocator_arm(&fault, fail_point);
        status = tedit_apply(workspace, id, &list);
        fault_allocator_disarm(&fault);
        tedit_destroy(&list);
        TEST_ASSERT(status == STATUS_OK || status == STATUS_ERR_OOM);
        TEST_ASSERT(buffer_open_gen(ws_buffer_const(workspace, id)->buf) == 0U);
        ws_destroy(workspace);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
    }
    arena_destroy(scratch);
}

/**
 * run all out-of-memory fail-point sweep tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "oom_change_set", test_oom_change_set },
        { "oom_undo_tree", test_oom_undo_tree },
        { "oom_buffer", test_oom_buffer },
        { "oom_batch", test_oom_batch },
        { "oom_replace", test_oom_replace },
        { "oom_apply", test_oom_apply },
        { "oom_compose", test_oom_compose },
        { "oom_selection", test_oom_selection },
        { "oom_regex_compile", test_oom_regex_compile },
        { "oom_regex_search", test_oom_regex_search },
        { "oom_lsp_lifecycle", test_oom_lsp_lifecycle },
        { "oom_workspace", test_oom_workspace },
        { "oom_textedit", test_oom_textedit },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
