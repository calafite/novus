/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
 */
#include "piece_tree_internal.h"

#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "store_internal.h"

#include <assert.h>

typedef struct {
    NodeId id;
    bool went_right;
} SplitPathFrame;

typedef struct {
    u64 lo;
    u64 hi;
    u8 state;
} BuildFrame;

typedef struct {
    NodeId id;
    u64 min_bytes;
    u64 max_bytes;
} VerifyFrame;

typedef struct {
    NodeId left;
    NodeId pivot;
    NodeId right;
    u32 generation;
} JoinPivotSpec;

typedef struct {
    SplitPathFrame frames[AVL_MAX_DEPTH];
    u32 depth;
    NodeId left_acc;
    NodeId right_acc;
    u32 generation;
} SplitState;

/**
 * return a mutable pointer to a piece node by identifier.
 *
 * @param tree non-null piece tree
 * @param id live node identifier
 * @return mutable pointer to the piece node
 */
PieceNode* piece_tree_get_node(PieceTree* tree, NodeId id) {
    return reinterpret_cast(PieceNode*, slab_get(tree->nodes, id.raw));
}

/**
 * return a read-only pointer to a piece node by identifier.
 *
 * @param tree non-null piece tree
 * @param id live node identifier
 * @return const pointer to the piece node
 */
const PieceNode* piece_tree_node_const(const PieceTree* tree, NodeId id) {
    return reinterpret_cast(const PieceNode*, slab_get_const(tree->nodes, id.raw));
}

/**
 * return the height of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree height
 */
u8 piece_tree_node_height(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return piece_tree_node_const(tree, id)->height;
}

/**
 * return the byte count of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree byte length
 */
u64 piece_tree_node_bytes(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return piece_tree_node_const(tree, id)->subtree_bytes;
}

/**
 * return the line-feed count of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree line-feed count
 */
u64 piece_tree_node_lines(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return piece_tree_node_const(tree, id)->subtree_lines;
}

/**
 * resolve a backing byte slice from store kind, offset, and length.
 *
 * @param tree non-null piece tree
 * @param source_kind piece source selector
 * @param src_offset source byte offset or packed add-store offset
 * @param length piece byte length
 * @return immutable byte slice referencing the backing data
 */
static ByteSlice slice_for_piece(
    const PieceTree* tree,
    u8 source_kind,
    u64 src_offset,
    u32 length
) {
    if (source_kind == PIECE_SRC_ORIG) {
        return orig_store_slice(tree->orig, src_offset, length);
    }
    assert(source_kind == PIECE_SRC_ADD);
    return add_store_slice(tree->add, src_offset, length);
}

/**
 * return the backing byte slice spanned by a single piece node.
 *
 * @param tree non-null piece tree
 * @param node non-null piece node
 * @return immutable byte slice for node
 */
ByteSlice piece_tree_node_slice(const PieceTree* tree, const PieceNode* node) {
    return slice_for_piece(tree, node->source_kind, node->src_offset, node->piece_len);
}

/**
 * count LF bytes inside a byte slice.
 *
 * @param slice byte slice to scan
 * @return number of LF bytes found
 */
u32 piece_tree_count_lf(ByteSlice slice) {
    u32 lines = 0;
    u64 offset = 0;
    u64 found = 0;
    while (offset < slice.len) {
        if (!slice_find_byte(slice_sub(slice, offset, slice.len), '\n', &found)) {
            break;
        }
        lines += 1U;
        offset += found + 1U;
    }
    return lines;
}

/**
 * count the LF bytes of one fragment of a piece whose own total is already known.
 *
 * scans the fragment or the bytes around it, whichever is shorter.
 *
 * @param piece all bytes of the piece
 * @param piece_lines LF count of the whole piece
 * @param span fragment offset and length inside the piece
 * @return number of LF bytes inside the fragment
 */
u32 piece_tree_span_lines(ByteSlice piece, u32 piece_lines, PieceSpan span) {
    assert(span.offset <= piece.len && span.length <= piece.len - span.offset);
    u64 end = span.offset + span.length;
    if (span.length <= piece.len / 2U) {
        return piece_tree_count_lf(slice_sub(piece, span.offset, end));
    }
    u32 before = piece_tree_count_lf(slice_take(piece, span.offset));
    u32 after = piece_tree_count_lf(slice_sub(piece, end, piece.len));
    assert(before + after <= piece_lines);
    return piece_lines - before - after;
}

/**
 * return the larger of two 8-bit unsigned heights.
 *
 * @param left first height
 * @param right second height
 * @return maximum height
 */
static u8 max_u8(u8 left, u8 right) {
    if (left > right) {
        return left;
    }
    return right;
}

/**
 * recompute height, subtree byte length, and subtree line count for a node.
 *
 * @param tree non-null piece tree
 * @param id live node identifier to refresh
 */
void piece_tree_refresh_node(PieceTree* tree, NodeId id) {
    PieceNode* node = piece_tree_get_node(tree, id);
    u8 left_h = piece_tree_node_height(tree, node->left);
    u8 right_h = piece_tree_node_height(tree, node->right);
    u64 left_b = piece_tree_node_bytes(tree, node->left);
    u64 right_b = piece_tree_node_bytes(tree, node->right);
    u64 left_l = piece_tree_node_lines(tree, node->left);
    u64 right_l = piece_tree_node_lines(tree, node->right);
    node->height = narrow_u8(static_cast(u32, max_u8(left_h, right_h)) + 1U);
    node->subtree_bytes = left_b + static_cast(u64, node->piece_len) + right_b;
    node->subtree_lines = left_l + static_cast(u64, node->piece_lines) + right_l;
}

/**
 * allocate and initialize a new leaf piece node in the slab pool.
 *
 * @param tree non-null piece tree
 * @param spec node metadata and generation stamp
 * @param out_id non-null output receiving the allocated node identifier
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_alloc_node(
    PieceTree* tree,
    NodeAllocSpec spec,
    NodeId* out_id
) {
    assert(spec.piece_len > 0 && spec.piece_len <= PIECE_MAX_BYTES);
    u32 raw = 0;
    TRY(slab_alloc(tree->nodes, &raw));
    PieceNode* node = reinterpret_cast(PieceNode*, slab_get(tree->nodes, raw));
    *node = (PieceNode){
        .src_offset = spec.src_offset,
        .subtree_bytes = spec.piece_len,
        .subtree_lines = spec.piece_lines,
        .left = NODE_NULL,
        .right = NODE_NULL,
        .piece_len = spec.piece_len,
        .piece_lines = spec.piece_lines,
        .gen_stamp = spec.generation,
        .height = 1,
        .source_kind = spec.source_kind,
    };
    *out_id = (NodeId){ .raw = raw };
    return STATUS_OK;
}

/**
 * return a mutable node identifier stamped with generation, cloning if shared.
 *
 * @param tree non-null piece tree
 * @param id node identifier to make mutable
 * @param generation active write generation
 * @param out_id non-null output receiving the mutable node identifier
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_ensure_mutable(
    PieceTree* tree,
    NodeId id,
    u32 generation,
    NodeId* out_id
) {
    if (node_id_is_null(id)) {
        *out_id = NODE_NULL;
        return STATUS_OK;
    }
    const PieceNode* orig_node = piece_tree_node_const(tree, id);
    if (orig_node->gen_stamp == generation) {
        *out_id = id;
        return STATUS_OK;
    }
    PieceNode snapshot = *orig_node;
    snapshot.gen_stamp = generation;
    u32 new_raw = 0;
    TRY(slab_alloc(tree->nodes, &new_raw));
    PieceNode* clone = reinterpret_cast(PieceNode*, slab_get(tree->nodes, new_raw));
    *clone = snapshot;
    *out_id = (NodeId){ .raw = new_raw };
    return STATUS_OK;
}

/**
 * rebalance a left-heavy node via single or double right rotation.
 *
 * @param tree non-null piece tree
 * @param node mutable left-heavy node identifier
 * @param generation active write generation
 * @param out_node non-null output receiving the new subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus rebalance_left(PieceTree* tree, NodeId node, u32 generation, NodeId* out_node) {
    NodeId left_child = piece_tree_node_const(tree, node)->left;
    NodeId pivot = NODE_NULL;
    TRY(piece_tree_ensure_mutable(tree, left_child, generation, &pivot));
    NodeId pivot_left = piece_tree_node_const(tree, pivot)->left;
    NodeId pivot_right = piece_tree_node_const(tree, pivot)->right;
    if (piece_tree_node_height(tree, pivot_left) < piece_tree_node_height(tree, pivot_right)) {
        NodeId inner = NODE_NULL;
        TRY(piece_tree_ensure_mutable(tree, pivot_right, generation, &inner));
        NodeId inner_left = piece_tree_node_const(tree, inner)->left;
        NodeId inner_right = piece_tree_node_const(tree, inner)->right;
        piece_tree_get_node(tree, pivot)->right = inner_left;
        piece_tree_get_node(tree, node)->left = inner_right;
        piece_tree_get_node(tree, inner)->left = pivot;
        piece_tree_get_node(tree, inner)->right = node;
        piece_tree_refresh_node(tree, pivot);
        piece_tree_refresh_node(tree, node);
        piece_tree_refresh_node(tree, inner);
        *out_node = inner;
        return STATUS_OK;
    }
    piece_tree_get_node(tree, node)->left = pivot_right;
    piece_tree_get_node(tree, pivot)->right = node;
    piece_tree_refresh_node(tree, node);
    piece_tree_refresh_node(tree, pivot);
    *out_node = pivot;
    return STATUS_OK;
}

/**
 * rebalance a right-heavy node via single or double left rotation.
 *
 * @param tree non-null piece tree
 * @param node mutable right-heavy node identifier
 * @param generation active write generation
 * @param out_node non-null output receiving the new subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus rebalance_right(PieceTree* tree, NodeId node, u32 generation, NodeId* out_node) {
    NodeId right_child = piece_tree_node_const(tree, node)->right;
    NodeId pivot = NODE_NULL;
    TRY(piece_tree_ensure_mutable(tree, right_child, generation, &pivot));
    NodeId pivot_left = piece_tree_node_const(tree, pivot)->left;
    NodeId pivot_right = piece_tree_node_const(tree, pivot)->right;
    if (piece_tree_node_height(tree, pivot_right) < piece_tree_node_height(tree, pivot_left)) {
        NodeId inner = NODE_NULL;
        TRY(piece_tree_ensure_mutable(tree, pivot_left, generation, &inner));
        NodeId inner_left = piece_tree_node_const(tree, inner)->left;
        NodeId inner_right = piece_tree_node_const(tree, inner)->right;
        piece_tree_get_node(tree, pivot)->left = inner_right;
        piece_tree_get_node(tree, node)->right = inner_left;
        piece_tree_get_node(tree, inner)->right = pivot;
        piece_tree_get_node(tree, inner)->left = node;
        piece_tree_refresh_node(tree, pivot);
        piece_tree_refresh_node(tree, node);
        piece_tree_refresh_node(tree, inner);
        *out_node = inner;
        return STATUS_OK;
    }
    piece_tree_get_node(tree, node)->right = pivot_left;
    piece_tree_get_node(tree, pivot)->left = node;
    piece_tree_refresh_node(tree, node);
    piece_tree_refresh_node(tree, pivot);
    *out_node = pivot;
    return STATUS_OK;
}

/**
 * restore AVL balance at a mutable node and refresh its subtree metadata.
 *
 * @param tree non-null piece tree
 * @param node mutable node identifier to rebalance
 * @param generation active write generation
 * @param out_node non-null output receiving the balanced subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus rebalance_node(PieceTree* tree, NodeId node, u32 generation, NodeId* out_node) {
    assert(!node_id_is_null(node));
    assert(piece_tree_node_const(tree, node)->gen_stamp == generation);
    NodeId left = piece_tree_node_const(tree, node)->left;
    NodeId right = piece_tree_node_const(tree, node)->right;
    i32 left_h = static_cast(i32, piece_tree_node_height(tree, left));
    i32 right_h = static_cast(i32, piece_tree_node_height(tree, right));
    if (left_h > right_h + 1) {
        return rebalance_left(tree, node, generation, out_node);
    }
    if (right_h > left_h + 1) {
        return rebalance_right(tree, node, generation, out_node);
    }
    piece_tree_refresh_node(tree, node);
    *out_node = node;
    return STATUS_OK;
}

/**
 * attach a pivot between two subtrees by descending the taller spine and rebalancing upward.
 *
 * @param tree non-null piece tree
 * @param spec left subtree, mutable pivot, right subtree, and write generation
 * @param descend_right true to descend the right spine of left, false for the left spine of right
 * @param out_root non-null output receiving the joined subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus avl_join_spine(
    PieceTree* tree,
    JoinPivotSpec spec,
    bool descend_right,
    NodeId* out_root
) {
    u8 target_h = piece_tree_node_height(tree, spec.right);
    NodeId scan = spec.left;
    if (!descend_right) {
        target_h = piece_tree_node_height(tree, spec.left);
        scan = spec.right;
    }
    u8 limit_h = narrow_u8(static_cast(u32, target_h) + 1U);
    NodeId path[AVL_MAX_DEPTH] = { 0 };
    u32 depth = 0;
    while (piece_tree_node_height(tree, scan) > limit_h) {
        assert(depth < AVL_MAX_DEPTH);
        TRY(piece_tree_ensure_mutable(tree, scan, spec.generation, &scan));
        path[depth] = scan;
        depth += 1U;
        if (descend_right) {
            scan = piece_tree_node_const(tree, scan)->right;
        } else {
            scan = piece_tree_node_const(tree, scan)->left;
        }
    }
    PieceNode* pivot_node = piece_tree_get_node(tree, spec.pivot);
    if (descend_right) {
        pivot_node->left = scan;
        pivot_node->right = spec.right;
    } else {
        pivot_node->left = spec.left;
        pivot_node->right = scan;
    }
    piece_tree_refresh_node(tree, spec.pivot);
    NodeId sub = spec.pivot;
    while (depth > 0) {
        depth -= 1U;
        NodeId parent = path[depth];
        if (descend_right) {
            piece_tree_get_node(tree, parent)->right = sub;
        } else {
            piece_tree_get_node(tree, parent)->left = sub;
        }
        TRY(rebalance_node(tree, parent, spec.generation, &sub));
    }
    *out_root = sub;
    return STATUS_OK;
}

/**
 * join left, mutable pivot, and right subtrees into one balanced AVL tree.
 *
 * @param tree non-null piece tree
 * @param spec left subtree, mutable pivot, right subtree, and write generation
 * @param out_root non-null output receiving the joined subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus avl_join_pivot(PieceTree* tree, JoinPivotSpec spec, NodeId* out_root) {
    assert(!node_id_is_null(spec.pivot));
    assert(piece_tree_node_const(tree, spec.pivot)->gen_stamp == spec.generation);
    u8 left_h = piece_tree_node_height(tree, spec.left);
    u8 right_h = piece_tree_node_height(tree, spec.right);
    if (left_h > narrow_u8(static_cast(u32, right_h) + 1U)) {
        return avl_join_spine(tree, spec, true, out_root);
    }
    if (right_h > narrow_u8(static_cast(u32, left_h) + 1U)) {
        return avl_join_spine(tree, spec, false, out_root);
    }
    PieceNode* pivot_node = piece_tree_get_node(tree, spec.pivot);
    pivot_node->left = spec.left;
    pivot_node->right = spec.right;
    piece_tree_refresh_node(tree, spec.pivot);
    *out_root = spec.pivot;
    return STATUS_OK;
}

/**
 * remove and return the rightmost piece node from a non-empty subtree.
 *
 * @param tree non-null piece tree
 * @param root non-null subtree root identifier
 * @param generation active write generation
 * @param out_tree non-null output receiving the remaining subtree root
 * @param out_max non-null output receiving the detached rightmost node
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus avl_extract_max(
    PieceTree* tree,
    NodeId root,
    u32 generation,
    NodeId* out_tree,
    NodeId* out_max
) {
    assert(!node_id_is_null(root));
    NodeId path[AVL_MAX_DEPTH] = { 0 };
    u32 depth = 0;
    NodeId scan = root;
    for (;;) {
        assert(depth < AVL_MAX_DEPTH);
        TRY(piece_tree_ensure_mutable(tree, scan, generation, &scan));
        path[depth] = scan;
        depth += 1U;
        NodeId right = piece_tree_node_const(tree, scan)->right;
        if (node_id_is_null(right)) {
            break;
        }
        scan = right;
    }
    NodeId max_node = path[depth - 1U];
    NodeId sub = piece_tree_node_const(tree, max_node)->left;
    PieceNode* max_ptr = piece_tree_get_node(tree, max_node);
    max_ptr->left = NODE_NULL;
    max_ptr->right = NODE_NULL;
    piece_tree_refresh_node(tree, max_node);

    depth -= 1U;
    while (depth > 0) {
        depth -= 1U;
        NodeId parent = path[depth];
        piece_tree_get_node(tree, parent)->right = sub;
        TRY(rebalance_node(tree, parent, generation, &sub));
    }
    *out_tree = sub;
    *out_max = max_node;
    return STATUS_OK;
}

/**
 * join two balanced AVL subtrees in order.
 *
 * @param tree non-null piece tree
 * @param left left subtree root
 * @param right right subtree root
 * @param generation active write generation
 * @param out_root non-null output receiving the joined subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_avl_join(
    PieceTree* tree,
    NodeId left,
    NodeId right,
    u32 generation,
    NodeId* out_root
) {
    if (node_id_is_null(left)) {
        *out_root = right;
        return STATUS_OK;
    }
    if (node_id_is_null(right)) {
        *out_root = left;
        return STATUS_OK;
    }
    NodeId new_left = NODE_NULL;
    NodeId pivot = NODE_NULL;
    TRY(avl_extract_max(tree, left, generation, &new_left, &pivot));
    JoinPivotSpec spec = {
        .left = new_left,
        .pivot = pivot,
        .right = right,
        .generation = generation,
    };
    return avl_join_pivot(tree, spec, out_root);
}

/**
 * detach a mutable node as a standalone leaf and refresh its metadata.
 *
 * @param tree non-null piece tree
 * @param id node identifier to isolate
 * @param generation active write generation
 * @param out_id non-null output receiving the detached mutable node
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus isolate_node(PieceTree* tree, NodeId id, u32 generation, NodeId* out_id) {
    NodeId mut_id = NODE_NULL;
    TRY(piece_tree_ensure_mutable(tree, id, generation, &mut_id));
    PieceNode* node = piece_tree_get_node(tree, mut_id);
    node->left = NODE_NULL;
    node->right = NODE_NULL;
    piece_tree_refresh_node(tree, mut_id);
    *out_id = mut_id;
    return STATUS_OK;
}

/**
 * finish a split landing inside the middle of a single piece node.
 *
 * @param tree non-null piece tree
 * @param target piece node being bisected
 * @param split_offset byte offset inside target
 * @param state split accumulator receiving left and right roots
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus split_piece_middle(
    PieceTree* tree,
    NodeId target,
    u32 split_offset,
    SplitState* state
) {
    const PieceNode* orig_node = piece_tree_node_const(tree, target);
    u8 source_kind = orig_node->source_kind;
    u64 src_offset = orig_node->src_offset;
    u32 orig_len = orig_node->piece_len;
    u32 orig_lines = orig_node->piece_lines;
    NodeId orig_left = orig_node->left;
    NodeId orig_right = orig_node->right;
    ByteSlice whole = slice_for_piece(tree, source_kind, src_offset, orig_len);
    PieceSpan head = { .offset = 0, .length = split_offset };
    u32 left_lines = piece_tree_span_lines(whole, orig_lines, head);
    u32 right_lines = orig_lines - left_lines;
    NodeAllocSpec right_spec = {
        .source_kind = source_kind,
        .src_offset = src_offset + static_cast(u64, split_offset),
        .piece_len = orig_len - split_offset,
        .piece_lines = right_lines,
        .generation = state->generation,
    };
    NodeId right_piece = NODE_NULL;
    TRY(piece_tree_alloc_node(tree, right_spec, &right_piece));
    NodeId left_piece = NODE_NULL;
    ExecStatus status = piece_tree_ensure_mutable(tree, target, state->generation, &left_piece);
    if (status != STATUS_OK) {
        slab_free(tree->nodes, right_piece.raw);
        return status;
    }
    PieceNode* left_ptr = piece_tree_get_node(tree, left_piece);
    left_ptr->piece_len = split_offset;
    left_ptr->piece_lines = left_lines;
    left_ptr->left = NODE_NULL;
    left_ptr->right = NODE_NULL;
    piece_tree_refresh_node(tree, left_piece);
    JoinPivotSpec left_join = {
        .left = orig_left,
        .pivot = left_piece,
        .right = NODE_NULL,
        .generation = state->generation,
    };
    TRY(avl_join_pivot(tree, left_join, &state->left_acc));
    JoinPivotSpec right_join = {
        .left = NODE_NULL,
        .pivot = right_piece,
        .right = orig_right,
        .generation = state->generation,
    };
    return avl_join_pivot(tree, right_join, &state->right_acc);
}

/**
 * finish a split landing exactly on the leading or trailing boundary of a piece node.
 *
 * @param tree non-null piece tree
 * @param target piece node at the split boundary
 * @param at_left_edge true when splitting immediately before target, false when after
 * @param state split accumulator receiving left and right roots
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus split_piece_edge(
    PieceTree* tree,
    NodeId target,
    bool at_left_edge,
    SplitState* state
) {
    const PieceNode* orig_node = piece_tree_node_const(tree, target);
    NodeId orig_left = orig_node->left;
    NodeId orig_right = orig_node->right;
    NodeId mut_target = NODE_NULL;
    TRY(isolate_node(tree, target, state->generation, &mut_target));
    if (at_left_edge) {
        state->left_acc = orig_left;
        JoinPivotSpec join = {
            .left = NODE_NULL,
            .pivot = mut_target,
            .right = orig_right,
            .generation = state->generation,
        };
        return avl_join_pivot(tree, join, &state->right_acc);
    }
    state->right_acc = orig_right;
    JoinPivotSpec join = {
        .left = orig_left,
        .pivot = mut_target,
        .right = NODE_NULL,
        .generation = state->generation,
    };
    return avl_join_pivot(tree, join, &state->left_acc);
}

/**
 * fold recorded split path ancestors back onto the accumulated left and right trees.
 *
 * @param tree non-null piece tree
 * @param state split path frames and accumulators to finalize
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus unwind_split_path(PieceTree* tree, SplitState* state) {
    while (state->depth > 0) {
        state->depth -= 1U;
        SplitPathFrame frame = state->frames[state->depth];
        const PieceNode* orig_frame = piece_tree_node_const(tree, frame.id);
        NodeId orig_left = orig_frame->left;
        NodeId orig_right = orig_frame->right;
        NodeId mut_frame = NODE_NULL;
        TRY(isolate_node(tree, frame.id, state->generation, &mut_frame));
        if (frame.went_right) {
            JoinPivotSpec join = {
                .left = orig_left,
                .pivot = mut_frame,
                .right = state->left_acc,
                .generation = state->generation,
            };
            TRY(avl_join_pivot(tree, join, &state->left_acc));
        } else {
            JoinPivotSpec join = {
                .left = state->right_acc,
                .pivot = mut_frame,
                .right = orig_right,
                .generation = state->generation,
            };
            TRY(avl_join_pivot(tree, join, &state->right_acc));
        }
    }
    return STATUS_OK;
}

/**
 * split a balanced tree at a byte offset into left and right subtrees.
 *
 * @param tree non-null piece tree
 * @param spec root node, write generation, and split byte offset
 * @param out_left non-null output receiving the prefix subtree root
 * @param out_right non-null output receiving the suffix subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_avl_split(
    PieceTree* tree,
    SplitSpec spec,
    NodeId* out_left,
    NodeId* out_right
) {
    if (node_id_is_null(spec.root) || spec.offset == 0) {
        *out_left = NODE_NULL;
        *out_right = spec.root;
        return STATUS_OK;
    }
    if (spec.offset >= piece_tree_node_bytes(tree, spec.root)) {
        *out_left = spec.root;
        *out_right = NODE_NULL;
        return STATUS_OK;
    }
    SplitState state = { .generation = spec.generation };
    NodeId scan = spec.root;
    u64 rem = spec.offset;
    for (;;) {
        const PieceNode* node = piece_tree_node_const(tree, scan);
        u64 left_b = piece_tree_node_bytes(tree, node->left);
        u64 piece_end = left_b + static_cast(u64, node->piece_len);
        if (rem < left_b) {
            assert(state.depth < AVL_MAX_DEPTH);
            state.frames[state.depth] = (SplitPathFrame){ .id = scan, .went_right = false };
            state.depth += 1U;
            scan = node->left;
        } else if (rem == left_b) {
            TRY(split_piece_edge(tree, scan, true, &state));
            break;
        } else if (rem == piece_end) {
            TRY(split_piece_edge(tree, scan, false, &state));
            break;
        } else if (rem < piece_end) {
            TRY(split_piece_middle(tree, scan, narrow_u32(rem - left_b), &state));
            break;
        } else {
            assert(state.depth < AVL_MAX_DEPTH);
            state.frames[state.depth] = (SplitPathFrame){ .id = scan, .went_right = true };
            state.depth += 1U;
            rem -= piece_end;
            scan = node->right;
        }
    }
    TRY(unwind_split_path(tree, &state));
    *out_left = state.left_acc;
    *out_right = state.right_acc;
    return STATUS_OK;
}

/**
 * link an array of piece identifiers into a balanced AVL tree without recursion.
 *
 * @param tree non-null piece tree
 * @param ids contiguous array of allocated piece node identifiers
 * @param count number of identifiers in ids
 * @return root node identifier of the balanced tree, or NODE_NULL when empty
 */
NodeId piece_tree_build_balanced(PieceTree* tree, const NodeId* ids, u64 count) {
    if (count == 0) {
        return NODE_NULL;
    }
    BuildFrame stack[AVL_MAX_DEPTH] = { 0 };
    u32 sp = 1U;
    stack[0] = (BuildFrame){ .lo = 0, .hi = count, .state = 0 };
    while (sp > 0) {
        BuildFrame* top = &stack[sp - 1U];
        u64 mid = top->lo + (top->hi - top->lo) / 2U;
        if (top->state == 0) {
            top->state = 1;
            u64 lo = top->lo;
            u64 hi = top->hi;
            if (mid + 1U < hi) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = (BuildFrame){ .lo = mid + 1U, .hi = hi, .state = 0 };
                sp += 1U;
            }
            if (lo < mid) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = (BuildFrame){ .lo = lo, .hi = mid, .state = 0 };
                sp += 1U;
            }
            continue;
        }
        NodeId left = NODE_NULL;
        if (top->lo < mid) {
            left = ids[top->lo + (mid - top->lo) / 2U];
        }
        NodeId right = NODE_NULL;
        if (mid + 1U < top->hi) {
            right = ids[(mid + 1U) + (top->hi - (mid + 1U)) / 2U];
        }
        NodeId node_id = ids[mid];
        PieceNode* node = piece_tree_get_node(tree, node_id);
        node->left = left;
        node->right = right;
        piece_tree_refresh_node(tree, node_id);
        sp -= 1U;
    }
    return ids[count / 2U];
}

/**
 * free all nodes stamped with generation that are reachable from root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier of the discarded open edit
 * @param generation generation stamp owned by the discarded open edit
 */
void piece_tree_release_open(PieceTree* tree, NodeId root, u32 generation) {
    assert(tree != nullptr);
    if (node_id_is_null(root)) {
        return;
    }
    NodeId stack[AVL_MAX_DEPTH] = { 0 };
    u32 sp = 0;
    if (piece_tree_node_const(tree, root)->gen_stamp == generation) {
        stack[sp] = root;
        sp += 1U;
    }
    while (sp > 0) {
        sp -= 1U;
        NodeId id = stack[sp];
        const PieceNode* node = piece_tree_node_const(tree, id);
        NodeId left = node->left;
        NodeId right = node->right;
        if (!node_id_is_null(left)) {
            if (piece_tree_node_const(tree, left)->gen_stamp == generation) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = left;
                sp += 1U;
            }
        }
        if (!node_id_is_null(right)) {
            if (piece_tree_node_const(tree, right)->gen_stamp == generation) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = right;
                sp += 1U;
            }
        }
        slab_free(tree->nodes, id.raw);
    }
}

/**
 * assert structural, balance, line count, and backing slice invariants on a tree.
 *
 * @param tree non-null piece tree
 * @param root root node identifier to verify
 */
void piece_tree_verify_invariants(const PieceTree* tree, NodeId root) {
    assert(tree != nullptr);
    if (node_id_is_null(root)) {
        return;
    }
    VerifyFrame stack[AVL_MAX_DEPTH] = { 0 };
    u32 sp = 1U;
    stack[0] = (VerifyFrame){ .id = root, .min_bytes = 0, .max_bytes = UINT64_MAX };
    while (sp > 0) {
        sp -= 1U;
        VerifyFrame frame = stack[sp];
        assert(slab_is_live(tree->nodes, frame.id.raw));
        const PieceNode* node = piece_tree_node_const(tree, frame.id);
        assert(node->piece_len > 0 && node->piece_len <= PIECE_MAX_BYTES);
        [[maybe_unused]] ByteSlice slice = piece_tree_node_slice(tree, node);
        assert(slice.len == node->piece_len);
        assert(node->piece_lines == piece_tree_count_lf(slice));

        u8 left_h = piece_tree_node_height(tree, node->left);
        u8 right_h = piece_tree_node_height(tree, node->right);
        [[maybe_unused]] u8 expected_h = narrow_u8(static_cast(u32, max_u8(left_h, right_h)) + 1U);
        assert(node->height == expected_h);
        assert(left_h <= right_h + 1U && right_h <= left_h + 1U);

        u64 left_b = piece_tree_node_bytes(tree, node->left);
        u64 right_b = piece_tree_node_bytes(tree, node->right);
        [[maybe_unused]] u64 left_l = piece_tree_node_lines(tree, node->left);
        [[maybe_unused]] u64 right_l = piece_tree_node_lines(tree, node->right);
        assert(node->subtree_bytes == left_b + static_cast(u64, node->piece_len) + right_b);
        assert(node->subtree_lines == left_l + static_cast(u64, node->piece_lines) + right_l);
        assert(node->subtree_bytes >= frame.min_bytes && node->subtree_bytes <= frame.max_bytes);

        if (!node_id_is_null(node->left)) {
            assert(sp < AVL_MAX_DEPTH);
            stack[sp] = (VerifyFrame){ .id = node->left, .min_bytes = 0, .max_bytes = left_b };
            sp += 1U;
        }
        if (!node_id_is_null(node->right)) {
            assert(sp < AVL_MAX_DEPTH);
            stack[sp] = (VerifyFrame){ .id = node->right, .min_bytes = 0, .max_bytes = right_b };
            sp += 1U;
        }
    }
}
