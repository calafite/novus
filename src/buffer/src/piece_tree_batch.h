/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/buffer.h"
#include "core/types.h"
#include "piece_tree_internal.h"

typedef struct {
    const BufferReplaceSpec* edits;
    u64 count;
    u32 generation;
} PieceBatch;

/**
 * apply a whole batch by flattening the tree, merging the edits, and building one balanced tree.
 *
 * declines, leaving the tree untouched, when per-edit path copying is expected to be cheaper or
 * when any edit would need codepoint snapping, clamping, or more than one piece of text. an
 * applied edit therefore replaces exactly its requested span. failure leaves the tree untouched.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param batch ordered disjoint edits in pre-batch coordinates and the open generation
 * @param out_applied non-null output set true only when every edit was applied
 * @return execution status; STATUS_OK on success or decline, or an allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_rebuild(
    PieceTree* tree,
    NodeId* root,
    PieceBatch batch,
    bool* out_applied
);
