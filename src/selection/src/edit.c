/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2027-01-01
 */
#include "selection/edit.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"

#include <assert.h>

typedef struct {
    u64 inserted_bytes;
    u64 deleted_bytes;
} SweepDelta;

typedef struct {
    SelEditSpec spec;
    Selection original;
    u64 actual_pos;
    u64 text_len;
    SweepDelta delta;
} LandInput;

/**
 * shift a pre-sweep byte offset by accumulated insertions and deletions.
 *
 * @param position pre-sweep byte offset
 * @param delta accumulated edit delta prior to the current site
 * @return offset in current buffer coordinates
 */
[[nodiscard]] static u64 shifted(u64 position, SweepDelta delta) {
    return position + delta.inserted_bytes - delta.deleted_bytes;
}

/**
 * compute the resulting selection after applying one sweep edit.
 *
 * @param input edit specification, original selection, actual edit location, and delta
 * @return updated selection according to the requested landing mode
 */
[[nodiscard]] static Selection landed(const LandInput* input) {
    const bool forward = sel_is_forward(input->original);
    switch (input->spec.landing) {
    case SEL_LAND_COVER:
        return sel_from_range(input->actual_pos, input->actual_pos + input->text_len, forward);
    case SEL_LAND_BEFORE:
        return sel_point(input->actual_pos);
    case SEL_LAND_AFTER:
        return sel_point(input->actual_pos + input->text_len);
    case SEL_LAND_KEEP:
        break;
    }
    if (input->spec.kind == SEL_EDIT_REPLACE) {
        return sel_from_range(input->actual_pos, input->actual_pos + input->text_len, forward);
    }
    SweepDelta adjusted = input->delta;
    if (input->spec.kind == SEL_EDIT_INSERT_BEFORE) {
        adjusted.inserted_bytes += input->text_len;
    }
    return sel_from_range(
        shifted(sel_start(input->original), adjusted), shifted(sel_end(input->original), adjusted),
        forward
    );
}

/**
 * resolve the replacement slice for selection index inside a sweep.
 *
 * @param texts caller-supplied text slice table
 * @param index zero-based selection index
 * @return replacement slice for this selection
 */
[[nodiscard]] static ByteSlice text_for_index(SelEditTexts texts, u64 index) {
    if (texts.count == 0U) {
        return slice_empty();
    }
    if (texts.count == 1U) {
        return texts.items[0];
    }
    return texts.items[index];
}

/**
 * describe the replacement one selection asks for, in pre-sweep coordinates.
 *
 * @param kind edit operation
 * @param selection selection the edit acts on
 * @param text replacement text slice
 * @return replacement covering the selection, or an insertion at one of its ends
 */
[[nodiscard]] static BufferReplaceSpec planned(
    SelEditKind kind,
    Selection selection,
    ByteSlice text
) {
    BufferReplaceSpec replace = { .offset = sel_start(selection), .text = text };
    switch (kind) {
    case SEL_EDIT_REPLACE:
        replace.delete_length = sel_len(selection);
        break;
    case SEL_EDIT_INSERT_BEFORE:
        break;
    case SEL_EDIT_INSERT_AFTER:
        replace.offset = sel_end(selection);
        break;
    }
    return replace;
}

/**
 * move the selections of applied edits to their landing positions, and the selections after them by
 * the same number of bytes as their text.
 *
 * @param set selections updated in place
 * @param spec edit operation and landing policy
 * @param applied edits rewritten with their actual spans
 * @param count number of applied edits
 */
static void land_all(
    SelectionSet* set,
    SelEditSpec spec,
    const BufferReplaceSpec* applied,
    u64 count
) {
    Selection* items = sel_set_items_mut(set);
    const u64 total = sel_set_count(set);
    SweepDelta delta = { 0 };
    for (u64 index = 0U; index < count; index += 1U) {
        const LandInput input = {
            .spec = spec,
            .original = items[index],
            .actual_pos = applied[index].offset,
            .text_len = applied[index].text.len,
            .delta = delta,
        };
        items[index] = landed(&input);
        delta.inserted_bytes += applied[index].text.len;
        delta.deleted_bytes += applied[index].delete_length;
    }
    for (u64 index = count; index < total; index += 1U) {
        items[index].anchor = shifted(items[index].anchor, delta);
        items[index].head = shifted(items[index].head, delta);
    }
}

/**
 * apply an edit specification across every selection inside an open undo group.
 *
 * the whole sweep reaches the buffer as one batch. when the batch stops early, every selection
 * still follows the edits that were made.
 *
 * @param buffer non-null buffer with an open edit group
 * @param set non-null normalized selection set updated and re-normalized in place
 * @param spec edit operation and resulting selection landing policy
 * @param texts replacement text slices for the sweep
 * @param out_changes optional output receiving recorded changes in pre-sweep coordinates
 * @return execution status; STATUS_OK on success or buffer/normalization error
 */
[[nodiscard]] ExecStatus sel_edit_sweep(
    Buffer* buffer,
    SelectionSet* set,
    SelEditSpec spec,
    SelEditTexts texts,
    ChangeSet* out_changes
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    assert(buffer_open_gen(buffer) != 0U);
    assert(sel_set_is_normalized(set));
    const u64 count = sel_set_count(set);
    assert(texts.count == 0U || texts.count == 1U || texts.count == count);
    assert(texts.items != nullptr || texts.count == 0U);
    if (out_changes != nullptr) {
        change_set_clear(out_changes);
    }
    BufferReplaceSpec single = { 0 };
    BufferReplaceSpec* edits = &single;
    ByteBuffer* storage = nullptr;
    if (count > 1U) {
        TRY(byte_buffer_create(buffer_allocator(buffer), 0U, &storage));
        const ExecStatus sized =
            byte_buffer_resize(storage, count * static_cast(u64, sizeof(BufferReplaceSpec)));
        if (sized != STATUS_OK) {
            byte_buffer_destroy(storage);
            return sized;
        }
        edits = reinterpret_cast(BufferReplaceSpec*, byte_buffer_mutable_data(storage));
    }
    const Selection* items = sel_set_items(set);
    for (u64 index = 0U; index < count; index += 1U) {
        edits[index] = planned(spec.kind, items[index], text_for_index(texts, index));
    }
    const BufferBatch batch = { .edits = edits, .count = count, .changes = out_changes };
    const BufferBatchResult result = buffer_edit_batch(buffer, batch);
    land_all(set, spec, edits, result.applied);
    byte_buffer_destroy(storage);
    const ExecStatus normalized = sel_set_normalize(set);
    TRY(result.status);
    return normalized;
}

/**
 * wrap a selection edit sweep in a single buffer undo group.
 *
 * on error the text and the set are left unchanged and no edit group stays open.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null normalized selection set updated in place
 * @param spec edit operation and resulting selection landing policy
 * @param texts replacement text slices for the sweep
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success or encode/buffer/sweep error
 */
[[nodiscard]] ExecStatus sel_edit_apply(
    Buffer* buffer,
    SelectionSet* set,
    SelEditSpec spec,
    SelEditTexts texts,
    UndoId* out_undo_id
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    SelectionSet* landed = nullptr;
    TRY(sel_set_clone(buffer_allocator(buffer), set, &landed));
    ByteBuffer* scratch = nullptr;
    BufferEdit group = { 0 };
    ExecStatus status = STATUS_OK;

    TRY_CLEANUP(byte_buffer_create(buffer_allocator(buffer), 0U, &scratch));
    TRY_CLEANUP(sel_set_encode(set, scratch));
    TRY_CLEANUP(buffer_edit_begin(buffer, byte_buffer_slice(scratch), &group));
    TRY_CLEANUP(sel_edit_sweep(buffer, landed, spec, texts, nullptr));
    byte_buffer_clear(scratch);
    TRY_CLEANUP(sel_set_encode(landed, scratch));
    TRY_CLEANUP(buffer_edit_commit(&group, byte_buffer_slice(scratch), out_undo_id));
    sel_set_swap(set, landed);

cleanup:
    buffer_edit_abort(&group);
    sel_set_destroy(landed);
    byte_buffer_destroy(scratch);
    return status;
}
