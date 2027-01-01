/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
/* NOLINTNEXTLINE(misc-include-cleaner) */
#include "buffer_internal.h"

#include "buffer/change.h"
#include "change_internal.h"
#include "core/types.h"
#include "piece_tree_batch.h"
#include "piece_tree_internal.h"

#include <assert.h>

typedef struct {
    u64 inserted;
    u64 deleted;
} BatchDelta;

/**
 * check that edits ascend and that none starts inside the span of the one before it.
 *
 * @param batch edits to inspect
 * @return true when the batch is ordered and disjoint
 */
[[maybe_unused]] [[nodiscard]] static bool batch_is_ordered(BufferBatch batch) {
    for (u64 index = 1U; index < batch.count; index += 1U) {
        BufferReplaceSpec prior = batch.edits[index - 1U];
        u64 gap = batch.edits[index].offset - prior.offset;
        if (batch.edits[index].offset < prior.offset || gap < prior.delete_length) {
            return false;
        }
    }
    return true;
}

/**
 * choose the set that records this batch and make all later recording infallible.
 *
 * @param buffer target buffer
 * @param batch edits and optional caller-owned change set
 * @param out_changes output receiving the cleared batch change set
 * @return execution status; STATUS_OK on success, or an overflow or allocation failure status
 */
[[nodiscard]] static ExecStatus prepare_changes(
    Buffer* buffer,
    BufferBatch batch,
    ChangeSet** out_changes
) {
    ChangeSet* changes = batch.changes;
    if (changes == nullptr) {
        if (buffer->batch_changes == nullptr) {
            TRY(change_set_create(buffer->allocator, &buffer->batch_changes));
        }
        changes = buffer->batch_changes;
    }
    change_set_clear(changes);
    TRY(change_set_reserve(changes, batch.count));
    u64 open_count = change_set_count(buffer->open_changes);
    TRY(change_set_reserve(buffer->open_changes, open_count + batch.count));
    *out_changes = changes;
    return STATUS_OK;
}

/**
 * record one applied edit, report where it landed, and advance the running delta.
 *
 * @param edit requested edit rewritten with the actual span
 * @param actual offset and length that were replaced
 * @param changes batch change set
 * @param delta running insertion and deletion totals
 * @return execution status; STATUS_OK on success or a recording failure
 */
[[nodiscard]] static ExecStatus note_edit(
    BufferReplaceSpec* edit,
    PieceSpan actual,
    ChangeSet* changes,
    BatchDelta* delta
) {
    edit->offset = actual.offset;
    edit->delete_length = actual.length;
    delta->inserted += edit->text.len;
    delta->deleted += actual.length;
    return change_set_record_open(changes, actual.offset, actual.length, edit->text.len);
}

/**
 * apply the edits one path copy at a time, stopping at the first failure.
 *
 * @param buffer target buffer
 * @param batch edits to apply
 * @param changes batch change set
 * @return execution status and the number of edits applied
 */
[[nodiscard]] static BufferBatchResult apply_each(
    Buffer* buffer,
    BufferBatch batch,
    ChangeSet* changes
) {
    BufferBatchResult result = { .status = STATUS_OK };
    BatchDelta delta = { 0 };
    while (result.applied < batch.count && result.status == STATUS_OK) {
        BufferReplaceSpec* edit = &batch.edits[result.applied];
        PieceReplaceSpec spec = {
            .generation = buffer->open_gen,
            .offset = edit->offset + delta.inserted - delta.deleted,
            .delete_length = edit->delete_length,
            .text = edit->text,
        };
        PieceSpan actual = { 0 };
        result.status = piece_tree_replace(&buffer->pieces, &buffer->active_root, spec, &actual);
        if (result.status == STATUS_OK) {
            result.applied += 1U;
            result.status = note_edit(edit, actual, changes, &delta);
        }
    }
    return result;
}

/**
 * record edits that a rebuild already applied exactly as requested.
 *
 * @param batch applied edits, rewritten into current coordinates
 * @param changes batch change set
 * @return execution status and the number of edits applied
 */
[[nodiscard]] static BufferBatchResult note_all(BufferBatch batch, ChangeSet* changes) {
    BufferBatchResult result = { .status = STATUS_OK, .applied = batch.count };
    BatchDelta delta = { 0 };
    for (u64 index = 0; index < batch.count && result.status == STATUS_OK; index += 1U) {
        BufferReplaceSpec* edit = &batch.edits[index];
        PieceSpan actual = {
            .offset = edit->offset + delta.inserted - delta.deleted,
            .length = edit->delete_length,
        };
        result.status = note_edit(edit, actual, changes, &delta);
    }
    return result;
}

/**
 * apply an ordered list of disjoint replacements inside the open edit transaction.
 *
 * the batch is recorded once through the append path and then composed into the open changes, so
 * the cost does not grow with the product of both record counts.
 *
 * @param buffer non-null buffer handle with an active open transaction
 * @param batch edits to apply and an optional change set for this batch's records
 * @return execution status and the number of edits applied
 */
[[nodiscard]] BufferBatchResult buffer_edit_batch(Buffer* buffer, BufferBatch batch) {
    assert(buffer != nullptr);
    assert(buffer->open_gen != 0);
    assert(batch.edits != nullptr || batch.count == 0);
    assert(batch_is_ordered(batch));
    ChangeSet* changes = nullptr;
    ExecStatus status = prepare_changes(buffer, batch, &changes);
    if (status != STATUS_OK) {
        return (BufferBatchResult){ .status = status };
    }
    PieceBatch pieces = {
        .edits = batch.edits,
        .count = batch.count,
        .generation = buffer->open_gen,
    };
    bool rebuilt = false;
    status = piece_tree_rebuild(&buffer->pieces, &buffer->active_root, pieces, &rebuilt);
    if (status != STATUS_OK) {
        return (BufferBatchResult){ .status = status };
    }
    BufferBatchResult result = { 0 };
    if (rebuilt) {
        result = note_all(batch, changes);
    } else {
        result = apply_each(buffer, batch, changes);
    }
    ExecStatus composed = change_set_compose(buffer->open_changes, changes);
    if (result.status == STATUS_OK) {
        result.status = composed;
    }
    buffer->edit_rev += result.applied;
    return result;
}
