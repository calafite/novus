/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/change.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct {
    uint32_t raw;
} UndoId;

constexpr UndoId UNDO_NULL = { .raw = 0 };

static inline bool undo_id_is_null(UndoId id) {
    return id.raw == 0;
}

static inline bool undo_id_eq(UndoId a, UndoId b) {
    return a.raw == b.raw;
}

typedef struct {
    NodeId tree_root;
    uint32_t gen_id;
    uint64_t timestamp_ns;
    UndoId parent;
    UndoId first_child;
    UndoId last_child;
    UndoId prev_sibling;
    UndoId next_sibling;
    UndoId active_child;
    ChangeSet changes;
    HeapBuf pre_sel;
    HeapBuf post_sel;
} UndoNode;

typedef struct {
    SlabPool* nodes;
    UndoId root;
    UndoId current;
    uint32_t group_count;
} UndoTree;

typedef struct UndoStep {
    UndoId node_id;
    bool is_inverse;
} UndoStep;

[[nodiscard]] ExecStatus undo_tree_init(UndoTree* ut, NodeId initial_tree_root);
void undo_tree_destroy(UndoTree* ut);
const UndoNode* undo_tree_get_const(const UndoTree* ut, UndoId id);
[[nodiscard]] ExecStatus undo_tree_commit(
    UndoTree* ut,
    NodeId frozen_root,
    uint32_t gen_id,
    uint64_t timestamp_ns,
    const ChangeSet* changes,
    ByteSlice pre_sel,
    ByteSlice post_sel,
    UndoId* out_id
);
bool undo_tree_can_undo(const UndoTree* ut);
bool undo_tree_can_redo(const UndoTree* ut);
uint32_t undo_tree_child_count(const UndoTree* ut, UndoId id);
[[nodiscard]] ExecStatus undo_tree_select_branch(UndoTree* ut, uint32_t child_ordinal);
[[nodiscard]] ExecStatus undo_tree_navigate(UndoTree* ut, UndoId target, HeapBuf* out_steps);
uint64_t undo_steps_map_pos(
    const UndoTree* ut,
    const UndoStep* steps,
    uint64_t step_count,
    uint64_t pos,
    PosAssoc assoc
);
void undo_tree_prune(UndoTree* ut, uint32_t max_groups);
[[nodiscard]] ExecStatus undo_tree_collect_piece_roots(
    const UndoTree* ut,
    NodeId extra_root,
    HeapBuf* out_roots
);
void undo_tree_apply_remapped_roots(
    UndoTree* ut,
    const NodeId* remapped_roots,
    NodeId* out_extra_root
);
