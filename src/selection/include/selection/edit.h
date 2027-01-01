/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2027-01-01
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"

typedef enum : u8 {
    SEL_EDIT_REPLACE = 0,
    SEL_EDIT_INSERT_BEFORE = 1,
    SEL_EDIT_INSERT_AFTER = 2,
} SelEditKind;

typedef enum : u8 {
    SEL_LAND_COVER = 0,
    SEL_LAND_BEFORE = 1,
    SEL_LAND_AFTER = 2,
    SEL_LAND_KEEP = 3,
} SelLanding;

typedef struct {
    SelEditKind kind;
    SelLanding landing;
} SelEditSpec;

typedef struct {
    const ByteSlice* items;
    u64 count;
} SelEditTexts;

/**
 * apply an edit specification across every selection inside an open undo group.
 *
 * replace swaps each range for its text, while insert-before and insert-after leave original
 * bytes intact. text i comes from texts.items[i] when texts.count equals the selection count,
 * from texts.items[0] when texts.count is 1, and is empty when texts.count is 0. when the sweep
 * stops early, every selection still follows the edits that were made.
 *
 * @param buffer non-null buffer with an open edit group
 * @param set non-null normalized selection set updated and re-normalized in place
 * @param spec edit operation and resulting selection landing policy
 * @param texts replacement text slices for the sweep
 * @param out_changes optional output receiving recorded changes in pre-sweep coordinates
 * @return execution status; STATUS_OK on success or buffer/normalization failure
 */
[[nodiscard]] ExecStatus sel_edit_sweep(
    Buffer* buffer,
    SelectionSet* set,
    SelEditSpec spec,
    SelEditTexts texts,
    ChangeSet* out_changes
);

/**
 * wrap a selection edit sweep in a single buffer undo group.
 *
 * records pre-edit and post-edit selection snapshots on the undo node. when no bytes change,
 * no node is created and out_undo_id receives the unchanged current id. on error the text and the
 * set are left unchanged and no edit group stays open.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null normalized selection set updated in place
 * @param spec edit operation and resulting selection landing policy
 * @param texts replacement text slices for the sweep
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success or encode/buffer/sweep failure
 */
[[nodiscard]] ExecStatus sel_edit_apply(
    Buffer* buffer,
    SelectionSet* set,
    SelEditSpec spec,
    SelEditTexts texts,
    UndoId* out_undo_id
);
