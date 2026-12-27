/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#include "buffer/undo.h"

#include "buffer/change.h"
#include "core/allocator.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

static UndoNode* get_node(UndoTree* ut, UndoId id) {
    return (UndoNode*)slab_get(ut->nodes, id.raw);
}

static const UndoNode* get_node_const(const UndoTree* ut, UndoId id) {
    return (const UndoNode*)slab_get_const(ut->nodes, id.raw);
}

static void free_node_fields(UndoNode* n) {
    change_set_destroy(&n->changes);
    heap_buf_destroy(&n->pre_sel);
    heap_buf_destroy(&n->post_sel);
}

static uint32_t node_depth(const UndoTree* ut, UndoId id) {
    uint32_t d = 0;
    UndoId cur = id;
    while (!undo_id_eq(cur, ut->root)) {
        cur = get_node_const(ut, cur)->parent;
        assert(!undo_id_is_null(cur));
        d += 1U;
    }
    return d;
}

static void free_subtree_detached(UndoTree* ut, UndoId sub_root) {
    if (undo_id_is_null(sub_root)) {
        return;
    }
    UndoNode* root_n = get_node(ut, sub_root);
    root_n->parent = UNDO_NULL;
    root_n->next_sibling = UNDO_NULL;
    UndoId cur = sub_root;
    while (!undo_id_is_null(cur)) {
        UndoNode* cn = get_node(ut, cur);
        if (!undo_id_is_null(cn->first_child)) {
            cur = cn->first_child;
            continue;
        }
        UndoId next = cn->next_sibling;
        UndoId parent = cn->parent;
        if (!undo_id_is_null(parent)) {
            get_node(ut, parent)->first_child = next;
        }
        free_node_fields(cn);
        slab_free(ut->nodes, cur.raw);
        assert(ut->group_count > 0);
        ut->group_count -= 1U;
        cur = !undo_id_is_null(next) ? next : parent;
    }
}

static void detach_leaf(UndoTree* ut, UndoId leaf_id) {
    UndoNode* leaf = get_node(ut, leaf_id);
    assert(undo_id_is_null(leaf->first_child));
    UndoId parent_id = leaf->parent;
    assert(!undo_id_is_null(parent_id));
    UndoNode* parent = get_node(ut, parent_id);
    UndoId prev = leaf->prev_sibling;
    UndoId next = leaf->next_sibling;
    if (!undo_id_is_null(prev)) {
        get_node(ut, prev)->next_sibling = next;
    } else {
        parent->first_child = next;
    }
    if (!undo_id_is_null(next)) {
        get_node(ut, next)->prev_sibling = prev;
    } else {
        parent->last_child = prev;
    }
    if (undo_id_eq(parent->active_child, leaf_id)) {
        parent->active_child = parent->last_child;
    }
    free_node_fields(leaf);
    slab_free(ut->nodes, leaf_id.raw);
    assert(ut->group_count > 0);
    ut->group_count -= 1U;
}

[[nodiscard]] ExecStatus undo_tree_init(UndoTree* ut, NodeId initial_tree_root) {
    assert(ut != nullptr);
    *ut = (UndoTree){ 0 };
    ExecStatus st = slab_create(
        allocator_heap(), (uint32_t)sizeof(UndoNode), (uint32_t)alignof(UndoNode), 16, &ut->nodes
    );
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t root_raw = 0;
    st = slab_alloc(ut->nodes, &root_raw);
    if (st != STATUS_OK) {
        slab_destroy(ut->nodes);
        ut->nodes = nullptr;
        return st;
    }
    UndoNode* root = (UndoNode*)slab_get(ut->nodes, root_raw);
    *root = (UndoNode){
        .tree_root = initial_tree_root,
        .gen_id = 0,
        .timestamp_ns = 0,
    };
    change_set_init(&root->changes);
    heap_buf_init(&root->pre_sel);
    heap_buf_init(&root->post_sel);
    ut->root = (UndoId){ .raw = root_raw };
    ut->current = ut->root;
    ut->group_count = 0;
    return STATUS_OK;
}

void undo_tree_destroy(UndoTree* ut) {
    assert(ut != nullptr);
    uint32_t limit = slab_capacity(ut->nodes);
    for (uint32_t i = 1; i < limit; i += 1) {
        if (slab_is_live(ut->nodes, i)) {
            UndoNode* n = (UndoNode*)slab_get(ut->nodes, i);
            free_node_fields(n);
        }
    }
    slab_destroy(ut->nodes);
    *ut = (UndoTree){ 0 };
}

const UndoNode* undo_tree_get_const(const UndoTree* ut, UndoId id) {
    assert(ut != nullptr);
    return get_node_const(ut, id);
}

[[nodiscard]] ExecStatus undo_tree_commit(
    UndoTree* ut,
    NodeId frozen_root,
    uint32_t gen_id,
    uint64_t timestamp_ns,
    const ChangeSet* changes,
    ByteSlice pre_sel,
    ByteSlice post_sel,
    UndoId* out_id
) {
    assert(ut != nullptr);
    assert(changes != nullptr);
    assert(pre_sel.ptr != nullptr || pre_sel.len == 0);
    assert(post_sel.ptr != nullptr || post_sel.len == 0);

    ChangeSet cloned_cs = { 0 };
    HeapBuf pre_copy = { 0 };
    HeapBuf post_copy = { 0 };
    change_set_init(&cloned_cs);
    heap_buf_init(&pre_copy);
    heap_buf_init(&post_copy);

    ExecStatus st = change_set_clone(changes, &cloned_cs);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = heap_buf_append(&pre_copy, pre_sel.ptr, pre_sel.len);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = heap_buf_append(&post_copy, post_sel.ptr, post_sel.len);
    if (st != STATUS_OK) {
        goto fail;
    }

    uint32_t new_raw = 0;
    st = slab_alloc(ut->nodes, &new_raw);
    if (st != STATUS_OK) {
        goto fail;
    }

    UndoId new_id = { .raw = new_raw };
    UndoId parent_id = ut->current;
    UndoNode* parent = get_node(ut, parent_id);
    UndoId prev_sib = parent->last_child;

    UndoNode* node = get_node(ut, new_id);
    *node = (UndoNode){
        .tree_root = frozen_root,
        .gen_id = gen_id,
        .timestamp_ns = timestamp_ns,
        .parent = parent_id,
        .prev_sibling = prev_sib,
        .changes = cloned_cs,
        .pre_sel = pre_copy,
        .post_sel = post_copy,
    };

    if (!undo_id_is_null(prev_sib)) {
        get_node(ut, prev_sib)->next_sibling = new_id;
    } else {
        parent->first_child = new_id;
    }
    parent->last_child = new_id;
    parent->active_child = new_id;
    ut->current = new_id;
    ut->group_count += 1U;
    if (out_id != nullptr) {
        *out_id = new_id;
    }
    return STATUS_OK;

fail:
    heap_buf_destroy(&post_copy);
    heap_buf_destroy(&pre_copy);
    change_set_destroy(&cloned_cs);
    return st;
}

bool undo_tree_can_undo(const UndoTree* ut) {
    assert(ut != nullptr);
    return !undo_id_eq(ut->current, ut->root);
}

bool undo_tree_can_redo(const UndoTree* ut) {
    assert(ut != nullptr);
    return !undo_id_is_null(get_node_const(ut, ut->current)->active_child);
}

uint32_t undo_tree_child_count(const UndoTree* ut, UndoId id) {
    assert(ut != nullptr);
    uint32_t count = 0;
    UndoId cur = get_node_const(ut, id)->first_child;
    while (!undo_id_is_null(cur)) {
        count += 1U;
        cur = get_node_const(ut, cur)->next_sibling;
    }
    return count;
}

[[nodiscard]] ExecStatus undo_tree_select_branch(UndoTree* ut, uint32_t child_ordinal) {
    assert(ut != nullptr);
    UndoNode* parent = get_node(ut, ut->current);
    UndoId cur = parent->first_child;
    uint32_t idx = 0;
    while (!undo_id_is_null(cur)) {
        if (idx == child_ordinal) {
            parent->active_child = cur;
            return STATUS_OK;
        }
        idx += 1U;
        cur = get_node_const(ut, cur)->next_sibling;
    }
    return STATUS_ERR_NOT_FOUND;
}

[[nodiscard]] ExecStatus undo_tree_navigate(UndoTree* ut, UndoId target, HeapBuf* out_steps) {
    assert(ut != nullptr);
    assert(out_steps != nullptr);
    assert(slab_is_live(ut->nodes, target.raw));
    out_steps->len = 0;
    if (undo_id_eq(ut->current, target)) {
        return STATUS_OK;
    }

    uint32_t da = node_depth(ut, ut->current);
    uint32_t db = node_depth(ut, target);
    UndoId a = ut->current;
    UndoId b = target;
    while (da > db) {
        a = get_node_const(ut, a)->parent;
        da -= 1U;
    }
    while (db > da) {
        b = get_node_const(ut, b)->parent;
        db -= 1U;
    }
    while (!undo_id_eq(a, b)) {
        a = get_node_const(ut, a)->parent;
        b = get_node_const(ut, b)->parent;
    }
    UndoId lca = a;

    UndoId cur = ut->current;
    while (!undo_id_eq(cur, lca)) {
        UndoStep step = { .node_id = cur, .is_inverse = true };
        ExecStatus st = heap_buf_append(out_steps, &step, (uint64_t)sizeof(UndoStep));
        if (st != STATUS_OK) {
            out_steps->len = 0;
            return st;
        }
        cur = get_node_const(ut, cur)->parent;
    }

    uint64_t down_start = out_steps->len / (uint64_t)sizeof(UndoStep);
    cur = target;
    while (!undo_id_eq(cur, lca)) {
        UndoStep step = { .node_id = cur, .is_inverse = false };
        ExecStatus st = heap_buf_append(out_steps, &step, (uint64_t)sizeof(UndoStep));
        if (st != STATUS_OK) {
            out_steps->len = 0;
            return st;
        }
        cur = get_node_const(ut, cur)->parent;
    }

    uint64_t total_steps = out_steps->len / (uint64_t)sizeof(UndoStep);
    UndoStep* steps = (UndoStep*)out_steps->data;
    uint64_t lo = down_start;
    uint64_t hi = total_steps;
    while (lo + 1ULL < hi) {
        hi -= 1ULL;
        UndoStep tmp = steps[lo];
        steps[lo] = steps[hi];
        steps[hi] = tmp;
        lo += 1ULL;
    }

    cur = target;
    while (!undo_id_eq(cur, lca)) {
        UndoId parent_id = get_node_const(ut, cur)->parent;
        get_node(ut, parent_id)->active_child = cur;
        cur = parent_id;
    }

    ut->current = target;
    return STATUS_OK;
}

uint64_t undo_steps_map_pos(
    const UndoTree* ut,
    const UndoStep* steps,
    uint64_t step_count,
    uint64_t pos,
    PosAssoc assoc
) {
    assert(ut != nullptr);
    assert(steps != nullptr || step_count == 0);
    uint64_t cur = pos;
    for (uint64_t i = 0; i < step_count; i += 1) {
        const UndoNode* n = get_node_const(ut, steps[i].node_id);
        if (steps[i].is_inverse) {
            cur = change_map_pos_inverse(&n->changes, cur, assoc);
        } else {
            cur = change_map_pos(&n->changes, cur, assoc);
        }
    }
    return cur;
}

void undo_tree_prune(UndoTree* ut, uint32_t max_groups) {
    assert(ut != nullptr);
    while (ut->group_count > max_groups) {
        if (!undo_id_eq(ut->current, ut->root)) {
            UndoId keep = ut->current;
            while (!undo_id_eq(get_node_const(ut, keep)->parent, ut->root)) {
                keep = get_node_const(ut, keep)->parent;
            }
            UndoNode* old_root = get_node(ut, ut->root);
            UndoId child = old_root->first_child;
            while (!undo_id_is_null(child)) {
                UndoId next = get_node_const(ut, child)->next_sibling;
                if (!undo_id_eq(child, keep)) {
                    free_subtree_detached(ut, child);
                }
                child = next;
            }
            free_node_fields(old_root);
            slab_free(ut->nodes, ut->root.raw);
            assert(ut->group_count > 0);
            ut->group_count -= 1U;

            UndoNode* new_root = get_node(ut, keep);
            new_root->parent = UNDO_NULL;
            new_root->prev_sibling = UNDO_NULL;
            new_root->next_sibling = UNDO_NULL;
            change_set_clear(&new_root->changes);
            new_root->pre_sel.len = 0;
            ut->root = keep;
        } else {
            UndoId oldest_leaf = UNDO_NULL;
            uint32_t oldest_gen = UINT32_MAX;
            uint32_t limit = slab_capacity(ut->nodes);
            for (uint32_t i = 1; i < limit; i += 1) {
                if (!slab_is_live(ut->nodes, i)) {
                    continue;
                }
                UndoId cand = { .raw = i };
                if (undo_id_eq(cand, ut->root)) {
                    continue;
                }
                const UndoNode* cn = get_node_const(ut, cand);
                if (undo_id_is_null(cn->first_child) && cn->gen_id <= oldest_gen) {
                    oldest_gen = cn->gen_id;
                    oldest_leaf = cand;
                }
            }
            assert(!undo_id_is_null(oldest_leaf));
            detach_leaf(ut, oldest_leaf);
        }
    }
}

[[nodiscard]] ExecStatus undo_tree_collect_piece_roots(
    const UndoTree* ut,
    NodeId extra_root,
    HeapBuf* out_roots
) {
    assert(ut != nullptr);
    assert(out_roots != nullptr);
    out_roots->len = 0;
    ExecStatus st = heap_buf_append(out_roots, &extra_root, (uint64_t)sizeof(NodeId));
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t limit = slab_capacity(ut->nodes);
    for (uint32_t i = 1; i < limit; i += 1) {
        if (slab_is_live(ut->nodes, i)) {
            NodeId r = get_node_const(ut, (UndoId){ .raw = i })->tree_root;
            st = heap_buf_append(out_roots, &r, (uint64_t)sizeof(NodeId));
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

void undo_tree_apply_remapped_roots(
    UndoTree* ut,
    const NodeId* remapped_roots,
    NodeId* out_extra_root
) {
    assert(ut != nullptr);
    assert(remapped_roots != nullptr);
    if (out_extra_root != nullptr) {
        *out_extra_root = remapped_roots[0];
    }
    uint64_t idx = 1;
    uint32_t limit = slab_capacity(ut->nodes);
    for (uint32_t i = 1; i < limit; i += 1) {
        if (slab_is_live(ut->nodes, i)) {
            get_node(ut, (UndoId){ .raw = i })->tree_root = remapped_roots[idx];
            idx += 1;
        }
    }
}
