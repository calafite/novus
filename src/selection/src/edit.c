/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2026-12-28
 */
#include "selection/edit.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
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

typedef struct {
    Buffer* buffer;
    SelEditSpec spec;
    ChangeSet* out_changes;
} SweepTarget;

/**
 * apply one selection edit using a grouped target descriptor.
 *
 * @param target buffer, edit spec, and optional change set output
 * @param slot mutable selection entry updated in place
 * @param text replacement text slice
 * @param delta in-out running insertion and deletion totals
 * @return execution status; STATUS_OK on success or buffer/change error
 */
[[nodiscard]] static ExecStatus step_edit(
    const SweepTarget* target,
    Selection* slot,
    ByteSlice text,
    SweepDelta* delta
) {
    const Selection original = *slot;
    u64 pre_pos = sel_start(original);
    u64 pre_del = 0U;
    switch (target->spec.kind) {
    case SEL_EDIT_REPLACE:
        pre_del = sel_len(original);
        break;
    case SEL_EDIT_INSERT_BEFORE:
        break;
    case SEL_EDIT_INSERT_AFTER:
        pre_pos = sel_end(original);
        break;
    }
    BufferReplaceSpec replace_spec = {
        .offset = shifted(pre_pos, *delta),
        .delete_length = pre_del,
        .text = text,
    };
    BufferReplaceResult replaced = buffer_edit_replace(target->buffer, replace_spec);
    TRY(replaced.status);
    u64 actual_pos = replaced.actual_offset;
    u64 actual_del = replaced.actual_delete;
    if (target->out_changes != nullptr) {
        TRY(change_set_record_open(target->out_changes, actual_pos, actual_del, text.len));
    }
    const LandInput input = {
        .spec = target->spec,
        .original = original,
        .actual_pos = actual_pos,
        .text_len = text.len,
        .delta = *delta,
    };
    *slot = landed(&input);
    delta->inserted_bytes += text.len;
    delta->deleted_bytes += actual_del;
    return STATUS_OK;
}

/**
 * apply an edit specification across every selection inside an open undo group.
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
    const SweepTarget target = { .buffer = buffer, .spec = spec, .out_changes = out_changes };
    Selection* items = sel_set_items_mut(set);
    SweepDelta delta = { 0 };
    for (u64 index = 0U; index < count; index += 1U) {
        TRY(step_edit(&target, &items[index], text_for_index(texts, index), &delta));
    }
    return sel_set_normalize(set);
}

/**
 * wrap a selection edit sweep in a single buffer undo group.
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
    ByteBuffer* scratch = nullptr;
    TRY(byte_buffer_create(buffer_allocator(buffer), 0U, &scratch));
    ExecStatus status = STATUS_OK;

    TRY_CLEANUP(sel_set_encode(set, scratch));
    TRY_CLEANUP(buffer_begin_edit(buffer, byte_buffer_slice(scratch)));
    TRY_CLEANUP(sel_edit_sweep(buffer, set, spec, texts, nullptr));
    byte_buffer_clear(scratch);
    TRY_CLEANUP(sel_set_encode(set, scratch));
    TRY_CLEANUP(buffer_commit_edit(buffer, byte_buffer_slice(scratch), out_undo_id));

cleanup:
    byte_buffer_destroy(scratch);
    return status;
}
