#include "buffer/piece_tree.h"

#include "buffer/store.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>

constexpr uint64_t LF_SEARCH_TAIL = 4096;

typedef struct {
    NodeId id;
    bool went_right;
} SplitPathFrame;

typedef struct {
    uint64_t lo;
    uint64_t hi;
    uint8_t state;
} BuildFrame;

typedef struct {
    NodeId id;
    uint64_t min_bytes;
    uint64_t max_bytes;
} VerifyFrame;

static PieceNode* get_node(PieceTree* tree, NodeId id) {
    return (PieceNode*)slab_get(&tree->nodes, id.raw);
}

static const PieceNode* get_node_const(const PieceTree* tree, NodeId id) {
    return (const PieceNode*)slab_get_const(&tree->nodes, id.raw);
}

static uint8_t node_height(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return get_node_const(tree, id)->height;
}

static uint64_t node_bytes(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return get_node_const(tree, id)->subtree_bytes;
}

static uint64_t node_lines(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return get_node_const(tree, id)->subtree_lines;
}

static ByteSlice slice_for_piece(
    const PieceTree* tree,
    uint8_t source_kind,
    uint64_t src_offset,
    uint32_t len
) {
    if (source_kind == PIECE_SRC_ORIG) {
        return orig_store_slice(tree->orig, src_offset, len);
    }
    assert(source_kind == PIECE_SRC_ADD);
    return add_store_slice(tree->add, src_offset, len);
}

static ByteSlice node_slice(const PieceTree* tree, const PieceNode* n) {
    return slice_for_piece(tree, n->source_kind, n->src_offset, n->piece_len);
}

static uint32_t count_lf(ByteSlice s) {
    uint32_t lines = 0;
    uint64_t pos = 0;
    uint64_t found = 0;
    while (pos < s.len && slice_find_byte(slice_sub(s, pos, s.len), '\n', &found)) {
        lines += 1;
        pos += found + 1;
    }
    return lines;
}

static uint32_t choose_piece_chunk_len(ByteSlice rem) {
    if (rem.len <= (uint64_t)PIECE_MAX_BYTES) {
        return u32_from_u64(rem.len);
    }
    uint64_t end = (uint64_t)PIECE_MAX_BYTES;
    uint64_t tail_start = end > LF_SEARCH_TAIL ? end - LF_SEARCH_TAIL : 0;
    for (uint64_t i = end; i > tail_start; i -= 1) {
        if (rem.ptr[i - 1] == '\n') {
            return u32_from_u64(i);
        }
    }
    if ((rem.ptr[end] & 0xC0U) == 0x80U) {
        uint64_t k = 1;
        while (k < 4 && end >= k && (rem.ptr[end - k] & 0xC0U) == 0x80U) {
            k += 1;
        }
        if (end >= k) {
            uint64_t lead = end - k;
            TextToken tok = { 0 };
            if (
                utf8_decode_next(rem, lead, &tok)
                && !tok.is_raw_byte
                && lead + tok.byte_len > end
            ) {
                if (lead > 0) {
                    return u32_from_u64(lead);
                }
            }
        }
    }
    return PIECE_MAX_BYTES;
}

static void refresh_node(PieceTree* tree, NodeId id) {
    PieceNode* n = get_node(tree, id);
    uint8_t lh = node_height(tree, n->left);
    uint8_t rh = node_height(tree, n->right);
    uint64_t lb = node_bytes(tree, n->left);
    uint64_t rb = node_bytes(tree, n->right);
    uint64_t ll = node_lines(tree, n->left);
    uint64_t rl = node_lines(tree, n->right);
    n->height = u8_from_u32((uint32_t)(lh > rh ? lh : rh) + 1U);
    n->subtree_bytes = lb + (uint64_t)n->piece_len + rb;
    n->subtree_lines = ll + (uint64_t)n->piece_lines + rl;
}

static ExecStatus alloc_piece_node(
    PieceTree* tree,
    uint8_t source_kind,
    uint64_t src_offset,
    uint32_t piece_len,
    uint32_t piece_lines,
    uint32_t gen,
    NodeId* out_id
) {
    assert(piece_len > 0 && piece_len <= PIECE_MAX_BYTES);
    uint32_t raw = 0;
    ExecStatus st = slab_alloc(&tree->nodes, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    PieceNode* n = (PieceNode*)slab_get(&tree->nodes, raw);
    *n = (PieceNode){
        .src_offset = src_offset,
        .subtree_bytes = piece_len,
        .subtree_lines = piece_lines,
        .left = NODE_NULL,
        .right = NODE_NULL,
        .piece_len = piece_len,
        .piece_lines = piece_lines,
        .gen_stamp = gen,
        .height = 1,
        .source_kind = source_kind,
    };
    *out_id = (NodeId){ .raw = raw };
    return STATUS_OK;
}

static ExecStatus ensure_mutable(PieceTree* tree, NodeId id, uint32_t gen, NodeId* out_id) {
    if (node_id_is_null(id)) {
        *out_id = NODE_NULL;
        return STATUS_OK;
    }
    const PieceNode* orig_n = get_node_const(tree, id);
    if (orig_n->gen_stamp == gen) {
        *out_id = id;
        return STATUS_OK;
    }
    PieceNode snapshot = *orig_n;
    snapshot.gen_stamp = gen;
    uint32_t new_raw = 0;
    ExecStatus st = slab_alloc(&tree->nodes, &new_raw);
    if (st != STATUS_OK) {
        return st;
    }
    PieceNode* clone = (PieceNode*)slab_get(&tree->nodes, new_raw);
    *clone = snapshot;
    *out_id = (NodeId){ .raw = new_raw };
    return STATUS_OK;
}

static ExecStatus rebalance_node(PieceTree* tree, NodeId u, uint32_t gen, NodeId* out_u) {
    assert(!node_id_is_null(u));
    assert(get_node_const(tree, u)->gen_stamp == gen);
    NodeId u_left = get_node_const(tree, u)->left;
    NodeId u_right = get_node_const(tree, u)->right;
    int32_t lh = (int32_t)node_height(tree, u_left);
    int32_t rh = (int32_t)node_height(tree, u_right);

    if (lh > rh + 1) {
        NodeId v = NODE_NULL;
        ExecStatus st = ensure_mutable(tree, u_left, gen, &v);
        if (st != STATUS_OK) {
            return st;
        }
        NodeId v_left = get_node_const(tree, v)->left;
        NodeId v_right = get_node_const(tree, v)->right;
        if (node_height(tree, v_left) < node_height(tree, v_right)) {
            NodeId w = NODE_NULL;
            st = ensure_mutable(tree, v_right, gen, &w);
            if (st != STATUS_OK) {
                return st;
            }
            NodeId w_left = get_node_const(tree, w)->left;
            NodeId w_right = get_node_const(tree, w)->right;
            get_node(tree, v)->right = w_left;
            get_node(tree, u)->left = w_right;
            get_node(tree, w)->left = v;
            get_node(tree, w)->right = u;
            refresh_node(tree, v);
            refresh_node(tree, u);
            refresh_node(tree, w);
            *out_u = w;
            return STATUS_OK;
        }
        get_node(tree, u)->left = v_right;
        get_node(tree, v)->right = u;
        refresh_node(tree, u);
        refresh_node(tree, v);
        *out_u = v;
        return STATUS_OK;
    }

    if (rh > lh + 1) {
        NodeId v = NODE_NULL;
        ExecStatus st = ensure_mutable(tree, u_right, gen, &v);
        if (st != STATUS_OK) {
            return st;
        }
        NodeId v_left = get_node_const(tree, v)->left;
        NodeId v_right = get_node_const(tree, v)->right;
        if (node_height(tree, v_right) < node_height(tree, v_left)) {
            NodeId w = NODE_NULL;
            st = ensure_mutable(tree, v_left, gen, &w);
            if (st != STATUS_OK) {
                return st;
            }
            NodeId w_left = get_node_const(tree, w)->left;
            NodeId w_right = get_node_const(tree, w)->right;
            get_node(tree, v)->left = w_right;
            get_node(tree, u)->right = w_left;
            get_node(tree, w)->right = v;
            get_node(tree, w)->left = u;
            refresh_node(tree, v);
            refresh_node(tree, u);
            refresh_node(tree, w);
            *out_u = w;
            return STATUS_OK;
        }
        get_node(tree, u)->right = v_left;
        get_node(tree, v)->left = u;
        refresh_node(tree, u);
        refresh_node(tree, v);
        *out_u = v;
        return STATUS_OK;
    }

    refresh_node(tree, u);
    *out_u = u;
    return STATUS_OK;
}

static ExecStatus avl_join_pivot(
    PieceTree* tree,
    NodeId left,
    NodeId pivot,
    NodeId right,
    uint32_t gen,
    NodeId* out
) {
    assert(!node_id_is_null(pivot));
    assert(get_node_const(tree, pivot)->gen_stamp == gen);
    uint8_t h_left = node_height(tree, left);
    uint8_t h_right = node_height(tree, right);

    if (h_left > u8_from_u32((uint32_t)h_right + 1U)) {
        NodeId path[AVL_MAX_DEPTH] = { 0 };
        uint32_t depth = 0;
        NodeId cur = left;
        while (node_height(tree, cur) > u8_from_u32((uint32_t)h_right + 1U)) {
            assert(depth < AVL_MAX_DEPTH);
            ExecStatus st = ensure_mutable(tree, cur, gen, &cur);
            if (st != STATUS_OK) {
                return st;
            }
            path[depth] = cur;
            depth += 1;
            cur = get_node_const(tree, cur)->right;
        }
        PieceNode* piv = get_node(tree, pivot);
        piv->left = cur;
        piv->right = right;
        refresh_node(tree, pivot);
        NodeId sub = pivot;
        while (depth > 0) {
            depth -= 1;
            NodeId parent = path[depth];
            get_node(tree, parent)->right = sub;
            ExecStatus st = rebalance_node(tree, parent, gen, &sub);
            if (st != STATUS_OK) {
                return st;
            }
        }
        *out = sub;
        return STATUS_OK;
    }

    if (h_right > u8_from_u32((uint32_t)h_left + 1U)) {
        NodeId path[AVL_MAX_DEPTH] = { 0 };
        uint32_t depth = 0;
        NodeId cur = right;
        while (node_height(tree, cur) > u8_from_u32((uint32_t)h_left + 1U)) {
            assert(depth < AVL_MAX_DEPTH);
            ExecStatus st = ensure_mutable(tree, cur, gen, &cur);
            if (st != STATUS_OK) {
                return st;
            }
            path[depth] = cur;
            depth += 1;
            cur = get_node_const(tree, cur)->left;
        }
        PieceNode* piv = get_node(tree, pivot);
        piv->left = left;
        piv->right = cur;
        refresh_node(tree, pivot);
        NodeId sub = pivot;
        while (depth > 0) {
            depth -= 1;
            NodeId parent = path[depth];
            get_node(tree, parent)->left = sub;
            ExecStatus st = rebalance_node(tree, parent, gen, &sub);
            if (st != STATUS_OK) {
                return st;
            }
        }
        *out = sub;
        return STATUS_OK;
    }

    PieceNode* piv = get_node(tree, pivot);
    piv->left = left;
    piv->right = right;
    refresh_node(tree, pivot);
    *out = pivot;
    return STATUS_OK;
}

static ExecStatus avl_extract_max(
    PieceTree* tree,
    NodeId root,
    uint32_t gen,
    NodeId* out_tree,
    NodeId* out_max
) {
    assert(!node_id_is_null(root));
    NodeId path[AVL_MAX_DEPTH] = { 0 };
    uint32_t depth = 0;
    NodeId cur = root;
    for (;;) {
        assert(depth < AVL_MAX_DEPTH);
        ExecStatus st = ensure_mutable(tree, cur, gen, &cur);
        if (st != STATUS_OK) {
            return st;
        }
        path[depth] = cur;
        depth += 1;
        NodeId right = get_node_const(tree, cur)->right;
        if (node_id_is_null(right)) {
            break;
        }
        cur = right;
    }
    NodeId max_node = path[depth - 1];
    NodeId sub = get_node_const(tree, max_node)->left;
    PieceNode* max_ptr = get_node(tree, max_node);
    max_ptr->left = NODE_NULL;
    max_ptr->right = NODE_NULL;
    refresh_node(tree, max_node);

    depth -= 1;
    while (depth > 0) {
        depth -= 1;
        NodeId parent = path[depth];
        get_node(tree, parent)->right = sub;
        ExecStatus st = rebalance_node(tree, parent, gen, &sub);
        if (st != STATUS_OK) {
            return st;
        }
    }
    *out_tree = sub;
    *out_max = max_node;
    return STATUS_OK;
}

static ExecStatus avl_join(
    PieceTree* tree,
    NodeId left,
    NodeId right,
    uint32_t gen,
    NodeId* out
) {
    if (node_id_is_null(left)) {
        *out = right;
        return STATUS_OK;
    }
    if (node_id_is_null(right)) {
        *out = left;
        return STATUS_OK;
    }
    NodeId new_left = NODE_NULL;
    NodeId pivot = NODE_NULL;
    ExecStatus st = avl_extract_max(tree, left, gen, &new_left, &pivot);
    if (st != STATUS_OK) {
        return st;
    }
    return avl_join_pivot(tree, new_left, pivot, right, gen, out);
}

static void release_open_subtree(PieceTree* tree, NodeId root, uint32_t gen) {
    if (node_id_is_null(root)) {
        return;
    }
    NodeId stack[AVL_MAX_DEPTH] = { 0 };
    uint32_t sp = 0;
    if (get_node_const(tree, root)->gen_stamp == gen) {
        stack[sp] = root;
        sp += 1;
    }
    while (sp > 0) {
        sp -= 1;
        NodeId id = stack[sp];
        const PieceNode* n = get_node_const(tree, id);
        NodeId left = n->left;
        NodeId right = n->right;
        if (!node_id_is_null(left) && get_node_const(tree, left)->gen_stamp == gen) {
            assert(sp < AVL_MAX_DEPTH);
            stack[sp] = left;
            sp += 1;
        }
        if (!node_id_is_null(right) && get_node_const(tree, right)->gen_stamp == gen) {
            assert(sp < AVL_MAX_DEPTH);
            stack[sp] = right;
            sp += 1;
        }
        slab_free(&tree->nodes, id.raw);
    }
}

static ExecStatus avl_split(
    PieceTree* tree,
    NodeId root,
    uint32_t gen,
    uint64_t offset,
    NodeId* out_left,
    NodeId* out_right
) {
    if (node_id_is_null(root) || offset == 0) {
        *out_left = NODE_NULL;
        *out_right = root;
        return STATUS_OK;
    }
    uint64_t total = node_bytes(tree, root);
    if (offset >= total) {
        *out_left = root;
        *out_right = NODE_NULL;
        return STATUS_OK;
    }

    SplitPathFrame path[AVL_MAX_DEPTH] = { 0 };
    uint32_t depth = 0;
    NodeId cur = root;
    uint64_t rem = offset;
    NodeId left_acc = NODE_NULL;
    NodeId right_acc = NODE_NULL;

    for (;;) {
        const PieceNode* n = get_node_const(tree, cur);
        uint64_t lb = node_bytes(tree, n->left);
        if (rem < lb) {
            assert(depth < AVL_MAX_DEPTH);
            path[depth] = (SplitPathFrame){ .id = cur, .went_right = false };
            depth += 1;
            cur = n->left;
        } else if (rem == lb) {
            left_acc = n->left;
            NodeId n_right = n->right;
            NodeId mut_cur = NODE_NULL;
            ExecStatus st = ensure_mutable(tree, cur, gen, &mut_cur);
            if (st != STATUS_OK) {
                return st;
            }
            PieceNode* mp = get_node(tree, mut_cur);
            mp->left = NODE_NULL;
            mp->right = NODE_NULL;
            refresh_node(tree, mut_cur);
            st = avl_join_pivot(tree, NODE_NULL, mut_cur, n_right, gen, &right_acc);
            if (st != STATUS_OK) {
                return st;
            }
            break;
        } else if (rem == lb + (uint64_t)n->piece_len) {
            right_acc = n->right;
            NodeId n_left = n->left;
            NodeId mut_cur = NODE_NULL;
            ExecStatus st = ensure_mutable(tree, cur, gen, &mut_cur);
            if (st != STATUS_OK) {
                return st;
            }
            PieceNode* mp = get_node(tree, mut_cur);
            mp->left = NODE_NULL;
            mp->right = NODE_NULL;
            refresh_node(tree, mut_cur);
            st = avl_join_pivot(tree, n_left, mut_cur, NODE_NULL, gen, &left_acc);
            if (st != STATUS_OK) {
                return st;
            }
            break;
        } else if (rem < lb + (uint64_t)n->piece_len) {
            uint32_t split_off = u32_from_u64(rem - lb);
            uint8_t src_kind = n->source_kind;
            uint64_t src_off = n->src_offset;
            uint32_t orig_len = n->piece_len;
            NodeId n_left = n->left;
            NodeId n_right = n->right;
            ByteSlice left_s = slice_for_piece(tree, src_kind, src_off, split_off);
            ByteSlice right_s = slice_for_piece(
                tree,
                src_kind,
                src_off + (uint64_t)split_off,
                orig_len - split_off
            );
            uint32_t left_lines = count_lf(left_s);
            uint32_t right_lines = count_lf(right_s);

            NodeId right_piece = NODE_NULL;
            ExecStatus st = alloc_piece_node(
                tree,
                src_kind,
                src_off + (uint64_t)split_off,
                orig_len - split_off,
                right_lines,
                gen,
                &right_piece
            );
            if (st != STATUS_OK) {
                return st;
            }
            NodeId left_piece = NODE_NULL;
            st = ensure_mutable(tree, cur, gen, &left_piece);
            if (st != STATUS_OK) {
                slab_free(&tree->nodes, right_piece.raw);
                return st;
            }
            PieceNode* lp = get_node(tree, left_piece);
            lp->piece_len = split_off;
            lp->piece_lines = left_lines;
            lp->left = NODE_NULL;
            lp->right = NODE_NULL;
            refresh_node(tree, left_piece);
            st = avl_join_pivot(tree, n_left, left_piece, NODE_NULL, gen, &left_acc);
            if (st != STATUS_OK) {
                return st;
            }
            st = avl_join_pivot(tree, NODE_NULL, right_piece, n_right, gen, &right_acc);
            if (st != STATUS_OK) {
                return st;
            }
            break;
        } else {
            assert(depth < AVL_MAX_DEPTH);
            path[depth] = (SplitPathFrame){ .id = cur, .went_right = true };
            depth += 1;
            rem -= lb + (uint64_t)n->piece_len;
            cur = n->right;
        }
    }

    while (depth > 0) {
        depth -= 1;
        SplitPathFrame f = path[depth];
        const PieceNode* fn = get_node_const(tree, f.id);
        NodeId orig_left = fn->left;
        NodeId orig_right = fn->right;
        NodeId mut_f = NODE_NULL;
        ExecStatus st = ensure_mutable(tree, f.id, gen, &mut_f);
        if (st != STATUS_OK) {
            return st;
        }
        PieceNode* mfp = get_node(tree, mut_f);
        mfp->left = NODE_NULL;
        mfp->right = NODE_NULL;
        refresh_node(tree, mut_f);
        if (f.went_right) {
            st = avl_join_pivot(tree, orig_left, mut_f, left_acc, gen, &left_acc);
        } else {
            st = avl_join_pivot(tree, right_acc, mut_f, orig_right, gen, &right_acc);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }

    *out_left = left_acc;
    *out_right = right_acc;
    return STATUS_OK;
}

static NodeId build_balanced_from_ids(PieceTree* tree, const NodeId* ids, uint64_t count) {
    if (count == 0) {
        return NODE_NULL;
    }
    BuildFrame stack[AVL_MAX_DEPTH] = { 0 };
    uint32_t sp = 1;
    stack[0] = (BuildFrame){ .lo = 0, .hi = count, .state = 0 };
    while (sp > 0) {
        BuildFrame* top = &stack[sp - 1];
        uint64_t mid = top->lo + (top->hi - top->lo) / 2;
        if (top->state == 0) {
            top->state = 1;
            uint64_t lo = top->lo;
            uint64_t hi = top->hi;
            if (mid + 1 < hi) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = (BuildFrame){ .lo = mid + 1, .hi = hi, .state = 0 };
                sp += 1;
            }
            if (lo < mid) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = (BuildFrame){ .lo = lo, .hi = mid, .state = 0 };
                sp += 1;
            }
        } else {
            NodeId left = NODE_NULL;
            if (top->lo < mid) {
                uint64_t lmid = top->lo + (mid - top->lo) / 2;
                left = ids[lmid];
            }
            NodeId right = NODE_NULL;
            if (mid + 1 < top->hi) {
                uint64_t rmid = (mid + 1) + (top->hi - (mid + 1)) / 2;
                right = ids[rmid];
            }
            NodeId cur = ids[mid];
            PieceNode* n = get_node(tree, cur);
            n->left = left;
            n->right = right;
            refresh_node(tree, cur);
            sp -= 1;
        }
    }
    return ids[count / 2];
}

static bool try_coalesce_insert(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    ByteSlice text
) {
    if (
        node_id_is_null(*root)
        || pos == 0
        || text.len == 0
        || text.len > (uint64_t)PIECE_MAX_BYTES
    ) {
        return false;
    }
    NodeId path[AVL_MAX_DEPTH] = { 0 };
    uint32_t depth = 0;
    NodeId cur = *root;
    uint64_t rem = pos;
    while (!node_id_is_null(cur)) {
        assert(depth < AVL_MAX_DEPTH);
        path[depth] = cur;
        depth += 1;
        const PieceNode* n = get_node_const(tree, cur);
        uint64_t lb = node_bytes(tree, n->left);
        if (rem <= lb) {
            cur = n->left;
        } else if (rem == lb + (uint64_t)n->piece_len) {
            if (
                n->gen_stamp == gen
                && n->source_kind == PIECE_SRC_ADD
                && (uint64_t)n->piece_len + text.len <= (uint64_t)PIECE_MAX_BYTES
                && add_store_can_coalesce(tree->add, n->src_offset + n->piece_len, text.len)
            ) {
                NodeId mut_path[AVL_MAX_DEPTH] = { 0 };
                bool was_right[AVL_MAX_DEPTH] = { false };
                bool cloned_new[AVL_MAX_DEPTH] = { false };
                for (uint32_t k = 0; k + 1 < depth; k += 1) {
                    was_right[k] = node_id_eq(get_node_const(tree, path[k])->right, path[k + 1]);
                    uint32_t prev_gen = get_node_const(tree, path[k])->gen_stamp;
                    ExecStatus st = ensure_mutable(tree, path[k], gen, &mut_path[k]);
                    if (st != STATUS_OK) {
                        for (uint32_t j = 0; j < k; j += 1) {
                            if (cloned_new[j]) {
                                slab_free(&tree->nodes, mut_path[j].raw);
                            }
                        }
                        return false;
                    }
                    cloned_new[k] = prev_gen != gen;
                }
                uint64_t appended_off = 0;
                ExecStatus st = add_store_append(tree->add, text, &appended_off);
                assert(st == STATUS_OK);
                (void)st;
                uint32_t added_lines = count_lf(text);
                uint32_t added_len = u32_from_u64(text.len);
                PieceNode* target_ptr = get_node(tree, cur);
                assert(appended_off == target_ptr->src_offset + target_ptr->piece_len);
                (void)appended_off;
                target_ptr->piece_len += added_len;
                target_ptr->piece_lines += added_lines;
                refresh_node(tree, cur);
                NodeId child = cur;
                uint32_t k = depth - 1;
                while (k > 0) {
                    k -= 1;
                    NodeId mut_parent = mut_path[k];
                    if (was_right[k]) {
                        get_node(tree, mut_parent)->right = child;
                    } else {
                        get_node(tree, mut_parent)->left = child;
                    }
                    refresh_node(tree, mut_parent);
                    child = mut_parent;
                }
                *root = child;
                return true;
            }
            return false;
        } else if (rem < lb + (uint64_t)n->piece_len) {
            return false;
        } else {
            rem -= lb + (uint64_t)n->piece_len;
            cur = n->right;
        }
    }
    return false;
}

static void free_node_ids(PieceTree* tree, const NodeId* ids, uint64_t count) {
    for (uint64_t i = 0; i < count; i += 1) {
        slab_free(&tree->nodes, ids[i].raw);
    }
}

static ExecStatus build_add_pieces_tree(
    PieceTree* tree,
    uint32_t gen,
    ByteSlice text,
    NodeId* out_mid
) {
    constexpr uint64_t INLINE_CAP = 16;
    NodeId inline_ids[INLINE_CAP] = { 0 };
    uint64_t inline_count = 0;
    HeapBuf ids_buf = { 0 };
    heap_buf_init(&ids_buf);
    bool use_heap = false;
    uint64_t pos = 0;
    ExecStatus st = STATUS_OK;
    while (pos < text.len) {
        ByteSlice rem = slice_sub(text, pos, text.len);
        uint32_t chunk_len = choose_piece_chunk_len(rem);
        ByteSlice chunk = slice_take(rem, (uint64_t)chunk_len);
        uint64_t src_off = 0;
        st = add_store_append(tree->add, chunk, &src_off);
        if (st != STATUS_OK) {
            goto fail;
        }
        NodeId id = NODE_NULL;
        st = alloc_piece_node(tree, PIECE_SRC_ADD, src_off, chunk_len, count_lf(chunk), gen, &id);
        if (st != STATUS_OK) {
            goto fail;
        }
        if (!use_heap && inline_count < INLINE_CAP) {
            inline_ids[inline_count] = id;
            inline_count += 1;
        } else {
            if (!use_heap) {
                st = heap_buf_append(&ids_buf, inline_ids, (uint64_t)sizeof(inline_ids));
                if (st != STATUS_OK) {
                    slab_free(&tree->nodes, id.raw);
                    goto fail;
                }
                use_heap = true;
            }
            st = heap_buf_append(&ids_buf, &id, (uint64_t)sizeof(NodeId));
            if (st != STATUS_OK) {
                slab_free(&tree->nodes, id.raw);
                goto fail;
            }
        }
        pos += (uint64_t)chunk_len;
    }
    if (!use_heap) {
        *out_mid = build_balanced_from_ids(tree, inline_ids, inline_count);
    } else {
        uint64_t count = ids_buf.len / (uint64_t)sizeof(NodeId);
        *out_mid = build_balanced_from_ids(tree, (const NodeId*)ids_buf.data, count);
    }
    heap_buf_destroy(&ids_buf);
    return STATUS_OK;

fail:
    if (use_heap) {
        free_node_ids(
            tree,
            (const NodeId*)ids_buf.data,
            ids_buf.len / (uint64_t)sizeof(NodeId)
        );
    } else {
        free_node_ids(tree, inline_ids, inline_count);
    }
    heap_buf_destroy(&ids_buf);
    return st;
}

static uint64_t snap_codepoint_impl(
    const PieceTree* tree,
    NodeId root,
    uint64_t pos,
    bool ceil_dir
) {
    uint64_t total = piece_tree_total_bytes(tree, root);
    if (pos >= total) {
        return total;
    }
    if (pos == 0) {
        return 0;
    }
    uint64_t win_start = pos >= 3 ? pos - 3 : 0;
    uint64_t win_end = min_u64(total, pos + 4);
    uint64_t win_len = win_end - win_start;
    uint8_t win[8] = { 0 };
    ExecStatus st = piece_tree_read(tree, root, win_start, win_len, win);
    if (st != STATUS_OK) {
        return pos;
    }
    uint64_t rel = pos - win_start;
    if ((win[rel] & 0xC0U) != 0x80U) {
        return pos;
    }
    uint64_t k = 1;
    while (k < 4 && rel >= k && (win[rel - k] & 0xC0U) == 0x80U) {
        k += 1;
    }
    if (rel < k) {
        return pos;
    }
    uint64_t lead_rel = rel - k;
    TextToken tok = { 0 };
    if (
        utf8_decode_next(slice_from_parts(win, win_len), lead_rel, &tok)
        && !tok.is_raw_byte
        && lead_rel + tok.byte_len > rel
    ) {
        return ceil_dir ? win_start + lead_rel + tok.byte_len : win_start + lead_rel;
    }
    return pos;
}

static void cursor_push_leftmost(PieceCursor* cur, NodeId start) {
    NodeId n = start;
    while (!node_id_is_null(n)) {
        assert(cur->depth < AVL_MAX_DEPTH);
        cur->stack[cur->depth] = n;
        cur->depth += 1;
        n = get_node_const(cur->tree, n)->left;
    }
}

static void cursor_push_rightmost(PieceCursor* cur, NodeId start) {
    NodeId n = start;
    while (!node_id_is_null(n)) {
        assert(cur->depth < AVL_MAX_DEPTH);
        cur->stack[cur->depth] = n;
        cur->depth += 1;
        n = get_node_const(cur->tree, n)->right;
    }
}

static void cursor_seek_at_byte(PieceCursor* cur, uint64_t pos) {
    cur->depth = 0;
    cur->piece_start = 0;
    NodeId n = cur->root;
    uint64_t rem = pos;
    while (!node_id_is_null(n)) {
        assert(cur->depth < AVL_MAX_DEPTH);
        cur->stack[cur->depth] = n;
        cur->depth += 1;
        const PieceNode* np = get_node_const(cur->tree, n);
        uint64_t lb = node_bytes(cur->tree, np->left);
        if (rem < lb) {
            n = np->left;
        } else if (rem < lb + (uint64_t)np->piece_len) {
            cur->piece_start += lb;
            return;
        } else {
            cur->piece_start += lb + (uint64_t)np->piece_len;
            rem -= lb + (uint64_t)np->piece_len;
            n = np->right;
        }
    }
    cur->depth = 0;
}

static void cursor_advance_next(PieceCursor* cur) {
    assert(cur->depth > 0);
    NodeId top = cur->stack[cur->depth - 1];
    const PieceNode* np = get_node_const(cur->tree, top);
    cur->piece_start += np->piece_len;
    if (!node_id_is_null(np->right)) {
        cursor_push_leftmost(cur, np->right);
        return;
    }
    while (cur->depth > 1) {
        NodeId child = cur->stack[cur->depth - 1];
        NodeId parent = cur->stack[cur->depth - 2];
        cur->depth -= 1;
        if (node_id_eq(get_node_const(cur->tree, parent)->left, child)) {
            return;
        }
    }
    cur->depth = 0;
}

static void cursor_advance_prev(PieceCursor* cur) {
    assert(cur->depth > 0);
    NodeId top = cur->stack[cur->depth - 1];
    const PieceNode* np = get_node_const(cur->tree, top);
    if (!node_id_is_null(np->left)) {
        cursor_push_rightmost(cur, np->left);
    } else {
        while (cur->depth > 1) {
            NodeId child = cur->stack[cur->depth - 1];
            NodeId parent = cur->stack[cur->depth - 2];
            cur->depth -= 1;
            if (node_id_eq(get_node_const(cur->tree, parent)->right, child)) {
                const PieceNode* prev_p = get_node_const(cur->tree, parent);
                assert(cur->piece_start >= prev_p->piece_len);
                cur->piece_start -= prev_p->piece_len;
                return;
            }
        }
        cur->depth = 0;
        return;
    }
    const PieceNode* prev_p = get_node_const(cur->tree, cur->stack[cur->depth - 1]);
    assert(cur->piece_start >= prev_p->piece_len);
    cur->piece_start -= prev_p->piece_len;
}

[[nodiscard]] ExecStatus piece_tree_init(
    PieceTree* tree,
    OrigStore* orig,
    AddStore* add,
    uint32_t initial_cap
) {
    assert(tree != nullptr);
    assert(orig != nullptr);
    assert(add != nullptr);
    *tree = (PieceTree){
        .nodes = { 0 },
        .orig = orig,
        .add = add,
    };
    return slab_init(
        &tree->nodes,
        (uint32_t)sizeof(PieceNode),
        (uint32_t)alignof(PieceNode),
        initial_cap
    );
}

void piece_tree_destroy(PieceTree* tree) {
    assert(tree != nullptr);
    slab_destroy(&tree->nodes);
    *tree = (PieceTree){ 0 };
}

[[nodiscard]] ExecStatus piece_tree_build_orig(PieceTree* tree, NodeId* out_root) {
    assert(tree != nullptr);
    assert(out_root != nullptr);
    uint64_t orig_len = tree->orig->backing.len;
    if (orig_len == 0) {
        *out_root = NODE_NULL;
        return STATUS_OK;
    }
    HeapBuf ids_buf = { 0 };
    heap_buf_init(&ids_buf);
    uint64_t pos = 0;
    while (pos < orig_len) {
        uint64_t win_len = min_u64(orig_len - pos, (uint64_t)PIECE_MAX_BYTES + 4U);
        ByteSlice rem = slice_from_parts(tree->orig->backing.data + pos, win_len);
        uint32_t chunk_len = choose_piece_chunk_len(rem);
        ByteSlice piece_s = slice_from_parts(tree->orig->backing.data + pos, (uint64_t)chunk_len);
        NodeId id = NODE_NULL;
        ExecStatus st = alloc_piece_node(
            tree,
            PIECE_SRC_ORIG,
            pos,
            chunk_len,
            count_lf(piece_s),
            0,
            &id
        );
        if (st != STATUS_OK) {
            const NodeId* built = (const NodeId*)ids_buf.data;
            uint64_t built_count = ids_buf.len / (uint64_t)sizeof(NodeId);
            for (uint64_t i = 0; i < built_count; i += 1) {
                slab_free(&tree->nodes, built[i].raw);
            }
            heap_buf_destroy(&ids_buf);
            return st;
        }
        st = heap_buf_append(&ids_buf, &id, (uint64_t)sizeof(NodeId));
        if (st != STATUS_OK) {
            slab_free(&tree->nodes, id.raw);
            const NodeId* built = (const NodeId*)ids_buf.data;
            uint64_t built_count = ids_buf.len / (uint64_t)sizeof(NodeId);
            for (uint64_t i = 0; i < built_count; i += 1) {
                slab_free(&tree->nodes, built[i].raw);
            }
            heap_buf_destroy(&ids_buf);
            return st;
        }
        pos += (uint64_t)chunk_len;
    }
    uint64_t count = ids_buf.len / (uint64_t)sizeof(NodeId);
    *out_root = build_balanced_from_ids(tree, (const NodeId*)ids_buf.data, count);
    heap_buf_destroy(&ids_buf);
    return STATUS_OK;
}

uint64_t piece_tree_total_bytes(const PieceTree* tree, NodeId root) {
    assert(tree != nullptr);
    return node_bytes(tree, root);
}

uint64_t piece_tree_line_count(const PieceTree* tree, NodeId root) {
    assert(tree != nullptr);
    return node_lines(tree, root) + 1ULL;
}

[[nodiscard]] ExecStatus piece_tree_line_start(
    const PieceTree* tree,
    NodeId root,
    uint64_t line_idx,
    uint64_t* out_byte_offset
) {
    assert(tree != nullptr);
    assert(out_byte_offset != nullptr);
    uint64_t line_count = piece_tree_line_count(tree, root);
    if (line_idx >= line_count) {
        return STATUS_ERR_INVALID;
    }
    if (line_idx == 0) {
        *out_byte_offset = 0;
        return STATUS_OK;
    }
    uint64_t rem_lf = line_idx - 1ULL;
    uint64_t byte_acc = 0;
    NodeId cur = root;
    while (!node_id_is_null(cur)) {
        const PieceNode* n = get_node_const(tree, cur);
        uint64_t ll = node_lines(tree, n->left);
        uint64_t lb = node_bytes(tree, n->left);
        if (rem_lf < ll) {
            cur = n->left;
        } else if (rem_lf < ll + (uint64_t)n->piece_lines) {
            byte_acc += lb;
            rem_lf -= ll;
            ByteSlice s = node_slice(tree, n);
            uint64_t pos = 0;
            uint64_t found = 0;
            while (slice_find_byte(slice_sub(s, pos, s.len), '\n', &found)) {
                if (rem_lf == 0) {
                    *out_byte_offset = byte_acc + pos + found + 1ULL;
                    return STATUS_OK;
                }
                rem_lf -= 1ULL;
                pos += found + 1ULL;
            }
            return STATUS_ERR_INVALID;
        } else {
            byte_acc += lb + (uint64_t)n->piece_len;
            rem_lf -= ll + (uint64_t)n->piece_lines;
            cur = n->right;
        }
    }
    return STATUS_ERR_INVALID;
}

[[nodiscard]] ExecStatus piece_tree_line_range(
    const PieceTree* tree,
    NodeId root,
    uint64_t line_idx,
    uint64_t* out_start,
    uint64_t* out_end_excl_lf
) {
    assert(tree != nullptr);
    assert(out_start != nullptr);
    assert(out_end_excl_lf != nullptr);
    uint64_t line_count = piece_tree_line_count(tree, root);
    if (line_idx >= line_count) {
        return STATUS_ERR_INVALID;
    }
    uint64_t start = 0;
    ExecStatus st = piece_tree_line_start(tree, root, line_idx, &start);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t end = 0;
    if (line_idx + 1ULL < line_count) {
        uint64_t next_start = 0;
        st = piece_tree_line_start(tree, root, line_idx + 1ULL, &next_start);
        if (st != STATUS_OK) {
            return st;
        }
        assert(next_start > 0);
        end = next_start - 1ULL;
    } else {
        end = piece_tree_total_bytes(tree, root);
    }
    *out_start = start;
    *out_end_excl_lf = end;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus piece_tree_byte_to_line(
    const PieceTree* tree,
    NodeId root,
    uint64_t byte_offset,
    uint64_t* out_line_idx,
    uint64_t* out_line_start
) {
    assert(tree != nullptr);
    assert(out_line_idx != nullptr);
    uint64_t total = piece_tree_total_bytes(tree, root);
    if (byte_offset > total) {
        return STATUS_ERR_INVALID;
    }
    if (byte_offset == 0 || node_id_is_null(root)) {
        *out_line_idx = 0;
        if (out_line_start != nullptr) {
            *out_line_start = 0;
        }
        return STATUS_OK;
    }
    uint64_t lines_before = 0;
    uint64_t rem = byte_offset;
    uint64_t piece_base = 0;
    NodeId cur = root;
    while (!node_id_is_null(cur)) {
        const PieceNode* n = get_node_const(tree, cur);
        uint64_t lb = node_bytes(tree, n->left);
        uint64_t ll = node_lines(tree, n->left);
        if (rem <= lb) {
            cur = n->left;
        } else if (rem <= lb + (uint64_t)n->piece_len) {
            lines_before += ll;
            piece_base += lb;
            uint64_t in_piece = rem - lb;
            ByteSlice sub = slice_take(node_slice(tree, n), in_piece);
            uint64_t local_lfs = 0;
            uint64_t last_lf_after = 0;
            uint64_t pos = 0;
            uint64_t found = 0;
            while (pos < sub.len && slice_find_byte(slice_sub(sub, pos, sub.len), '\n', &found)) {
                local_lfs += 1ULL;
                pos += found + 1ULL;
                last_lf_after = pos;
            }
            uint64_t line_idx = lines_before + local_lfs;
            *out_line_idx = line_idx;
            if (out_line_start != nullptr) {
                if (local_lfs > 0) {
                    *out_line_start = piece_base + last_lf_after;
                } else {
                    ExecStatus st = piece_tree_line_start(tree, root, line_idx, out_line_start);
                    if (st != STATUS_OK) {
                        return st;
                    }
                }
            }
            return STATUS_OK;
        } else {
            lines_before += ll + (uint64_t)n->piece_lines;
            piece_base += lb + (uint64_t)n->piece_len;
            rem -= lb + (uint64_t)n->piece_len;
            cur = n->right;
        }
    }
    return STATUS_ERR_INVALID;
}

[[nodiscard]] ExecStatus piece_tree_read(
    const PieceTree* tree,
    NodeId root,
    uint64_t offset,
    uint64_t len,
    uint8_t* dst
) {
    assert(tree != nullptr);
    assert(dst != nullptr || len == 0);
    uint64_t total = piece_tree_total_bytes(tree, root);
    if (offset > total || len > total - offset) {
        return STATUS_ERR_INVALID;
    }
    if (len == 0) {
        return STATUS_OK;
    }
    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, tree, root, offset);
    uint64_t copied = 0;
    ByteSlice chunk = slice_empty();
    while (copied < len && piece_cursor_next_chunk(&cur, &chunk)) {
        uint64_t take = min_u64(chunk.len, len - copied);
        core_memcpy(dst + copied, chunk.ptr, take);
        copied += take;
    }
    assert(copied == len);
    return STATUS_OK;
}

uint64_t piece_tree_snap_codepoint_floor(const PieceTree* tree, NodeId root, uint64_t pos) {
    assert(tree != nullptr);
    return snap_codepoint_impl(tree, root, pos, false);
}

uint64_t piece_tree_snap_codepoint_ceil(const PieceTree* tree, NodeId root, uint64_t pos) {
    assert(tree != nullptr);
    return snap_codepoint_impl(tree, root, pos, true);
}

static ExecStatus insert_at_snapped(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t actual_pos,
    ByteSlice text
) {
    if (text.len == 0) {
        return STATUS_OK;
    }
    if (try_coalesce_insert(tree, root, gen, actual_pos, text)) {
        return STATUS_OK;
    }
    NodeId mid = NODE_NULL;
    ExecStatus st = build_add_pieces_tree(tree, gen, text, &mid);
    if (st != STATUS_OK) {
        return st;
    }
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    st = avl_split(tree, *root, gen, actual_pos, &left, &right);
    if (st != STATUS_OK) {
        return st;
    }
    NodeId left_mid = NODE_NULL;
    st = avl_join(tree, left, mid, gen, &left_mid);
    if (st != STATUS_OK) {
        return st;
    }
    return avl_join(tree, left_mid, right, gen, root);
}

[[nodiscard]] ExecStatus piece_tree_insert(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    ByteSlice text,
    uint64_t* out_actual_pos
) {
    assert(tree != nullptr);
    assert(root != nullptr);
    assert(text.ptr != nullptr || text.len == 0);
    uint64_t actual_pos = piece_tree_snap_codepoint_floor(tree, *root, pos);
    if (out_actual_pos != nullptr) {
        *out_actual_pos = actual_pos;
    }
    return insert_at_snapped(tree, root, gen, actual_pos, text);
}

static void snap_delete_span(
    const PieceTree* tree,
    NodeId root,
    uint64_t pos,
    uint64_t len,
    uint64_t* out_start,
    uint64_t* out_actual_len
) {
    uint64_t total = piece_tree_total_bytes(tree, root);
    uint64_t clamped_start = min_u64(pos, total);
    uint64_t clamped_end = clamped_start + min_u64(len, total - clamped_start);
    uint64_t start = piece_tree_snap_codepoint_floor(tree, root, clamped_start);
    uint64_t end = clamped_end == clamped_start
        ? start
        : piece_tree_snap_codepoint_ceil(tree, root, clamped_end);
    *out_start = start;
    *out_actual_len = end - start;
}

static ExecStatus split_delete_span(
    PieceTree* tree,
    NodeId root,
    uint32_t gen,
    uint64_t start,
    uint64_t actual_len,
    NodeId* out_left,
    NodeId* out_right
) {
    NodeId left = NODE_NULL;
    NodeId mid_right = NODE_NULL;
    ExecStatus st = avl_split(tree, root, gen, start, &left, &mid_right);
    if (st != STATUS_OK) {
        return st;
    }
    NodeId deleted = NODE_NULL;
    NodeId right = NODE_NULL;
    st = avl_split(tree, mid_right, gen, actual_len, &deleted, &right);
    if (st != STATUS_OK) {
        return st;
    }
    release_open_subtree(tree, deleted, gen);
    *out_left = left;
    *out_right = right;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus piece_tree_delete(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    uint64_t len,
    uint64_t* out_actual_pos,
    uint64_t* out_actual_len
) {
    assert(tree != nullptr);
    assert(root != nullptr);
    uint64_t start = 0;
    uint64_t actual_len = 0;
    snap_delete_span(tree, *root, pos, len, &start, &actual_len);
    if (out_actual_pos != nullptr) {
        *out_actual_pos = start;
    }
    if (out_actual_len != nullptr) {
        *out_actual_len = actual_len;
    }
    if (actual_len == 0) {
        return STATUS_OK;
    }
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    ExecStatus st = split_delete_span(tree, *root, gen, start, actual_len, &left, &right);
    if (st != STATUS_OK) {
        return st;
    }
    return avl_join(tree, left, right, gen, root);
}

[[nodiscard]] ExecStatus piece_tree_replace(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins_text,
    uint64_t* out_actual_pos,
    uint64_t* out_actual_del_len
) {
    assert(tree != nullptr);
    assert(root != nullptr);
    assert(ins_text.ptr != nullptr || ins_text.len == 0);
    uint64_t actual_pos = 0;
    uint64_t actual_del = 0;
    snap_delete_span(tree, *root, pos, del_len, &actual_pos, &actual_del);
    if (out_actual_pos != nullptr) {
        *out_actual_pos = actual_pos;
    }
    if (out_actual_del_len != nullptr) {
        *out_actual_del_len = actual_del;
    }
    if (actual_del == 0) {
        return insert_at_snapped(tree, root, gen, actual_pos, ins_text);
    }
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    ExecStatus st = split_delete_span(tree, *root, gen, actual_pos, actual_del, &left, &right);
    if (st != STATUS_OK) {
        return st;
    }
    if (ins_text.len == 0) {
        return avl_join(tree, left, right, gen, root);
    }
    NodeId mid = NODE_NULL;
    st = build_add_pieces_tree(tree, gen, ins_text, &mid);
    if (st != STATUS_OK) {
        return st;
    }
    NodeId left_mid = NODE_NULL;
    st = avl_join(tree, left, mid, gen, &left_mid);
    if (st != STATUS_OK) {
        return st;
    }
    return avl_join(tree, left_mid, right, gen, root);
}

[[nodiscard]] ExecStatus piece_tree_compact(PieceTree* tree, NodeId* roots, uint64_t root_count) {
    assert(tree != nullptr);
    assert(roots != nullptr || root_count == 0);
    uint32_t old_bump_end = tree->nodes.bump_end;
    HeapBuf mark_buf = { 0 };
    HeapBuf stack_buf = { 0 };
    heap_buf_init(&mark_buf);
    heap_buf_init(&stack_buf);

    ExecStatus st = heap_buf_resize(&mark_buf, (uint64_t)old_bump_end * (uint64_t)sizeof(uint32_t));
    if (st != STATUS_OK) {
        goto cleanup;
    }
    uint32_t* remap = (uint32_t*)mark_buf.data;
    uint32_t reachable = 0;

    for (uint64_t r = 0; r < root_count; r += 1) {
        NodeId root = roots[r];
        if (!node_id_is_null(root) && remap[root.raw] == 0) {
            remap[root.raw] = 1;
            reachable += 1;
            st = heap_buf_append(&stack_buf, &root.raw, (uint64_t)sizeof(uint32_t));
            if (st != STATUS_OK) {
                goto cleanup;
            }
        }
        while (stack_buf.len > 0) {
            stack_buf.len -= (uint64_t)sizeof(uint32_t);
            uint64_t top_idx = stack_buf.len / (uint64_t)sizeof(uint32_t);
            uint32_t raw = ((const uint32_t*)stack_buf.data)[top_idx];
            const PieceNode* n = get_node_const(tree, (NodeId){ .raw = raw });
            if (!node_id_is_null(n->left) && remap[n->left.raw] == 0) {
                remap[n->left.raw] = 1;
                reachable += 1;
                st = heap_buf_append(&stack_buf, &n->left.raw, (uint64_t)sizeof(uint32_t));
                if (st != STATUS_OK) {
                    goto cleanup;
                }
            }
            if (!node_id_is_null(n->right) && remap[n->right.raw] == 0) {
                remap[n->right.raw] = 1;
                reachable += 1;
                st = heap_buf_append(&stack_buf, &n->right.raw, (uint64_t)sizeof(uint32_t));
                if (st != STATUS_OK) {
                    goto cleanup;
                }
            }
        }
    }

    uint32_t new_cap = max_u32(16U, reachable + 1U);
    SlabPool new_pool = { 0 };
    st = slab_init(&new_pool, (uint32_t)sizeof(PieceNode), (uint32_t)alignof(PieceNode), new_cap);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    for (uint32_t i = 1; i < old_bump_end; i += 1) {
        if (remap[i] != 0) {
            uint32_t new_idx = 0;
            st = slab_alloc(&new_pool, &new_idx);
            if (st != STATUS_OK) {
                slab_destroy(&new_pool);
                goto cleanup;
            }
            remap[i] = new_idx;
        }
    }
    for (uint32_t i = 1; i < old_bump_end; i += 1) {
        if (remap[i] != 0) {
            const PieceNode* src = get_node_const(tree, (NodeId){ .raw = i });
            PieceNode* dst = (PieceNode*)slab_get(&new_pool, remap[i]);
            *dst = *src;
            dst->left.raw = remap[src->left.raw];
            dst->right.raw = remap[src->right.raw];
        }
    }
    for (uint64_t r = 0; r < root_count; r += 1) {
        roots[r].raw = remap[roots[r].raw];
    }
    new_pool.last_compact_cap = new_pool.cap;
    slab_destroy(&tree->nodes);
    tree->nodes = new_pool;
    st = STATUS_OK;

cleanup:
    heap_buf_destroy(&stack_buf);
    heap_buf_destroy(&mark_buf);
    return st;
}

void piece_tree_release_open(PieceTree* tree, NodeId root, uint32_t gen) {
    assert(tree != nullptr);
    release_open_subtree(tree, root, gen);
}

void piece_tree_verify_invariants(const PieceTree* tree, NodeId root) {
    assert(tree != nullptr);
    if (node_id_is_null(root)) {
        return;
    }
    VerifyFrame stack[AVL_MAX_DEPTH] = { 0 };
    uint32_t sp = 1;
    stack[0] = (VerifyFrame){
        .id = root,
        .min_bytes = 0,
        .max_bytes = UINT64_MAX,
    };
    while (sp > 0) {
        sp -= 1;
        VerifyFrame f = stack[sp];
        assert(slab_is_live(&tree->nodes, f.id.raw));
        const PieceNode* n = get_node_const(tree, f.id);
        assert(n->piece_len > 0 && n->piece_len <= PIECE_MAX_BYTES);
        ByteSlice s = node_slice(tree, n);
        assert(s.len == n->piece_len);
        assert(n->piece_lines == count_lf(s));

        uint8_t lh = node_height(tree, n->left);
        uint8_t rh = node_height(tree, n->right);
        uint8_t expected_h = u8_from_u32((uint32_t)(lh > rh ? lh : rh) + 1U);
        assert(n->height == expected_h);
        assert(lh <= rh + 1U && rh <= lh + 1U);

        uint64_t lb = node_bytes(tree, n->left);
        uint64_t rb = node_bytes(tree, n->right);
        uint64_t ll = node_lines(tree, n->left);
        uint64_t rl = node_lines(tree, n->right);
        assert(n->subtree_bytes == lb + (uint64_t)n->piece_len + rb);
        assert(n->subtree_lines == ll + (uint64_t)n->piece_lines + rl);
        assert(n->subtree_bytes >= f.min_bytes && n->subtree_bytes <= f.max_bytes);
        (void)s;
        (void)expected_h;
        (void)rl;
        (void)ll;
        (void)rb;

        if (!node_id_is_null(n->left)) {
            assert(sp < AVL_MAX_DEPTH);
            stack[sp] = (VerifyFrame){ .id = n->left, .min_bytes = 0, .max_bytes = lb };
            sp += 1;
        }
        if (!node_id_is_null(n->right)) {
            assert(sp < AVL_MAX_DEPTH);
            stack[sp] = (VerifyFrame){ .id = n->right, .min_bytes = 0, .max_bytes = rb };
            sp += 1;
        }
    }
}

void piece_cursor_seek(
    PieceCursor* cur,
    const PieceTree* tree,
    NodeId root,
    uint64_t pos
) {
    assert(cur != nullptr);
    assert(tree != nullptr);
    uint64_t total = piece_tree_total_bytes(tree, root);
    uint64_t clamped = min_u64(pos, total);
    *cur = (PieceCursor){
        .tree = tree,
        .root = root,
        .total_bytes = total,
        .pos = clamped,
        .piece_start = 0,
        .depth = 0,
    };
    if (node_id_is_null(root) || total == 0) {
        return;
    }
    if (clamped == total) {
        cursor_push_rightmost(cur, root);
        const PieceNode* last_n = get_node_const(tree, cur->stack[cur->depth - 1]);
        cur->piece_start = total - (uint64_t)last_n->piece_len;
        return;
    }
    cursor_seek_at_byte(cur, clamped);
}

bool piece_cursor_next_chunk(PieceCursor* cur, ByteSlice* out_chunk) {
    assert(cur != nullptr);
    assert(out_chunk != nullptr);
    if (cur->pos >= cur->total_bytes || node_id_is_null(cur->root)) {
        return false;
    }
    if (cur->depth == 0) {
        cursor_seek_at_byte(cur, cur->pos);
    }
    const PieceNode* n = get_node_const(cur->tree, cur->stack[cur->depth - 1]);
    if (cur->pos >= cur->piece_start + (uint64_t)n->piece_len) {
        cursor_advance_next(cur);
        if (cur->depth == 0) {
            return false;
        }
        n = get_node_const(cur->tree, cur->stack[cur->depth - 1]);
    }
    uint32_t rel = u32_from_u64(cur->pos - cur->piece_start);
    *out_chunk = slice_sub(node_slice(cur->tree, n), (uint64_t)rel, (uint64_t)n->piece_len);
    cur->pos = cur->piece_start + (uint64_t)n->piece_len;
    cursor_advance_next(cur);
    return true;
}

bool piece_cursor_prev_chunk(PieceCursor* cur, ByteSlice* out_chunk) {
    assert(cur != nullptr);
    assert(out_chunk != nullptr);
    if (cur->pos == 0 || cur->total_bytes == 0 || node_id_is_null(cur->root)) {
        return false;
    }
    if (cur->depth == 0) {
        if (cur->pos == cur->total_bytes) {
            cursor_push_rightmost(cur, cur->root);
            const PieceNode* last_n = get_node_const(cur->tree, cur->stack[cur->depth - 1]);
            cur->piece_start = cur->total_bytes - (uint64_t)last_n->piece_len;
        } else {
            cursor_seek_at_byte(cur, cur->pos - 1ULL);
        }
    } else if (cur->pos == cur->piece_start) {
        cursor_advance_prev(cur);
        if (cur->depth == 0) {
            return false;
        }
    }
    const PieceNode* n = get_node_const(cur->tree, cur->stack[cur->depth - 1]);
    assert(cur->pos > cur->piece_start);
    uint32_t rel_end = u32_from_u64(cur->pos - cur->piece_start);
    *out_chunk = slice_sub(node_slice(cur->tree, n), 0, (uint64_t)rel_end);
    cur->pos = cur->piece_start;
    return true;
}
