/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/change.h"
#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct UndoTree UndoTree;
typedef struct UndoNode UndoNode;

typedef struct {
    u32 raw;
} UndoId;

constexpr UndoId UNDO_NULL = { .raw = 0 };

/**
 * return true when an undo node identifier equals the null sentinel.
 *
 * @param node_id undo identifier to inspect
 * @return true when raw value is zero
 */
[[nodiscard]] static inline bool undo_id_is_null(UndoId node_id) {
    return node_id.raw == 0;
}

/**
 * compare two undo node identifiers for equality.
 *
 * @param left first undo identifier
 * @param right second undo identifier
 * @return true when both identifiers share the same raw value
 */
[[nodiscard]] static inline bool undo_id_eq(UndoId left, UndoId right) {
    return left.raw == right.raw;
}

typedef struct UndoStep {
    UndoId node_id;
    bool is_inverse;
} UndoStep;

/**
 * return the piece tree root captured by an undo node.
 *
 * @param node non-null undo node pointer
 * @return frozen piece tree root identifier
 */
[[nodiscard]] NodeId undo_node_tree_root(const UndoNode* node);

/**
 * return the edit generation identifier assigned to an undo node.
 *
 * @param node non-null undo node pointer
 * @return generation identifier
 */
[[nodiscard]] u32 undo_node_gen_id(const UndoNode* node);

/**
 * return the monotonic commit timestamp of an undo node in nanoseconds.
 *
 * @param node non-null undo node pointer
 * @return timestamp in nanoseconds
 */
[[nodiscard]] u64 undo_node_timestamp_ns(const UndoNode* node);

/**
 * return the parent identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return parent undo identifier, or UNDO_NULL for the root
 */
[[nodiscard]] UndoId undo_node_parent(const UndoNode* node);

/**
 * return the first child identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return first child identifier, or UNDO_NULL for a leaf
 */
[[nodiscard]] UndoId undo_node_first_child(const UndoNode* node);

/**
 * return the last child identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return last child identifier, or UNDO_NULL for a leaf
 */
[[nodiscard]] UndoId undo_node_last_child(const UndoNode* node);

/**
 * return the previous sibling identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return previous sibling identifier, or UNDO_NULL when first
 */
[[nodiscard]] UndoId undo_node_prev_sibling(const UndoNode* node);

/**
 * return the next sibling identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return next sibling identifier, or UNDO_NULL when last
 */
[[nodiscard]] UndoId undo_node_next_sibling(const UndoNode* node);

/**
 * return the preferred redo child identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return active child identifier, or UNDO_NULL when absent
 */
[[nodiscard]] UndoId undo_node_active_child(const UndoNode* node);

/**
 * return a read-only pointer to the change set stored in an undo node.
 *
 * @param node non-null undo node pointer
 * @return change set describing the transition from parent to node
 */
[[nodiscard]] const ChangeSet* undo_node_changes(const UndoNode* node);

/**
 * return a read-only view of the pre-edit selection snapshot stored in an undo node.
 *
 * @param node non-null undo node pointer
 * @return encoded selection slice captured before the edit
 */
[[nodiscard]] ByteSlice undo_node_pre_selection(const UndoNode* node);

/**
 * return a read-only view of the post-edit selection snapshot stored in an undo node.
 *
 * @param node non-null undo node pointer
 * @return encoded selection slice captured after the edit
 */
[[nodiscard]] ByteSlice undo_node_post_selection(const UndoNode* node);

/**
 * allocate an undo tree containing a single root node referencing initial_root.
 *
 * leaves out_tree set to null on error.
 *
 * @param allocator valid allocator owning the tree handle, slab pool, and node payloads
 * @param initial_root piece tree root identifier representing the initial document state
 * @param out_tree non-null output receiving the created undo tree handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on capacity overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus undo_tree_create(
    Allocator allocator,
    NodeId initial_root,
    UndoTree** out_tree
);

/**
 * release an undo tree, all live node payloads, and backing slab storage.
 *
 * safely ignores a null tree pointer.
 *
 * @param tree handle to destroy, or null for a no-op
 */
void undo_tree_destroy(UndoTree* tree);

/**
 * return the current root node identifier of an undo tree.
 *
 * @param tree undo tree handle, or null
 * @return root identifier, or UNDO_NULL when tree is null
 */
[[nodiscard]] UndoId undo_tree_root(const UndoTree* tree);

/**
 * return the active current node identifier of an undo tree.
 *
 * @param tree undo tree handle, or null
 * @return current identifier, or UNDO_NULL when tree is null
 */
[[nodiscard]] UndoId undo_tree_current(const UndoTree* tree);

/**
 * return the number of non-root history groups retained in an undo tree.
 *
 * @param tree undo tree handle, or null
 * @return group count, or zero when tree is null
 */
[[nodiscard]] u32 undo_tree_group_count(const UndoTree* tree);

/**
 * test whether node_id refers to a currently live node in the undo tree.
 *
 * @param tree undo tree handle, or null
 * @param node_id candidate node identifier
 * @return true when tree is non-null and node_id is live
 */
[[nodiscard]] bool undo_tree_is_live(const UndoTree* tree, UndoId node_id);

/**
 * return a read-only pointer to a live undo node.
 *
 * asserts that tree is non-null and node_id identifies a live slot.
 *
 * @param tree non-null undo tree handle
 * @param node_id identifier of a live node in tree
 * @return read-only pointer to the node
 */
[[nodiscard]] const UndoNode* undo_tree_get_const(const UndoTree* tree, UndoId node_id);

/**
 * append a new child node under the current node and advance current to it.
 *
 * clones changes and copies both selection snapshots into tree-owned storage.
 *
 * @param tree non-null undo tree handle
 * @param frozen_root piece tree root representing the post-edit document state
 * @param gen_id edit generation identifier
 * @param timestamp_ns monotonic timestamp in nanoseconds
 * @param changes non-null change set describing the committed edit group
 * @param pre_selection encoded selection snapshot before the edit group
 * @param post_selection encoded selection snapshot after the edit group
 * @param out_id optional output receiving the new node identifier
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on capacity overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus undo_tree_commit(
    UndoTree* tree,
    NodeId frozen_root,
    u32 gen_id,
    u64 timestamp_ns,
    const ChangeSet* changes,
    ByteSlice pre_selection,
    ByteSlice post_selection,
    UndoId* out_id
);

/**
 * report whether the undo tree can step back from current toward root.
 *
 * @param tree non-null undo tree handle
 * @return true when current differs from root
 */
[[nodiscard]] bool undo_tree_can_undo(const UndoTree* tree);

/**
 * report whether the current node has an active redo branch.
 *
 * @param tree non-null undo tree handle
 * @return true when current has a non-null active child
 */
[[nodiscard]] bool undo_tree_can_redo(const UndoTree* tree);

/**
 * count direct child branches attached to node_id.
 *
 * @param tree non-null undo tree handle
 * @param node_id identifier of a live node
 * @return number of child nodes
 */
[[nodiscard]] u32 undo_tree_child_count(const UndoTree* tree, UndoId node_id);

/**
 * select which direct child of the current node redo will follow.
 *
 * @param tree non-null undo tree handle
 * @param child_ordinal zero-based child position in creation order
 * @return execution status; STATUS_OK on success or STATUS_ERR_NOT_FOUND if out of range
 */
[[nodiscard]] ExecStatus undo_tree_select_branch(UndoTree* tree, u32 child_ordinal);

/**
 * move current to target and emit the ordered undo and redo step sequence into out_steps.
 *
 * updates active child links along the descending path from the lowest common ancestor.
 *
 * @param tree non-null undo tree handle
 * @param target live destination node identifier
 * @param out_steps non-null buffer receiving UndoStep elements
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus undo_tree_navigate(UndoTree* tree, UndoId target, HeapBuf* out_steps);

/**
 * map a byte offset sequentially through a slice of undo and redo steps.
 *
 * @param tree non-null undo tree handle owning the referenced nodes
 * @param steps step sequence to traverse
 * @param step_count number of entries in steps
 * @param offset starting byte offset
 * @param assoc side bias applied at edit boundaries
 * @return mapped byte offset after all steps
 */
[[nodiscard]] u64 undo_steps_map_pos(
    const UndoTree* tree,
    const UndoStep* steps,
    u64 step_count,
    u64 offset,
    PosAssoc assoc
);

/**
 * evict oldest or off-path history groups until at most max_groups remain.
 *
 * @param tree non-null undo tree handle
 * @param max_groups maximum number of non-root groups to retain
 */
void undo_tree_prune(UndoTree* tree, u32 max_groups);

/**
 * collect extra_root followed by every live undo node piece tree root into out_roots.
 *
 * @param tree non-null undo tree handle
 * @param extra_root additional root identifier placed at index zero
 * @param out_roots non-null buffer receiving NodeId values
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus undo_tree_collect_piece_roots(
    const UndoTree* tree,
    NodeId extra_root,
    HeapBuf* out_roots
);

/**
 * write compacted piece tree root identifiers back into the undo tree and out_extra_root.
 *
 * @param tree non-null undo tree handle
 * @param remapped_roots non-null array matching the order produced by
 * undo_tree_collect_piece_roots
 * @param out_extra_root optional output receiving remapped_roots[0]
 */
void undo_tree_apply_remapped_roots(
    UndoTree* tree,
    const NodeId* remapped_roots,
    NodeId* out_extra_root
);
