/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#include "buffer/undo.h"

#include "buffer/change.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

struct UndoNode {
    NodeId tree_root;
    u32 gen_id;
    u64 timestamp_ns;
    UndoId parent;
    UndoId first_child;
    UndoId last_child;
    UndoId prev_sibling;
    UndoId next_sibling;
    UndoId active_child;
    ChangeSet* changes;
    ByteBuffer* pre_selection;
    ByteBuffer* post_selection;
};

struct UndoTree {
    Allocator allocator;
    SlabPool* nodes;
    UndoId root;
    UndoId current;
    u32 group_count;
};

/**
 * return a mutable pointer to a live node slot in tree.
 *
 * @param tree non-null undo tree handle
 * @param node_id live node identifier
 * @return mutable node pointer
 */
[[nodiscard]] static UndoNode* get_node(UndoTree* tree, UndoId node_id) {
    return static_cast(UndoNode*, slab_get(tree->nodes, node_id.raw));
}

/**
 * return a read-only pointer to a live node slot in tree.
 *
 * @param tree non-null undo tree handle
 * @param node_id live node identifier
 * @return read-only node pointer
 */
[[nodiscard]] static const UndoNode* get_node_const(const UndoTree* tree, UndoId node_id) {
    return static_cast(const UndoNode*, slab_get_const(tree->nodes, node_id.raw));
}

/**
 * release heap payloads owned by an undo node.
 *
 * @param node non-null node whose owned buffers are freed
 */
static void free_node_fields(UndoNode* node) {
    change_set_destroy(node->changes);
    node->changes = nullptr;
    byte_buffer_destroy(node->pre_selection);
    node->pre_selection = nullptr;
    byte_buffer_destroy(node->post_selection);
    node->post_selection = nullptr;
}

/**
 * compute the edge distance from node_id up to the tree root.
 *
 * @param tree non-null undo tree handle
 * @param node_id live node identifier
 * @return number of parent links to root
 */
[[nodiscard]] static u32 node_depth(const UndoTree* tree, UndoId node_id) {
    u32 depth = 0;
    UndoId cursor = node_id;
    while (!undo_id_eq(cursor, tree->root)) {
        cursor = get_node_const(tree, cursor)->parent;
        assert(!undo_id_is_null(cursor));
        depth += 1U;
    }
    return depth;
}

/**
 * iteratively destroy a detached subtree rooted at sub_root.
 *
 * @param tree non-null undo tree handle
 * @param sub_root root of the detached subtree, or UNDO_NULL for a no-op
 */
static void free_subtree_detached(UndoTree* tree, UndoId sub_root) {
    if (undo_id_is_null(sub_root)) {
        return;
    }
    UndoNode* root_node = get_node(tree, sub_root);
    root_node->parent = UNDO_NULL;
    root_node->next_sibling = UNDO_NULL;
    UndoId cursor = sub_root;
    while (!undo_id_is_null(cursor)) {
        UndoNode* current_node = get_node(tree, cursor);
        if (!undo_id_is_null(current_node->first_child)) {
            cursor = current_node->first_child;
            continue;
        }
        UndoId next = current_node->next_sibling;
        UndoId parent = current_node->parent;
        if (!undo_id_is_null(parent)) {
            get_node(tree, parent)->first_child = next;
        }
        free_node_fields(current_node);
        slab_free(tree->nodes, cursor.raw);
        assert(tree->group_count > 0);
        tree->group_count -= 1U;
        cursor = !undo_id_is_null(next) ? next : parent;
    }
}

/**
 * unlink a leaf node from its parent sibling list and release its slot.
 *
 * @param tree non-null undo tree handle
 * @param leaf_id identifier of a live leaf node distinct from root
 */
static void detach_leaf(UndoTree* tree, UndoId leaf_id) {
    UndoNode* leaf = get_node(tree, leaf_id);
    assert(undo_id_is_null(leaf->first_child));
    UndoId parent_id = leaf->parent;
    assert(!undo_id_is_null(parent_id));
    UndoNode* parent = get_node(tree, parent_id);
    UndoId prev = leaf->prev_sibling;
    UndoId next = leaf->next_sibling;
    if (!undo_id_is_null(prev)) {
        get_node(tree, prev)->next_sibling = next;
    } else {
        parent->first_child = next;
    }
    if (!undo_id_is_null(next)) {
        get_node(tree, next)->prev_sibling = prev;
    } else {
        parent->last_child = prev;
    }
    if (undo_id_eq(parent->active_child, leaf_id)) {
        parent->active_child = parent->last_child;
    }
    free_node_fields(leaf);
    slab_free(tree->nodes, leaf_id.raw);
    assert(tree->group_count > 0);
    tree->group_count -= 1U;
}

/**
 * return the piece tree root captured by an undo node.
 *
 * @param node non-null undo node pointer
 * @return frozen piece tree root identifier
 */
[[nodiscard]] NodeId undo_node_tree_root(const UndoNode* node) {
    assert(node != nullptr);
    return node->tree_root;
}

/**
 * return the edit generation identifier assigned to an undo node.
 *
 * @param node non-null undo node pointer
 * @return generation identifier
 */
[[nodiscard]] u32 undo_node_gen_id(const UndoNode* node) {
    assert(node != nullptr);
    return node->gen_id;
}

/**
 * return the monotonic commit timestamp of an undo node in nanoseconds.
 *
 * @param node non-null undo node pointer
 * @return timestamp in nanoseconds
 */
[[nodiscard]] u64 undo_node_timestamp_ns(const UndoNode* node) {
    assert(node != nullptr);
    return node->timestamp_ns;
}

/**
 * return the parent identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return parent undo identifier, or UNDO_NULL for the root
 */
[[nodiscard]] UndoId undo_node_parent(const UndoNode* node) {
    assert(node != nullptr);
    return node->parent;
}

/**
 * return the first child identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return first child identifier, or UNDO_NULL for a leaf
 */
[[nodiscard]] UndoId undo_node_first_child(const UndoNode* node) {
    assert(node != nullptr);
    return node->first_child;
}

/**
 * return the last child identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return last child identifier, or UNDO_NULL for a leaf
 */
[[nodiscard]] UndoId undo_node_last_child(const UndoNode* node) {
    assert(node != nullptr);
    return node->last_child;
}

/**
 * return the previous sibling identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return previous sibling identifier, or UNDO_NULL when first
 */
[[nodiscard]] UndoId undo_node_prev_sibling(const UndoNode* node) {
    assert(node != nullptr);
    return node->prev_sibling;
}

/**
 * return the next sibling identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return next sibling identifier, or UNDO_NULL when last
 */
[[nodiscard]] UndoId undo_node_next_sibling(const UndoNode* node) {
    assert(node != nullptr);
    return node->next_sibling;
}

/**
 * return the preferred redo child identifier of an undo node.
 *
 * @param node non-null undo node pointer
 * @return active child identifier, or UNDO_NULL when absent
 */
[[nodiscard]] UndoId undo_node_active_child(const UndoNode* node) {
    assert(node != nullptr);
    return node->active_child;
}

/**
 * return a read-only pointer to the change set stored in an undo node.
 *
 * @param node non-null undo node pointer
 * @return change set describing the transition from parent to node
 */
[[nodiscard]] const ChangeSet* undo_node_changes(const UndoNode* node) {
    assert(node != nullptr);
    return node->changes;
}

/**
 * return a read-only view of the pre-edit selection snapshot stored in an undo node.
 *
 * @param node non-null undo node pointer
 * @return encoded selection slice captured before the edit
 */
[[nodiscard]] ByteSlice undo_node_pre_selection(const UndoNode* node) {
    assert(node != nullptr);
    return byte_buffer_slice(node->pre_selection);
}

/**
 * return a read-only view of the post-edit selection snapshot stored in an undo node.
 *
 * @param node non-null undo node pointer
 * @return encoded selection slice captured after the edit
 */
[[nodiscard]] ByteSlice undo_node_post_selection(const UndoNode* node) {
    assert(node != nullptr);
    return byte_buffer_slice(node->post_selection);
}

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
) {
    if (out_tree == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_tree = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    void* raw = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(UndoTree)), static_cast(u64, alignof(UndoTree)), &raw
    );
    if (status != STATUS_OK) {
        return status;
    }
    UndoTree* tree = static_cast(UndoTree*, raw);
    tree->allocator = allocator;

    status = slab_create(
        allocator, static_cast(u32, sizeof(UndoNode)), static_cast(u32, alignof(UndoNode)), 16,
        &tree->nodes
    );
    if (status != STATUS_OK) {
        undo_tree_destroy(tree);
        return status;
    }
    u32 root_raw = 0;
    status = slab_alloc(tree->nodes, &root_raw);
    if (status != STATUS_OK) {
        undo_tree_destroy(tree);
        return status;
    }
    UndoNode* root = static_cast(UndoNode*, slab_get(tree->nodes, root_raw));
    *root = (UndoNode){
        .tree_root = initial_root,
        .gen_id = 0,
        .timestamp_ns = 0,
    };
    status = change_set_create(allocator, &root->changes);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &root->pre_selection);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &root->post_selection);
    }
    if (status != STATUS_OK) {
        undo_tree_destroy(tree);
        return status;
    }
    tree->root = (UndoId){ .raw = root_raw };
    tree->current = tree->root;
    tree->group_count = 0;
    *out_tree = tree;
    return STATUS_OK;
}

/**
 * release an undo tree, all live node payloads, and backing slab storage.
 *
 * safely ignores a null tree pointer.
 *
 * @param tree handle to destroy, or null for a no-op
 */
void undo_tree_destroy(UndoTree* tree) {
    if (tree == nullptr) {
        return;
    }
    if (tree->nodes != nullptr) {
        u32 limit = slab_capacity(tree->nodes);
        for (u32 slot = 1; slot < limit; slot += 1U) {
            if (slab_is_live(tree->nodes, slot)) {
                free_node_fields(static_cast(UndoNode*, slab_get(tree->nodes, slot)));
            }
        }
        slab_destroy(tree->nodes);
        tree->nodes = nullptr;
    }
    Allocator allocator = tree->allocator;
    allocator_free(allocator, tree, static_cast(u64, sizeof(UndoTree)));
}

/**
 * return the current root node identifier of an undo tree.
 *
 * @param tree undo tree handle, or null
 * @return root identifier, or UNDO_NULL when tree is null
 */
[[nodiscard]] UndoId undo_tree_root(const UndoTree* tree) {
    if (tree == nullptr) {
        return UNDO_NULL;
    }
    return tree->root;
}

/**
 * return the active current node identifier of an undo tree.
 *
 * @param tree undo tree handle, or null
 * @return current identifier, or UNDO_NULL when tree is null
 */
[[nodiscard]] UndoId undo_tree_current(const UndoTree* tree) {
    if (tree == nullptr) {
        return UNDO_NULL;
    }
    return tree->current;
}

/**
 * return the number of non-root history groups retained in an undo tree.
 *
 * @param tree undo tree handle, or null
 * @return group count, or zero when tree is null
 */
[[nodiscard]] u32 undo_tree_group_count(const UndoTree* tree) {
    if (tree == nullptr) {
        return 0;
    }
    return tree->group_count;
}

/**
 * test whether node_id refers to a currently live node in the undo tree.
 *
 * @param tree undo tree handle, or null
 * @param node_id candidate node identifier
 * @return true when tree is non-null and node_id is live
 */
[[nodiscard]] bool undo_tree_is_live(const UndoTree* tree, UndoId node_id) {
    if (tree == nullptr) {
        return false;
    }
    return slab_is_live(tree->nodes, node_id.raw);
}

/**
 * return a read-only pointer to a live undo node.
 *
 * asserts that tree is non-null and node_id identifies a live slot.
 *
 * @param tree non-null undo tree handle
 * @param node_id identifier of a live node in tree
 * @return read-only pointer to the node
 */
[[nodiscard]] const UndoNode* undo_tree_get_const(const UndoTree* tree, UndoId node_id) {
    assert(tree != nullptr);
    return get_node_const(tree, node_id);
}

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
) {
    if (tree == nullptr || changes == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if ((pre_selection.ptr == nullptr && pre_selection.len != 0)
        || (post_selection.ptr == nullptr && post_selection.len != 0)) {
        return STATUS_ERR_INVALID;
    }

    ChangeSet* cloned_changes = nullptr;
    ByteBuffer* pre_copy = nullptr;
    ByteBuffer* post_copy = nullptr;

    ExecStatus status = change_set_clone(tree->allocator, changes, &cloned_changes);
    if (status == STATUS_OK) {
        status = byte_buffer_create(tree->allocator, pre_selection.len, &pre_copy);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(pre_copy, pre_selection);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(tree->allocator, post_selection.len, &post_copy);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(post_copy, post_selection);
    }
    u32 new_raw = 0;
    if (status == STATUS_OK) {
        status = slab_alloc(tree->nodes, &new_raw);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(post_copy);
        byte_buffer_destroy(pre_copy);
        change_set_destroy(cloned_changes);
        return status;
    }

    UndoId new_id = { .raw = new_raw };
    UndoId parent_id = tree->current;
    UndoNode* parent = get_node(tree, parent_id);
    UndoId prev_sibling = parent->last_child;

    UndoNode* node = get_node(tree, new_id);
    *node = (UndoNode){
        .tree_root = frozen_root,
        .gen_id = gen_id,
        .timestamp_ns = timestamp_ns,
        .parent = parent_id,
        .prev_sibling = prev_sibling,
        .changes = cloned_changes,
        .pre_selection = pre_copy,
        .post_selection = post_copy,
    };

    if (!undo_id_is_null(prev_sibling)) {
        get_node(tree, prev_sibling)->next_sibling = new_id;
    } else {
        parent->first_child = new_id;
    }
    parent->last_child = new_id;
    parent->active_child = new_id;
    tree->current = new_id;
    tree->group_count += 1U;
    if (out_id != nullptr) {
        *out_id = new_id;
    }
    return STATUS_OK;
}

/**
 * report whether the undo tree can step back from current toward root.
 *
 * @param tree non-null undo tree handle
 * @return true when current differs from root
 */
[[nodiscard]] bool undo_tree_can_undo(const UndoTree* tree) {
    assert(tree != nullptr);
    return !undo_id_eq(tree->current, tree->root);
}

/**
 * report whether the current node has an active redo branch.
 *
 * @param tree non-null undo tree handle
 * @return true when current has a non-null active child
 */
[[nodiscard]] bool undo_tree_can_redo(const UndoTree* tree) {
    assert(tree != nullptr);
    return !undo_id_is_null(get_node_const(tree, tree->current)->active_child);
}

/**
 * count direct child branches attached to node_id.
 *
 * @param tree non-null undo tree handle
 * @param node_id identifier of a live node
 * @return number of child nodes
 */
[[nodiscard]] u32 undo_tree_child_count(const UndoTree* tree, UndoId node_id) {
    assert(tree != nullptr);
    u32 count = 0;
    UndoId cursor = get_node_const(tree, node_id)->first_child;
    while (!undo_id_is_null(cursor)) {
        count += 1U;
        cursor = get_node_const(tree, cursor)->next_sibling;
    }
    return count;
}

/**
 * select which direct child of the current node redo will follow.
 *
 * @param tree non-null undo tree handle
 * @param child_ordinal zero-based child position in creation order
 * @return execution status; STATUS_OK on success or STATUS_ERR_NOT_FOUND if out of range
 */
[[nodiscard]] ExecStatus undo_tree_select_branch(UndoTree* tree, u32 child_ordinal) {
    assert(tree != nullptr);
    UndoNode* parent = get_node(tree, tree->current);
    UndoId cursor = parent->first_child;
    u32 index = 0;
    while (!undo_id_is_null(cursor)) {
        if (index == child_ordinal) {
            parent->active_child = cursor;
            return STATUS_OK;
        }
        index += 1U;
        cursor = get_node_const(tree, cursor)->next_sibling;
    }
    return STATUS_ERR_NOT_FOUND;
}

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
[[nodiscard]] ExecStatus undo_tree_navigate(UndoTree* tree, UndoId target, HeapBuf* out_steps) {
    assert(tree != nullptr);
    assert(out_steps != nullptr);
    assert(slab_is_live(tree->nodes, target.raw));
    out_steps->len = 0;
    if (undo_id_eq(tree->current, target)) {
        return STATUS_OK;
    }

    u32 depth_current = node_depth(tree, tree->current);
    u32 depth_target = node_depth(tree, target);
    UndoId walk_current = tree->current;
    UndoId walk_target = target;
    while (depth_current > depth_target) {
        walk_current = get_node_const(tree, walk_current)->parent;
        depth_current -= 1U;
    }
    while (depth_target > depth_current) {
        walk_target = get_node_const(tree, walk_target)->parent;
        depth_target -= 1U;
    }
    while (!undo_id_eq(walk_current, walk_target)) {
        walk_current = get_node_const(tree, walk_current)->parent;
        walk_target = get_node_const(tree, walk_target)->parent;
    }
    UndoId ancestor = walk_current;

    UndoId cursor = tree->current;
    while (!undo_id_eq(cursor, ancestor)) {
        UndoStep step = { .node_id = cursor, .is_inverse = true };
        ExecStatus status = heap_buf_append(out_steps, &step, static_cast(u64, sizeof(UndoStep)));
        if (status != STATUS_OK) {
            out_steps->len = 0;
            return status;
        }
        cursor = get_node_const(tree, cursor)->parent;
    }

    u64 down_start = out_steps->len / static_cast(u64, sizeof(UndoStep));
    cursor = target;
    while (!undo_id_eq(cursor, ancestor)) {
        UndoStep step = { .node_id = cursor, .is_inverse = false };
        ExecStatus status = heap_buf_append(out_steps, &step, static_cast(u64, sizeof(UndoStep)));
        if (status != STATUS_OK) {
            out_steps->len = 0;
            return status;
        }
        cursor = get_node_const(tree, cursor)->parent;
    }

    u64 total_steps = out_steps->len / static_cast(u64, sizeof(UndoStep));
    UndoStep* steps = reinterpret_cast(UndoStep*, out_steps->data);
    u64 low = down_start;
    u64 high = total_steps;
    while (low + 1ULL < high) {
        high -= 1ULL;
        UndoStep temp = steps[low];
        steps[low] = steps[high];
        steps[high] = temp;
        low += 1ULL;
    }

    cursor = target;
    while (!undo_id_eq(cursor, ancestor)) {
        UndoId parent_id = get_node_const(tree, cursor)->parent;
        get_node(tree, parent_id)->active_child = cursor;
        cursor = parent_id;
    }

    tree->current = target;
    return STATUS_OK;
}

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
) {
    assert(tree != nullptr);
    assert(steps != nullptr || step_count == 0);
    u64 current = offset;
    for (u64 index = 0; index < step_count; index += 1) {
        const UndoNode* node = get_node_const(tree, steps[index].node_id);
        if (steps[index].is_inverse) {
            current = change_map_pos_inverse(node->changes, current, assoc);
        } else {
            current = change_map_pos(node->changes, current, assoc);
        }
    }
    return current;
}

/**
 * evict oldest or off-path history groups until at most max_groups remain.
 *
 * @param tree non-null undo tree handle
 * @param max_groups maximum number of non-root groups to retain
 */
void undo_tree_prune(UndoTree* tree, u32 max_groups) {
    assert(tree != nullptr);
    while (tree->group_count > max_groups) {
        if (!undo_id_eq(tree->current, tree->root)) {
            UndoId keep = tree->current;
            while (!undo_id_eq(get_node_const(tree, keep)->parent, tree->root)) {
                keep = get_node_const(tree, keep)->parent;
            }
            UndoNode* old_root = get_node(tree, tree->root);
            UndoId child = old_root->first_child;
            while (!undo_id_is_null(child)) {
                UndoId next = get_node_const(tree, child)->next_sibling;
                if (!undo_id_eq(child, keep)) {
                    free_subtree_detached(tree, child);
                }
                child = next;
            }
            free_node_fields(old_root);
            slab_free(tree->nodes, tree->root.raw);
            assert(tree->group_count > 0);
            tree->group_count -= 1U;

            UndoNode* new_root = get_node(tree, keep);
            new_root->parent = UNDO_NULL;
            new_root->prev_sibling = UNDO_NULL;
            new_root->next_sibling = UNDO_NULL;
            change_set_clear(new_root->changes);
            byte_buffer_clear(new_root->pre_selection);
            tree->root = keep;
        } else {
            UndoId oldest_leaf = UNDO_NULL;
            u32 oldest_gen = UINT32_MAX;
            u32 limit = slab_capacity(tree->nodes);
            for (u32 slot = 1; slot < limit; slot += 1U) {
                if (!slab_is_live(tree->nodes, slot)) {
                    continue;
                }
                UndoId candidate = { .raw = slot };
                if (undo_id_eq(candidate, tree->root)) {
                    continue;
                }
                const UndoNode* cand_node = get_node_const(tree, candidate);
                if (undo_id_is_null(cand_node->first_child) && cand_node->gen_id <= oldest_gen) {
                    oldest_gen = cand_node->gen_id;
                    oldest_leaf = candidate;
                }
            }
            assert(!undo_id_is_null(oldest_leaf));
            detach_leaf(tree, oldest_leaf);
        }
    }
}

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
) {
    assert(tree != nullptr);
    assert(out_roots != nullptr);
    out_roots->len = 0;
    ExecStatus status = heap_buf_append(out_roots, &extra_root, static_cast(u64, sizeof(NodeId)));
    if (status != STATUS_OK) {
        return status;
    }
    u32 limit = slab_capacity(tree->nodes);
    for (u32 slot = 1; slot < limit; slot += 1U) {
        if (slab_is_live(tree->nodes, slot)) {
            NodeId root = get_node_const(tree, (UndoId){ .raw = slot })->tree_root;
            status = heap_buf_append(out_roots, &root, static_cast(u64, sizeof(NodeId)));
            if (status != STATUS_OK) {
                return status;
            }
        }
    }
    return STATUS_OK;
}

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
) {
    assert(tree != nullptr);
    assert(remapped_roots != nullptr);
    if (out_extra_root != nullptr) {
        *out_extra_root = remapped_roots[0];
    }
    u64 index = 1;
    u32 limit = slab_capacity(tree->nodes);
    for (u32 slot = 1; slot < limit; slot += 1U) {
        if (slab_is_live(tree->nodes, slot)) {
            get_node(tree, (UndoId){ .raw = slot })->tree_root = remapped_roots[index];
            index += 1;
        }
    }
}
