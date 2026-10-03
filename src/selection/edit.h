#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"

#include <stdint.h>

typedef enum : uint8_t {
    SEL_EDIT_REPLACE = 0,
    SEL_EDIT_INSERT_BEFORE = 1,
    SEL_EDIT_INSERT_AFTER = 2,
} SelEditKind;

typedef enum : uint8_t {
    SEL_LAND_COVER = 0,
    SEL_LAND_BEFORE = 1,
    SEL_LAND_AFTER = 2,
    SEL_LAND_KEEP = 3,
} SelLanding;

typedef struct {
    SelEditKind kind;
    SelLanding landing;
} SelEditSpec;

/*
 * REPLACE swaps each selection's range for its text (empty text deletes). INSERT_BEFORE and
 * INSERT_AFTER insert the text at the range start or end and leave the range's bytes alone.
 *
 * Landing of the resulting selection: COVER spans the inserted text and keeps the direction
 * (zero-width when the text is empty); BEFORE and AFTER collapse to a point before or after the
 * inserted text; KEEP re-selects the original range, shifted (same as COVER for REPLACE).
 *
 * Text i comes from texts[i] when text_count equals the selection count, from texts[0] for
 * every selection when text_count is 1, and is empty when text_count is 0.
 *
 * Preconditions: the set is normalized, its endpoints are codepoint boundaries, and a buffer edit
 * group is open. Selections are applied in ascending order with a running delta, so the whole
 * sweep costs O(k log n); the set is updated in place and re-normalized (zero-width results that
 * coincide merge). If out_changes is given it receives the sweep's change set in pre-sweep
 * coordinates. On error the open group and the set are left partially updated.
 */
[[nodiscard]] ExecStatus sel_edit_sweep(
    Buffer* buf,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count,
    ChangeSet* out_changes
);

/*
 * One undo group around a sweep: the pre-edit set is stored as the node's pre selection and the
 * updated set as its post selection. When no byte changes, no node is created and out_undo_id
 * is the unchanged current id.
 */
[[nodiscard]] ExecStatus sel_edit_apply(
    Buffer* buf,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count,
    UndoId* out_undo_id
);
