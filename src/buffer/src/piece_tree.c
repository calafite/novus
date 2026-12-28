/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-28
 */
#include "piece_tree_internal.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "store_internal.h"
#include "text/utf8.h"

#include <assert.h>

constexpr u64 LF_SEARCH_TAIL = 4096;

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
    u8 source_kind;
    u64 src_offset;
    u32 piece_len;
    u32 piece_lines;
    u32 generation;
} NodeAllocSpec;

typedef struct {
    NodeId left;
    NodeId pivot;
    NodeId right;
    u32 generation;
} JoinPivotSpec;

typedef struct {
    NodeId root;
    u32 generation;
    u64 offset;
} SplitSpec;

typedef struct {
    NodeId root;
    u32 generation;
    PieceSpan span;
} SplitDeleteSpec;

typedef struct {
    SplitPathFrame frames[AVL_MAX_DEPTH];
    u32 depth;
    NodeId left_acc;
    NodeId right_acc;
    u32 generation;
} SplitState;

typedef struct {
    NodeId inline_ids[16];
    u64 inline_count;
    ByteBuffer* heap_ids;
    bool use_heap;
} PieceIdList;

/**
 * return a mutable pointer to a piece node by identifier.
 *
 * @param tree non-null piece tree
 * @param id live node identifier
 * @return mutable pointer to the piece node
 */
static PieceNode* get_node(PieceTree* tree, NodeId id) {
    return reinterpret_cast(PieceNode*, slab_get(tree->nodes, id.raw));
}

/**
 * return a read-only pointer to a piece node by identifier.
 *
 * @param tree non-null piece tree
 * @param id live node identifier
 * @return const pointer to the piece node
 */
static const PieceNode* get_node_const(const PieceTree* tree, NodeId id) {
    return reinterpret_cast(const PieceNode*, slab_get_const(tree->nodes, id.raw));
}

/**
 * return the height of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree height
 */
static u8 node_height(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return get_node_const(tree, id)->height;
}

/**
 * return the byte count of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree byte length
 */
static u64 node_bytes(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return get_node_const(tree, id)->subtree_bytes;
}

/**
 * return the line-feed count of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree line-feed count
 */
static u64 node_lines(const PieceTree* tree, NodeId id) {
    if (node_id_is_null(id)) {
        return 0;
    }
    return get_node_const(tree, id)->subtree_lines;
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
static ByteSlice node_slice(const PieceTree* tree, const PieceNode* node) {
    return slice_for_piece(tree, node->source_kind, node->src_offset, node->piece_len);
}

/**
 * count LF bytes inside a byte slice.
 *
 * @param slice byte slice to scan
 * @return number of LF bytes found
 */
static u32 count_lf(ByteSlice slice) {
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
 * return a valid UTF-8 chunk boundary length for splitting a long slice into pieces.
 *
 * @param slice remaining input slice to chunk
 * @return piece byte length within PIECE_MAX_BYTES
 */
static u32 choose_piece_chunk_len(ByteSlice slice) {
    if (slice.len <= static_cast(u64, PIECE_MAX_BYTES)) {
        return narrow_u32(slice.len);
    }
    u64 end = static_cast(u64, PIECE_MAX_BYTES);
    u64 tail_start = 0;
    if (end > LF_SEARCH_TAIL) {
        tail_start = end - LF_SEARCH_TAIL;
    }
    for (u64 index = end; index > tail_start; index -= 1U) {
        if (slice.ptr[index - 1U] == '\n') {
            return narrow_u32(index);
        }
    }
    if ((slice.ptr[end] & 0xC0U) != 0x80U) {
        return PIECE_MAX_BYTES;
    }
    u64 back = 1U;
    while (back < 4U) {
        if (end < back || (slice.ptr[end - back] & 0xC0U) != 0x80U) {
            break;
        }
        back += 1U;
    }
    if (end < back) {
        return PIECE_MAX_BYTES;
    }
    u64 lead = end - back;
    TextToken token = { 0 };
    if (!utf8_decode_next(slice, lead, &token) || token.is_raw_byte) {
        return PIECE_MAX_BYTES;
    }
    if (lead + token.byte_len > end && lead > 0) {
        return narrow_u32(lead);
    }
    return PIECE_MAX_BYTES;
}

/**
 * recompute height, subtree byte length, and subtree line count for a node.
 *
 * @param tree non-null piece tree
 * @param id live node identifier to refresh
 */
static void refresh_node(PieceTree* tree, NodeId id) {
    PieceNode* node = get_node(tree, id);
    u8 left_h = node_height(tree, node->left);
    u8 right_h = node_height(tree, node->right);
    u64 left_b = node_bytes(tree, node->left);
    u64 right_b = node_bytes(tree, node->right);
    u64 left_l = node_lines(tree, node->left);
    u64 right_l = node_lines(tree, node->right);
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
static ExecStatus alloc_piece_node(PieceTree* tree, NodeAllocSpec spec, NodeId* out_id) {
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
static ExecStatus ensure_mutable(PieceTree* tree, NodeId id, u32 generation, NodeId* out_id) {
    if (node_id_is_null(id)) {
        *out_id = NODE_NULL;
        return STATUS_OK;
    }
    const PieceNode* orig_node = get_node_const(tree, id);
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
    NodeId left_child = get_node_const(tree, node)->left;
    NodeId pivot = NODE_NULL;
    TRY(ensure_mutable(tree, left_child, generation, &pivot));
    NodeId pivot_left = get_node_const(tree, pivot)->left;
    NodeId pivot_right = get_node_const(tree, pivot)->right;
    if (node_height(tree, pivot_left) < node_height(tree, pivot_right)) {
        NodeId inner = NODE_NULL;
        TRY(ensure_mutable(tree, pivot_right, generation, &inner));
        NodeId inner_left = get_node_const(tree, inner)->left;
        NodeId inner_right = get_node_const(tree, inner)->right;
        get_node(tree, pivot)->right = inner_left;
        get_node(tree, node)->left = inner_right;
        get_node(tree, inner)->left = pivot;
        get_node(tree, inner)->right = node;
        refresh_node(tree, pivot);
        refresh_node(tree, node);
        refresh_node(tree, inner);
        *out_node = inner;
        return STATUS_OK;
    }
    get_node(tree, node)->left = pivot_right;
    get_node(tree, pivot)->right = node;
    refresh_node(tree, node);
    refresh_node(tree, pivot);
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
    NodeId right_child = get_node_const(tree, node)->right;
    NodeId pivot = NODE_NULL;
    TRY(ensure_mutable(tree, right_child, generation, &pivot));
    NodeId pivot_left = get_node_const(tree, pivot)->left;
    NodeId pivot_right = get_node_const(tree, pivot)->right;
    if (node_height(tree, pivot_right) < node_height(tree, pivot_left)) {
        NodeId inner = NODE_NULL;
        TRY(ensure_mutable(tree, pivot_left, generation, &inner));
        NodeId inner_left = get_node_const(tree, inner)->left;
        NodeId inner_right = get_node_const(tree, inner)->right;
        get_node(tree, pivot)->left = inner_right;
        get_node(tree, node)->right = inner_left;
        get_node(tree, inner)->right = pivot;
        get_node(tree, inner)->left = node;
        refresh_node(tree, pivot);
        refresh_node(tree, node);
        refresh_node(tree, inner);
        *out_node = inner;
        return STATUS_OK;
    }
    get_node(tree, node)->right = pivot_left;
    get_node(tree, pivot)->left = node;
    refresh_node(tree, node);
    refresh_node(tree, pivot);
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
    assert(get_node_const(tree, node)->gen_stamp == generation);
    NodeId left = get_node_const(tree, node)->left;
    NodeId right = get_node_const(tree, node)->right;
    i32 left_h = static_cast(i32, node_height(tree, left));
    i32 right_h = static_cast(i32, node_height(tree, right));
    if (left_h > right_h + 1) {
        return rebalance_left(tree, node, generation, out_node);
    }
    if (right_h > left_h + 1) {
        return rebalance_right(tree, node, generation, out_node);
    }
    refresh_node(tree, node);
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
    u8 target_h = node_height(tree, spec.right);
    NodeId scan = spec.left;
    if (!descend_right) {
        target_h = node_height(tree, spec.left);
        scan = spec.right;
    }
    u8 limit_h = narrow_u8(static_cast(u32, target_h) + 1U);
    NodeId path[AVL_MAX_DEPTH] = { 0 };
    u32 depth = 0;
    while (node_height(tree, scan) > limit_h) {
        assert(depth < AVL_MAX_DEPTH);
        TRY(ensure_mutable(tree, scan, spec.generation, &scan));
        path[depth] = scan;
        depth += 1U;
        if (descend_right) {
            scan = get_node_const(tree, scan)->right;
        } else {
            scan = get_node_const(tree, scan)->left;
        }
    }
    PieceNode* pivot_node = get_node(tree, spec.pivot);
    if (descend_right) {
        pivot_node->left = scan;
        pivot_node->right = spec.right;
    } else {
        pivot_node->left = spec.left;
        pivot_node->right = scan;
    }
    refresh_node(tree, spec.pivot);
    NodeId sub = spec.pivot;
    while (depth > 0) {
        depth -= 1U;
        NodeId parent = path[depth];
        if (descend_right) {
            get_node(tree, parent)->right = sub;
        } else {
            get_node(tree, parent)->left = sub;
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
    assert(get_node_const(tree, spec.pivot)->gen_stamp == spec.generation);
    u8 left_h = node_height(tree, spec.left);
    u8 right_h = node_height(tree, spec.right);
    if (left_h > narrow_u8(static_cast(u32, right_h) + 1U)) {
        return avl_join_spine(tree, spec, true, out_root);
    }
    if (right_h > narrow_u8(static_cast(u32, left_h) + 1U)) {
        return avl_join_spine(tree, spec, false, out_root);
    }
    PieceNode* pivot_node = get_node(tree, spec.pivot);
    pivot_node->left = spec.left;
    pivot_node->right = spec.right;
    refresh_node(tree, spec.pivot);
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
        TRY(ensure_mutable(tree, scan, generation, &scan));
        path[depth] = scan;
        depth += 1U;
        NodeId right = get_node_const(tree, scan)->right;
        if (node_id_is_null(right)) {
            break;
        }
        scan = right;
    }
    NodeId max_node = path[depth - 1U];
    NodeId sub = get_node_const(tree, max_node)->left;
    PieceNode* max_ptr = get_node(tree, max_node);
    max_ptr->left = NODE_NULL;
    max_ptr->right = NODE_NULL;
    refresh_node(tree, max_node);

    depth -= 1U;
    while (depth > 0) {
        depth -= 1U;
        NodeId parent = path[depth];
        get_node(tree, parent)->right = sub;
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
static ExecStatus avl_join(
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
 * free all nodes stamped with generation reachable from root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier to traverse
 * @param generation generation stamp eligible for release
 */
static void release_open_subtree(PieceTree* tree, NodeId root, u32 generation) {
    if (node_id_is_null(root)) {
        return;
    }
    NodeId stack[AVL_MAX_DEPTH] = { 0 };
    u32 sp = 0;
    if (get_node_const(tree, root)->gen_stamp == generation) {
        stack[sp] = root;
        sp += 1U;
    }
    while (sp > 0) {
        sp -= 1U;
        NodeId id = stack[sp];
        const PieceNode* node = get_node_const(tree, id);
        NodeId left = node->left;
        NodeId right = node->right;
        if (!node_id_is_null(left)) {
            if (get_node_const(tree, left)->gen_stamp == generation) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = left;
                sp += 1U;
            }
        }
        if (!node_id_is_null(right)) {
            if (get_node_const(tree, right)->gen_stamp == generation) {
                assert(sp < AVL_MAX_DEPTH);
                stack[sp] = right;
                sp += 1U;
            }
        }
        slab_free(tree->nodes, id.raw);
    }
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
    TRY(ensure_mutable(tree, id, generation, &mut_id));
    PieceNode* node = get_node(tree, mut_id);
    node->left = NODE_NULL;
    node->right = NODE_NULL;
    refresh_node(tree, mut_id);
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
    const PieceNode* orig_node = get_node_const(tree, target);
    u8 source_kind = orig_node->source_kind;
    u64 src_offset = orig_node->src_offset;
    u32 orig_len = orig_node->piece_len;
    NodeId orig_left = orig_node->left;
    NodeId orig_right = orig_node->right;
    ByteSlice left_slice = slice_for_piece(tree, source_kind, src_offset, split_offset);
    ByteSlice right_slice = slice_for_piece(
        tree, source_kind, src_offset + static_cast(u64, split_offset), orig_len - split_offset
    );
    u32 left_lines = count_lf(left_slice);
    u32 right_lines = count_lf(right_slice);
    NodeAllocSpec right_spec = {
        .source_kind = source_kind,
        .src_offset = src_offset + static_cast(u64, split_offset),
        .piece_len = orig_len - split_offset,
        .piece_lines = right_lines,
        .generation = state->generation,
    };
    NodeId right_piece = NODE_NULL;
    TRY(alloc_piece_node(tree, right_spec, &right_piece));
    NodeId left_piece = NODE_NULL;
    ExecStatus status = ensure_mutable(tree, target, state->generation, &left_piece);
    if (status != STATUS_OK) {
        slab_free(tree->nodes, right_piece.raw);
        return status;
    }
    PieceNode* left_ptr = get_node(tree, left_piece);
    left_ptr->piece_len = split_offset;
    left_ptr->piece_lines = left_lines;
    left_ptr->left = NODE_NULL;
    left_ptr->right = NODE_NULL;
    refresh_node(tree, left_piece);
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
    const PieceNode* orig_node = get_node_const(tree, target);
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
        const PieceNode* orig_frame = get_node_const(tree, frame.id);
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
static ExecStatus avl_split(PieceTree* tree, SplitSpec spec, NodeId* out_left, NodeId* out_right) {
    if (node_id_is_null(spec.root) || spec.offset == 0) {
        *out_left = NODE_NULL;
        *out_right = spec.root;
        return STATUS_OK;
    }
    if (spec.offset >= node_bytes(tree, spec.root)) {
        *out_left = spec.root;
        *out_right = NODE_NULL;
        return STATUS_OK;
    }
    SplitState state = { .generation = spec.generation };
    NodeId scan = spec.root;
    u64 rem = spec.offset;
    for (;;) {
        const PieceNode* node = get_node_const(tree, scan);
        u64 left_b = node_bytes(tree, node->left);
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
static NodeId build_balanced_from_ids(PieceTree* tree, const NodeId* ids, u64 count) {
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
        PieceNode* node = get_node(tree, node_id);
        node->left = left;
        node->right = right;
        refresh_node(tree, node_id);
        sp -= 1U;
    }
    return ids[count / 2U];
}

/**
 * check whether a piece node can absorb a contiguous add-store append in place.
 *
 * @param tree non-null piece tree
 * @param node piece node ending at the insertion offset
 * @param generation active write generation
 * @param text_len byte length of the candidate append
 * @return true when appending can coalesce into node
 */
static bool can_coalesce_node(
    const PieceTree* tree,
    const PieceNode* node,
    u32 generation,
    u64 text_len
) {
    if (node->gen_stamp != generation || node->source_kind != PIECE_SRC_ADD) {
        return false;
    }
    if (static_cast(u64, node->piece_len) + text_len > static_cast(u64, PIECE_MAX_BYTES)) {
        return false;
    }
    return add_store_can_coalesce(tree->add, node->src_offset + node->piece_len, text_len);
}

/**
 * clone ancestors along path and append text directly onto the target add-store piece.
 *
 * @param tree non-null piece tree
 * @param path ancestor chain ending with the target piece node
 * @param depth number of entries in path
 * @param generation active write generation
 * @param text bytes to append in place
 * @return updated root identifier on success, or NODE_NULL if ancestor cloning failed
 */
static NodeId commit_coalesce_path(
    PieceTree* tree,
    const NodeId* path,
    u32 depth,
    u32 generation,
    ByteSlice text
) {
    NodeId mut_path[AVL_MAX_DEPTH] = { 0 };
    bool was_right[AVL_MAX_DEPTH] = { false };
    bool cloned_new[AVL_MAX_DEPTH] = { false };
    for (u32 index = 0; index + 1U < depth; index += 1U) {
        was_right[index] = node_id_eq(get_node_const(tree, path[index])->right, path[index + 1U]);
        u32 prev_gen = get_node_const(tree, path[index])->gen_stamp;
        ExecStatus status = ensure_mutable(tree, path[index], generation, &mut_path[index]);
        if (status != STATUS_OK) {
            for (u32 free_idx = 0; free_idx < index; free_idx += 1U) {
                if (cloned_new[free_idx]) {
                    slab_free(tree->nodes, mut_path[free_idx].raw);
                }
            }
            return NODE_NULL;
        }
        cloned_new[index] = prev_gen != generation;
    }
    NodeId target = path[depth - 1U];
    u64 appended_offset = 0;
    [[maybe_unused]] ExecStatus status = add_store_append(tree->add, text, &appended_offset);
    assert(status == STATUS_OK);
    PieceNode* target_ptr = get_node(tree, target);
    assert(appended_offset == target_ptr->src_offset + target_ptr->piece_len);
    target_ptr->piece_len += narrow_u32(text.len);
    target_ptr->piece_lines += count_lf(text);
    refresh_node(tree, target);
    NodeId child = target;
    u32 index = depth - 1U;
    while (index > 0) {
        index -= 1U;
        NodeId mut_parent = mut_path[index];
        if (was_right[index]) {
            get_node(tree, mut_parent)->right = child;
        } else {
            get_node(tree, mut_parent)->left = child;
        }
        refresh_node(tree, mut_parent);
        child = mut_parent;
    }
    return child;
}

/**
 * attempt to append text directly onto the preceding piece in the active generation.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param spec insertion generation, byte offset, and text slice
 * @return true when text was coalesced in place
 */
static bool try_coalesce_insert(PieceTree* tree, NodeId* root, PieceInsertSpec spec) {
    if (node_id_is_null(*root) || spec.offset == 0) {
        return false;
    }
    if (spec.text.len == 0 || spec.text.len > static_cast(u64, PIECE_MAX_BYTES)) {
        return false;
    }
    NodeId path[AVL_MAX_DEPTH] = { 0 };
    u32 depth = 0;
    NodeId scan = *root;
    u64 rem = spec.offset;
    while (!node_id_is_null(scan)) {
        assert(depth < AVL_MAX_DEPTH);
        path[depth] = scan;
        depth += 1U;
        const PieceNode* node = get_node_const(tree, scan);
        u64 left_b = node_bytes(tree, node->left);
        u64 piece_end = left_b + static_cast(u64, node->piece_len);
        if (rem <= left_b) {
            scan = node->left;
        } else if (rem == piece_end) {
            if (!can_coalesce_node(tree, node, spec.generation, spec.text.len)) {
                return false;
            }
            NodeId updated = commit_coalesce_path(tree, path, depth, spec.generation, spec.text);
            if (node_id_is_null(updated)) {
                return false;
            }
            *root = updated;
            return true;
        } else if (rem < piece_end) {
            return false;
        } else {
            rem -= piece_end;
            scan = node->right;
        }
    }
    return false;
}

/**
 * release an array of newly allocated piece node identifiers back to the slab pool.
 *
 * @param tree non-null piece tree
 * @param ids array of node identifiers to free
 * @param count number of identifiers in ids
 */
static void free_node_ids(PieceTree* tree, const NodeId* ids, u64 count) {
    for (u64 index = 0; index < count; index += 1U) {
        slab_free(tree->nodes, ids[index].raw);
    }
}

/**
 * append a node identifier to an inline-then-heap identifier list.
 *
 * @param list target identifier list
 * @param allocator valid allocator used if list spills to heap storage
 * @param id node identifier to append
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus piece_id_list_push(PieceIdList* list, Allocator allocator, NodeId id) {
    if (!list->use_heap && list->inline_count < 16U) {
        list->inline_ids[list->inline_count] = id;
        list->inline_count += 1U;
        return STATUS_OK;
    }
    if (!list->use_heap) {
        TRY(byte_buffer_create(allocator, 0, &list->heap_ids));
        TRY(byte_buffer_append(
            list->heap_ids, slice_from_parts(
                                reinterpret_cast(const u8*, list->inline_ids),
                                static_cast(u64, sizeof(list->inline_ids))
                            )
        ));
        list->use_heap = true;
    }
    return byte_buffer_append(
        list->heap_ids,
        slice_from_parts(reinterpret_cast(const u8*, &id), static_cast(u64, sizeof(NodeId)))
    );
}

/**
 * return the active slice and count of identifiers in a PieceIdList.
 *
 * @param list source identifier list
 * @param out_count non-null output receiving the element count
 * @return read-only pointer to the contiguous NodeId array
 */
static const NodeId* piece_id_list_data(const PieceIdList* list, u64* out_count) {
    if (!list->use_heap) {
        *out_count = list->inline_count;
        return list->inline_ids;
    }
    *out_count = byte_buffer_length(list->heap_ids) / static_cast(u64, sizeof(NodeId));
    return reinterpret_cast(const NodeId*, byte_buffer_data(list->heap_ids));
}

/**
 * append text chunks to the add store and assemble a balanced AVL subtree of piece nodes.
 *
 * @param tree non-null piece tree
 * @param generation active write generation
 * @param text text bytes to append
 * @param out_mid non-null output receiving the balanced subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus build_add_pieces_tree(
    PieceTree* tree,
    u32 generation,
    ByteSlice text,
    NodeId* out_mid
) {
    PieceIdList list = { 0 };
    u64 offset = 0;
    ExecStatus status = STATUS_OK;
    while (offset < text.len) {
        ByteSlice rem = slice_sub(text, offset, text.len);
        u32 chunk_len = choose_piece_chunk_len(rem);
        ByteSlice chunk = slice_take(rem, static_cast(u64, chunk_len));
        u64 src_offset = 0;
        TRY_CLEANUP(add_store_append(tree->add, chunk, &src_offset));
        NodeAllocSpec spec = {
            .source_kind = PIECE_SRC_ADD,
            .src_offset = src_offset,
            .piece_len = chunk_len,
            .piece_lines = count_lf(chunk),
            .generation = generation,
        };
        NodeId id = NODE_NULL;
        TRY_CLEANUP(alloc_piece_node(tree, spec, &id));
        status = piece_id_list_push(&list, tree->allocator, id);
        if (status != STATUS_OK) {
            slab_free(tree->nodes, id.raw);
            goto cleanup;
        }
        offset += static_cast(u64, chunk_len);
    }
    u64 count = 0;
    const NodeId* ids = piece_id_list_data(&list, &count);
    *out_mid = build_balanced_from_ids(tree, ids, count);
    byte_buffer_destroy(list.heap_ids);
    return STATUS_OK;

cleanup:
    u64 count_cleanup = 0;
    free_node_ids(tree, piece_id_list_data(&list, &count_cleanup), count_cleanup);
    byte_buffer_destroy(list.heap_ids);
    return status;
}

/**
 * snap a byte offset to the start or end of any enclosing UTF-8 codepoint.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset byte offset to snap
 * @param ceil_dir true to round upward, false to round downward
 * @return snapped byte offset
 */
static u64 snap_codepoint_impl(const PieceTree* tree, NodeId root, u64 offset, bool ceil_dir) {
    u64 total = piece_tree_total_bytes(tree, root);
    if (offset >= total) {
        return total;
    }
    if (offset == 0) {
        return 0;
    }
    u64 win_start = 0;
    if (offset >= 3U) {
        win_start = offset - 3U;
    }
    u64 win_end = min_u64(total, offset + 4U);
    u64 win_len = win_end - win_start;
    u8 win[8] = { 0 };
    if (piece_tree_read(tree, root, win_start, win_len, win) != STATUS_OK) {
        return offset;
    }
    u64 rel = offset - win_start;
    if ((win[rel] & 0xC0U) != 0x80U) {
        return offset;
    }
    u64 back = 1U;
    while (back < 4U) {
        if (rel < back || (win[rel - back] & 0xC0U) != 0x80U) {
            break;
        }
        back += 1U;
    }
    if (rel < back) {
        return offset;
    }
    u64 lead_rel = rel - back;
    TextToken token = { 0 };
    if (!utf8_decode_next(slice_from_parts(win, win_len), lead_rel, &token) || token.is_raw_byte) {
        return offset;
    }
    if (lead_rel + token.byte_len <= rel) {
        return offset;
    }
    if (ceil_dir) {
        return win_start + lead_rel + token.byte_len;
    }
    return win_start + lead_rel;
}

/**
 * push the left spine starting at start onto the cursor stack.
 *
 * @param cursor non-null streaming cursor
 * @param start subtree root to descend
 */
static void cursor_push_leftmost(PieceCursor* cursor, NodeId start) {
    NodeId node_id = start;
    while (!node_id_is_null(node_id)) {
        assert(cursor->depth < AVL_MAX_DEPTH);
        cursor->stack[cursor->depth] = node_id;
        cursor->depth += 1U;
        node_id = get_node_const(cursor->tree, node_id)->left;
    }
}

/**
 * push the right spine starting at start onto the cursor stack.
 *
 * @param cursor non-null streaming cursor
 * @param start subtree root to descend
 */
static void cursor_push_rightmost(PieceCursor* cursor, NodeId start) {
    NodeId node_id = start;
    while (!node_id_is_null(node_id)) {
        assert(cursor->depth < AVL_MAX_DEPTH);
        cursor->stack[cursor->depth] = node_id;
        cursor->depth += 1U;
        node_id = get_node_const(cursor->tree, node_id)->right;
    }
}

/**
 * descend the tree to populate cursor stack at the piece containing offset.
 *
 * @param cursor non-null streaming cursor
 * @param offset byte offset strictly less than total_bytes
 */
static void cursor_seek_at_byte(PieceCursor* cursor, u64 offset) {
    cursor->depth = 0;
    cursor->piece_start = 0;
    NodeId node_id = cursor->root;
    u64 rem = offset;
    while (!node_id_is_null(node_id)) {
        assert(cursor->depth < AVL_MAX_DEPTH);
        cursor->stack[cursor->depth] = node_id;
        cursor->depth += 1U;
        const PieceNode* node = get_node_const(cursor->tree, node_id);
        u64 left_b = node_bytes(cursor->tree, node->left);
        u64 piece_end = left_b + static_cast(u64, node->piece_len);
        if (rem < left_b) {
            node_id = node->left;
        } else if (rem < piece_end) {
            cursor->piece_start += left_b;
            return;
        } else {
            cursor->piece_start += piece_end;
            rem -= piece_end;
            node_id = node->right;
        }
    }
    cursor->depth = 0;
}

/**
 * step a positioned cursor forward to the next piece in document order.
 *
 * @param cursor non-null positioned cursor
 */
static void cursor_advance_next(PieceCursor* cursor) {
    assert(cursor->depth > 0);
    NodeId top = cursor->stack[cursor->depth - 1U];
    const PieceNode* node = get_node_const(cursor->tree, top);
    cursor->piece_start += node->piece_len;
    if (!node_id_is_null(node->right)) {
        cursor_push_leftmost(cursor, node->right);
        return;
    }
    while (cursor->depth > 1U) {
        NodeId child = cursor->stack[cursor->depth - 1U];
        NodeId parent = cursor->stack[cursor->depth - 2U];
        cursor->depth = static_cast(u8, cursor->depth - 1U);
        if (node_id_eq(get_node_const(cursor->tree, parent)->left, child)) {
            return;
        }
    }
    cursor->depth = 0;
}

/**
 * step a positioned cursor backward to the previous piece in document order.
 *
 * @param cursor non-null positioned cursor
 */
static void cursor_advance_prev(PieceCursor* cursor) {
    assert(cursor->depth > 0);
    NodeId top = cursor->stack[cursor->depth - 1U];
    const PieceNode* node = get_node_const(cursor->tree, top);
    if (!node_id_is_null(node->left)) {
        cursor_push_rightmost(cursor, node->left);
        const PieceNode* prev_node =
            get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
        assert(cursor->piece_start >= prev_node->piece_len);
        cursor->piece_start -= prev_node->piece_len;
        return;
    }
    while (cursor->depth > 1U) {
        NodeId child = cursor->stack[cursor->depth - 1U];
        NodeId parent = cursor->stack[cursor->depth - 2U];
        cursor->depth = static_cast(u8, cursor->depth - 1U);
        if (node_id_eq(get_node_const(cursor->tree, parent)->right, child)) {
            const PieceNode* prev_node = get_node_const(cursor->tree, parent);
            assert(cursor->piece_start >= prev_node->piece_len);
            cursor->piece_start -= prev_node->piece_len;
            return;
        }
    }
    cursor->depth = 0;
}

/**
 * initialize a piece tree bound to original and add stores.
 *
 * @param tree piece tree to initialize
 * @param orig non-null original backing store
 * @param add non-null append-only add store
 * @param initial_cap initial slab node capacity
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_init(
    PieceTree* tree,
    Allocator allocator,
    OrigStore* orig,
    AddStore* add,
    u32 initial_cap
) {
    assert(tree != nullptr);
    assert(allocator_is_valid(allocator));
    assert(orig != nullptr);
    assert(add != nullptr);
    *tree = (PieceTree){
        .allocator = allocator,
        .nodes = nullptr,
        .last_compact_cap = 0,
        .orig = orig,
        .add = add,
    };
    ExecStatus status = slab_create(
        allocator, static_cast(u32, sizeof(PieceNode)), static_cast(u32, alignof(PieceNode)),
        initial_cap, &tree->nodes
    );
    if (status == STATUS_OK) {
        tree->last_compact_cap = slab_capacity(tree->nodes);
    }
    return status;
}

/**
 * release slab storage owned by a piece tree and reset its fields.
 *
 * @param tree non-null piece tree to destroy
 */
void piece_tree_destroy(PieceTree* tree) {
    assert(tree != nullptr);
    slab_destroy(tree->nodes);
    *tree = (PieceTree){ 0 };
}

/**
 * build a balanced initial tree covering the full original store.
 *
 * @param tree non-null initialized piece tree
 * @param out_root non-null output receiving the created root node identifier
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_build_orig(PieceTree* tree, NodeId* out_root) {
    assert(tree != nullptr);
    assert(out_root != nullptr);
    ByteSlice orig = mapped_buffer_slice(tree->orig->backing);
    if (orig.len == 0) {
        *out_root = NODE_NULL;
        return STATUS_OK;
    }
    ByteBuffer* ids_buf = nullptr;
    TRY(byte_buffer_create(tree->allocator, 0, &ids_buf));
    u64 offset = 0;
    ExecStatus status = STATUS_OK;
    while (offset < orig.len) {
        u64 win_len = min_u64(orig.len - offset, static_cast(u64, PIECE_MAX_BYTES) + 4U);
        ByteSlice rem = slice_from_parts(orig.ptr + offset, win_len);
        u32 chunk_len = choose_piece_chunk_len(rem);
        ByteSlice piece_slice = slice_from_parts(orig.ptr + offset, static_cast(u64, chunk_len));
        NodeAllocSpec spec = {
            .source_kind = PIECE_SRC_ORIG,
            .src_offset = offset,
            .piece_len = chunk_len,
            .piece_lines = count_lf(piece_slice),
            .generation = 0,
        };
        NodeId id = NODE_NULL;
        TRY_CLEANUP(alloc_piece_node(tree, spec, &id));
        status = byte_buffer_append(
            ids_buf,
            slice_from_parts(reinterpret_cast(const u8*, &id), static_cast(u64, sizeof(NodeId)))
        );
        if (status != STATUS_OK) {
            slab_free(tree->nodes, id.raw);
            goto cleanup;
        }
        offset += static_cast(u64, chunk_len);
    }
    u64 count = byte_buffer_length(ids_buf) / static_cast(u64, sizeof(NodeId));
    *out_root = build_balanced_from_ids(
        tree, reinterpret_cast(const NodeId*, byte_buffer_data(ids_buf)), count
    );
    byte_buffer_destroy(ids_buf);
    return STATUS_OK;

cleanup:
    free_node_ids(
        tree, reinterpret_cast(const NodeId*, byte_buffer_data(ids_buf)),
        byte_buffer_length(ids_buf) / static_cast(u64, sizeof(NodeId))
    );
    byte_buffer_destroy(ids_buf);
    return status;
}

/**
 * return the total byte length spanned by a tree root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier, or NODE_NULL for empty text
 * @return total byte length
 */
u64 piece_tree_total_bytes(const PieceTree* tree, NodeId root) {
    assert(tree != nullptr);
    return node_bytes(tree, root);
}

/**
 * return the total line count spanned by a tree root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier, or NODE_NULL for empty text
 * @return line count, always at least one
 */
u64 piece_tree_line_count(const PieceTree* tree, NodeId root) {
    assert(tree != nullptr);
    return node_lines(tree, root) + 1ULL;
}

/**
 * resolve the starting byte offset of a zero-based line.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param line_index zero-based line index
 * @param out_byte_offset non-null output receiving the starting byte offset
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when out of range
 */
[[nodiscard]] ExecStatus piece_tree_line_start(
    const PieceTree* tree,
    NodeId root,
    u64 line_index,
    u64* out_byte_offset
) {
    assert(tree != nullptr);
    assert(out_byte_offset != nullptr);
    if (line_index >= piece_tree_line_count(tree, root)) {
        return STATUS_ERR_INVALID;
    }
    if (line_index == 0) {
        *out_byte_offset = 0;
        return STATUS_OK;
    }
    u64 rem_lf = line_index - 1ULL;
    u64 byte_acc = 0;
    NodeId scan = root;
    while (!node_id_is_null(scan)) {
        const PieceNode* node = get_node_const(tree, scan);
        u64 left_l = node_lines(tree, node->left);
        u64 left_b = node_bytes(tree, node->left);
        if (rem_lf < left_l) {
            scan = node->left;
        } else if (rem_lf < left_l + static_cast(u64, node->piece_lines)) {
            byte_acc += left_b;
            rem_lf -= left_l;
            ByteSlice slice = node_slice(tree, node);
            u64 offset = 0;
            u64 found = 0;
            while (slice_find_byte(slice_sub(slice, offset, slice.len), '\n', &found)) {
                if (rem_lf == 0) {
                    *out_byte_offset = byte_acc + offset + found + 1ULL;
                    return STATUS_OK;
                }
                rem_lf -= 1ULL;
                offset += found + 1ULL;
            }
            return STATUS_ERR_INVALID;
        } else {
            byte_acc += left_b + static_cast(u64, node->piece_len);
            rem_lf -= left_l + static_cast(u64, node->piece_lines);
            scan = node->right;
        }
    }
    return STATUS_ERR_INVALID;
}

/**
 * resolve the byte range of a zero-based line excluding any trailing LF.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param line_index zero-based line index
 * @param out_start non-null output receiving the inclusive starting offset
 * @param out_end_excl_lf non-null output receiving the exclusive ending offset before LF
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when out of range
 */
[[nodiscard]] ExecStatus piece_tree_line_range(
    const PieceTree* tree,
    NodeId root,
    u64 line_index,
    u64* out_start,
    u64* out_end_excl_lf
) {
    assert(tree != nullptr);
    assert(out_start != nullptr);
    assert(out_end_excl_lf != nullptr);
    u64 line_count = piece_tree_line_count(tree, root);
    if (line_index >= line_count) {
        return STATUS_ERR_INVALID;
    }
    u64 start = 0;
    TRY(piece_tree_line_start(tree, root, line_index, &start));
    u64 end = 0;
    if (line_index + 1ULL < line_count) {
        u64 next_start = 0;
        TRY(piece_tree_line_start(tree, root, line_index + 1ULL, &next_start));
        assert(next_start > 0);
        end = next_start - 1ULL;
    } else {
        end = piece_tree_total_bytes(tree, root);
    }
    *out_start = start;
    *out_end_excl_lf = end;
    return STATUS_OK;
}

/**
 * scan a piece prefix to count LF bytes and locate the line start offset.
 *
 * @param sub prefix byte slice within a piece node
 * @param out_last_lf non-null output receiving the offset immediately after the last LF
 * @return number of LF bytes found inside sub
 */
static u64 scan_prefix_lfs(ByteSlice sub, u64* out_last_lf) {
    u64 local_lfs = 0;
    u64 last_lf_after = 0;
    u64 offset = 0;
    u64 found = 0;
    while (offset < sub.len) {
        if (!slice_find_byte(slice_sub(sub, offset, sub.len), '\n', &found)) {
            break;
        }
        local_lfs += 1ULL;
        offset += found + 1ULL;
        last_lf_after = offset;
    }
    *out_last_lf = last_lf_after;
    return local_lfs;
}

/**
 * map a byte offset to its containing zero-based line and line starting offset.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param byte_offset byte offset within the document
 * @param out_line_index non-null output receiving the zero-based line index
 * @param out_line_start optional output receiving the line starting byte offset
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when past EOF
 */
[[nodiscard]] ExecStatus piece_tree_byte_to_line(
    const PieceTree* tree,
    NodeId root,
    u64 byte_offset,
    u64* out_line_index,
    u64* out_line_start
) {
    assert(tree != nullptr);
    assert(out_line_index != nullptr);
    if (byte_offset > piece_tree_total_bytes(tree, root)) {
        return STATUS_ERR_INVALID;
    }
    if (byte_offset == 0 || node_id_is_null(root)) {
        *out_line_index = 0;
        if (out_line_start != nullptr) {
            *out_line_start = 0;
        }
        return STATUS_OK;
    }
    u64 lines_before = 0;
    u64 rem = byte_offset;
    u64 piece_base = 0;
    NodeId scan = root;
    while (!node_id_is_null(scan)) {
        const PieceNode* node = get_node_const(tree, scan);
        u64 left_b = node_bytes(tree, node->left);
        u64 left_l = node_lines(tree, node->left);
        u64 piece_end = left_b + static_cast(u64, node->piece_len);
        if (rem <= left_b) {
            scan = node->left;
        } else if (rem <= piece_end) {
            lines_before += left_l;
            piece_base += left_b;
            u64 last_lf_after = 0;
            u64 local_lfs =
                scan_prefix_lfs(slice_take(node_slice(tree, node), rem - left_b), &last_lf_after);
            u64 line_index = lines_before + local_lfs;
            *out_line_index = line_index;
            if (out_line_start == nullptr) {
                return STATUS_OK;
            }
            if (local_lfs > 0) {
                *out_line_start = piece_base + last_lf_after;
                return STATUS_OK;
            }
            return piece_tree_line_start(tree, root, line_index, out_line_start);
        } else {
            lines_before += left_l + static_cast(u64, node->piece_lines);
            piece_base += piece_end;
            rem -= piece_end;
            scan = node->right;
        }
    }
    return STATUS_ERR_INVALID;
}

/**
 * copy a contiguous byte range from a tree into caller memory.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset starting byte offset to copy from
 * @param length number of bytes to copy
 * @param dest destination buffer pointer, nullable only when length is zero
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID when out of range
 */
[[nodiscard]] ExecStatus piece_tree_read(
    const PieceTree* tree,
    NodeId root,
    u64 offset,
    u64 length,
    u8* dest
) {
    assert(tree != nullptr);
    assert(dest != nullptr || length == 0);
    u64 total = piece_tree_total_bytes(tree, root);
    if (offset > total || length > total - offset) {
        return STATUS_ERR_INVALID;
    }
    if (length == 0) {
        return STATUS_OK;
    }
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, tree, root, offset);
    u64 copied = 0;
    ByteSlice chunk = slice_empty();
    while (copied < length) {
        if (!piece_cursor_next_chunk(&cursor, &chunk)) {
            break;
        }
        u64 take = min_u64(chunk.len, length - copied);
        core_memcpy(dest + copied, chunk.ptr, take);
        copied += take;
    }
    assert(copied == length);
    return STATUS_OK;
}

/**
 * snap a byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
u64 piece_tree_snap_codepoint_floor(const PieceTree* tree, NodeId root, u64 offset) {
    assert(tree != nullptr);
    return snap_codepoint_impl(tree, root, offset, false);
}

/**
 * snap a byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
u64 piece_tree_snap_codepoint_ceil(const PieceTree* tree, NodeId root, u64 offset) {
    assert(tree != nullptr);
    return snap_codepoint_impl(tree, root, offset, true);
}

/**
 * insert text at an already snapped byte offset in the active generation.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param spec insertion generation, snapped offset, and text slice
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus insert_at_snapped(PieceTree* tree, NodeId* root, PieceInsertSpec spec) {
    if (spec.text.len == 0) {
        return STATUS_OK;
    }
    if (try_coalesce_insert(tree, root, spec)) {
        return STATUS_OK;
    }
    NodeId mid = NODE_NULL;
    TRY(build_add_pieces_tree(tree, spec.generation, spec.text, &mid));
    SplitSpec split_spec = {
        .root = *root,
        .generation = spec.generation,
        .offset = spec.offset,
    };
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(avl_split(tree, split_spec, &left, &right));
    NodeId left_mid = NODE_NULL;
    TRY(avl_join(tree, left, mid, spec.generation, &left_mid));
    return avl_join(tree, left_mid, right, spec.generation, root);
}

/**
 * insert UTF-8 text at a snapped byte offset using copy-on-write for the given generation.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param spec insertion generation, requested offset, and text slice
 * @param out_actual_offset optional output receiving the snapped insertion offset
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_insert(
    PieceTree* tree,
    NodeId* root,
    PieceInsertSpec spec,
    u64* out_actual_offset
) {
    assert(tree != nullptr);
    assert(root != nullptr);
    assert(spec.text.ptr != nullptr || spec.text.len == 0);
    u64 actual_offset = piece_tree_snap_codepoint_floor(tree, *root, spec.offset);
    if (out_actual_offset != nullptr) {
        *out_actual_offset = actual_offset;
    }
    PieceInsertSpec snapped = {
        .generation = spec.generation,
        .offset = actual_offset,
        .text = spec.text,
    };
    return insert_at_snapped(tree, root, snapped);
}

/**
 * clamp and snap a requested deletion span to UTF-8 codepoint boundaries.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param raw_span requested byte offset and length
 * @return snapped byte offset and length
 */
static PieceSpan snap_delete_span(const PieceTree* tree, NodeId root, PieceSpan raw_span) {
    u64 total = piece_tree_total_bytes(tree, root);
    u64 clamped_start = min_u64(raw_span.offset, total);
    u64 clamped_end = clamped_start + min_u64(raw_span.length, total - clamped_start);
    u64 start = piece_tree_snap_codepoint_floor(tree, root, clamped_start);
    u64 end = start;
    if (clamped_end != clamped_start) {
        end = piece_tree_snap_codepoint_ceil(tree, root, clamped_end);
    }
    return (PieceSpan){ .offset = start, .length = end - start };
}

/**
 * split out and release the deleted span owned by generation, returning remaining edges.
 *
 * @param tree non-null piece tree
 * @param spec root node, write generation, and snapped delete span
 * @param out_left non-null output receiving the prefix subtree root
 * @param out_right non-null output receiving the suffix subtree root
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus split_delete_span(
    PieceTree* tree,
    SplitDeleteSpec spec,
    NodeId* out_left,
    NodeId* out_right
) {
    SplitSpec first_split = {
        .root = spec.root,
        .generation = spec.generation,
        .offset = spec.span.offset,
    };
    NodeId left = NODE_NULL;
    NodeId mid_right = NODE_NULL;
    TRY(avl_split(tree, first_split, &left, &mid_right));
    SplitSpec second_split = {
        .root = mid_right,
        .generation = spec.generation,
        .offset = spec.span.length,
    };
    NodeId deleted = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(avl_split(tree, second_split, &deleted, &right));
    release_open_subtree(tree, deleted, spec.generation);
    *out_left = left;
    *out_right = right;
    return STATUS_OK;
}

/**
 * delete a snapped byte span using copy-on-write for the given generation.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param spec deletion generation, requested offset, and byte length
 * @param out_span optional output receiving the snapped offset and deleted length
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_delete(
    PieceTree* tree,
    NodeId* root,
    PieceDeleteSpec spec,
    PieceSpan* out_span
) {
    assert(tree != nullptr);
    assert(root != nullptr);
    PieceSpan snapped =
        snap_delete_span(tree, *root, (PieceSpan){ .offset = spec.offset, .length = spec.length });
    if (out_span != nullptr) {
        *out_span = snapped;
    }
    if (snapped.length == 0) {
        return STATUS_OK;
    }
    SplitDeleteSpec del_spec = {
        .root = *root,
        .generation = spec.generation,
        .span = snapped,
    };
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(split_delete_span(tree, del_spec, &left, &right));
    return avl_join(tree, left, right, spec.generation, root);
}

/**
 * replace a snapped byte span with new text using copy-on-write for the given generation.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param spec replacement generation, requested offset, delete length, and inserted text
 * @param out_span optional output receiving the snapped offset and deleted length
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_replace(
    PieceTree* tree,
    NodeId* root,
    PieceReplaceSpec spec,
    PieceSpan* out_span
) {
    assert(tree != nullptr);
    assert(root != nullptr);
    assert(spec.text.ptr != nullptr || spec.text.len == 0);
    PieceSpan snapped = snap_delete_span(
        tree, *root, (PieceSpan){ .offset = spec.offset, .length = spec.delete_length }
    );
    if (out_span != nullptr) {
        *out_span = snapped;
    }
    if (snapped.length == 0) {
        PieceInsertSpec insert_spec = {
            .generation = spec.generation,
            .offset = snapped.offset,
            .text = spec.text,
        };
        return insert_at_snapped(tree, root, insert_spec);
    }
    SplitDeleteSpec del_spec = {
        .root = *root,
        .generation = spec.generation,
        .span = snapped,
    };
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(split_delete_span(tree, del_spec, &left, &right));
    if (spec.text.len == 0) {
        return avl_join(tree, left, right, spec.generation, root);
    }
    NodeId mid = NODE_NULL;
    TRY(build_add_pieces_tree(tree, spec.generation, spec.text, &mid));
    NodeId left_mid = NODE_NULL;
    TRY(avl_join(tree, left, mid, spec.generation, &left_mid));
    return avl_join(tree, left_mid, right, spec.generation, root);
}

/**
 * record a node identifier for compaction traversal when not yet marked.
 *
 * @param id node identifier to inspect
 * @param remap mark table indexed by raw node identifier
 * @param stack_buf traversal stack buffer
 * @param out_reachable non-null reachable node counter
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus mark_node_if_unseen(
    NodeId id,
    u32* remap,
    ByteBuffer* stack_buf,
    u32* out_reachable
) {
    if (node_id_is_null(id) || remap[id.raw] != 0) {
        return STATUS_OK;
    }
    remap[id.raw] = 1U;
    *out_reachable += 1U;
    return byte_buffer_append(
        stack_buf,
        slice_from_parts(reinterpret_cast(const u8*, &id.raw), static_cast(u64, sizeof(u32)))
    );
}

/**
 * mark every node reachable from roots and return the live count.
 *
 * @param tree non-null piece tree
 * @param roots array of live root identifiers
 * @param root_count number of entries in roots
 * @param remap zero-initialized mark table
 * @param out_reachable non-null output receiving total reachable nodes
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus mark_reachable_nodes(
    const PieceTree* tree,
    const NodeId* roots,
    u64 root_count,
    u32* remap,
    u32* out_reachable
) {
    ByteBuffer* stack_buf = nullptr;
    TRY(byte_buffer_create(tree->allocator, 0, &stack_buf));
    u32 reachable = 0;
    ExecStatus status = STATUS_OK;
    for (u64 root_idx = 0; root_idx < root_count; root_idx += 1U) {
        TRY_CLEANUP(mark_node_if_unseen(roots[root_idx], remap, stack_buf, &reachable));
        while (byte_buffer_length(stack_buf) > 0) {
            u64 next_len = byte_buffer_length(stack_buf) - static_cast(u64, sizeof(u32));
            u64 top_idx = next_len / static_cast(u64, sizeof(u32));
            u32 raw = reinterpret_cast(const u32*, byte_buffer_data(stack_buf))[top_idx];
            TRY_CLEANUP(byte_buffer_resize(stack_buf, next_len));
            const PieceNode* node = get_node_const(tree, (NodeId){ .raw = raw });
            TRY_CLEANUP(mark_node_if_unseen(node->left, remap, stack_buf, &reachable));
            TRY_CLEANUP(mark_node_if_unseen(node->right, remap, stack_buf, &reachable));
        }
    }
    *out_reachable = reachable;

cleanup:
    byte_buffer_destroy(stack_buf);
    return status;
}

/**
 * allocate a compact slab pool and clone all marked nodes with remapped child identifiers.
 *
 * @param tree non-null piece tree owning the source pool
 * @param old_limit capacity bound of the source slab pool
 * @param remap mark table updated with new slab indices
 * @param reachable total number of marked live nodes
 * @param out_pool non-null output receiving the compacted slab pool
 * @return execution status; STATUS_OK on success or allocation failure status
 */
static ExecStatus build_compacted_pool(
    const PieceTree* tree,
    u32 old_limit,
    u32* remap,
    u32 reachable,
    SlabPool** out_pool
) {
    u32 new_cap = max_u32(16U, reachable + 1U);
    SlabPool* new_pool = nullptr;
    TRY(slab_create(
        tree->allocator, static_cast(u32, sizeof(PieceNode)), static_cast(u32, alignof(PieceNode)),
        new_cap, &new_pool
    ));
    for (u32 index = 1U; index < old_limit; index += 1U) {
        if (remap[index] == 0) {
            continue;
        }
        u32 new_index = 0;
        ExecStatus status = slab_alloc(new_pool, &new_index);
        if (status != STATUS_OK) {
            slab_destroy(new_pool);
            return status;
        }
        remap[index] = new_index;
    }
    for (u32 index = 1U; index < old_limit; index += 1U) {
        if (remap[index] == 0) {
            continue;
        }
        const PieceNode* orig_node = get_node_const(tree, (NodeId){ .raw = index });
        PieceNode* dest_node = reinterpret_cast(PieceNode*, slab_get(new_pool, remap[index]));
        *dest_node = *orig_node;
        dest_node->left.raw = remap[orig_node->left.raw];
        dest_node->right.raw = remap[orig_node->right.raw];
    }
    *out_pool = new_pool;
    return STATUS_OK;
}

/**
 * compact the slab pool to keep only nodes reachable from the supplied root array.
 *
 * @param tree non-null piece tree
 * @param roots array of live root identifiers updated in place
 * @param root_count number of entries in roots
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_compact(PieceTree* tree, NodeId* roots, u64 root_count) {
    assert(tree != nullptr);
    assert(roots != nullptr || root_count == 0);
    u32 old_limit = slab_capacity(tree->nodes);
    ByteBuffer* mark_buf = nullptr;
    TRY(byte_buffer_create(tree->allocator, 0, &mark_buf));
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(
        byte_buffer_resize(mark_buf, static_cast(u64, old_limit) * static_cast(u64, sizeof(u32)))
    );
    u32* remap = reinterpret_cast(u32*, byte_buffer_mutable_data(mark_buf));
    u32 reachable = 0;
    TRY_CLEANUP(mark_reachable_nodes(tree, roots, root_count, remap, &reachable));
    SlabPool* new_pool = nullptr;
    TRY_CLEANUP(build_compacted_pool(tree, old_limit, remap, reachable, &new_pool));
    for (u64 root_idx = 0; root_idx < root_count; root_idx += 1U) {
        roots[root_idx].raw = remap[roots[root_idx].raw];
    }
    tree->last_compact_cap = slab_capacity(new_pool);
    slab_destroy(tree->nodes);
    tree->nodes = new_pool;

cleanup:
    byte_buffer_destroy(mark_buf);
    return status;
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
    release_open_subtree(tree, root, generation);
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
        const PieceNode* node = get_node_const(tree, frame.id);
        assert(node->piece_len > 0 && node->piece_len <= PIECE_MAX_BYTES);
        [[maybe_unused]] ByteSlice slice = node_slice(tree, node);
        assert(slice.len == node->piece_len);
        assert(node->piece_lines == count_lf(slice));

        u8 left_h = node_height(tree, node->left);
        u8 right_h = node_height(tree, node->right);
        [[maybe_unused]] u8 expected_h = narrow_u8(static_cast(u32, max_u8(left_h, right_h)) + 1U);
        assert(node->height == expected_h);
        assert(left_h <= right_h + 1U && right_h <= left_h + 1U);

        u64 left_b = node_bytes(tree, node->left);
        u64 right_b = node_bytes(tree, node->right);
        [[maybe_unused]] u64 left_l = node_lines(tree, node->left);
        [[maybe_unused]] u64 right_l = node_lines(tree, node->right);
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

/**
 * position a streaming piece cursor at a byte offset clamped to document bounds.
 *
 * @param cursor non-null cursor to initialize
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset requested byte offset
 */
void piece_cursor_seek(PieceCursor* cursor, const PieceTree* tree, NodeId root, u64 offset) {
    assert(cursor != nullptr);
    assert(tree != nullptr);
    u64 total = piece_tree_total_bytes(tree, root);
    u64 clamped = min_u64(offset, total);
    *cursor = (PieceCursor){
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
        cursor_push_rightmost(cursor, root);
        const PieceNode* last_node = get_node_const(tree, cursor->stack[cursor->depth - 1U]);
        cursor->piece_start = total - static_cast(u64, last_node->piece_len);
        return;
    }
    cursor_seek_at_byte(cursor, clamped);
}

/**
 * yield the next contiguous piece chunk at or after the cursor offset.
 *
 * @param cursor non-null positioned cursor
 * @param out_chunk non-null output receiving the next byte slice
 * @return true when a chunk was yielded, false at EOF
 */
bool piece_cursor_next_chunk(PieceCursor* cursor, ByteSlice* out_chunk) {
    assert(cursor != nullptr);
    assert(out_chunk != nullptr);
    if (cursor->pos >= cursor->total_bytes || node_id_is_null(cursor->root)) {
        return false;
    }
    if (cursor->depth == 0) {
        cursor_seek_at_byte(cursor, cursor->pos);
    }
    const PieceNode* node = get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
    if (cursor->pos >= cursor->piece_start + static_cast(u64, node->piece_len)) {
        cursor_advance_next(cursor);
        if (cursor->depth == 0) {
            return false;
        }
        node = get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
    }
    u32 rel = narrow_u32(cursor->pos - cursor->piece_start);
    *out_chunk = slice_sub(
        node_slice(cursor->tree, node), static_cast(u64, rel), static_cast(u64, node->piece_len)
    );
    cursor->pos = cursor->piece_start + static_cast(u64, node->piece_len);
    cursor_advance_next(cursor);
    return true;
}

/**
 * yield the previous contiguous piece chunk strictly before the cursor offset.
 *
 * @param cursor non-null positioned cursor
 * @param out_chunk non-null output receiving the previous byte slice
 * @return true when a chunk was yielded, false at offset zero
 */
bool piece_cursor_prev_chunk(PieceCursor* cursor, ByteSlice* out_chunk) {
    assert(cursor != nullptr);
    assert(out_chunk != nullptr);
    if (cursor->pos == 0 || cursor->total_bytes == 0) {
        return false;
    }
    if (node_id_is_null(cursor->root)) {
        return false;
    }
    if (cursor->depth == 0) {
        if (cursor->pos == cursor->total_bytes) {
            cursor_push_rightmost(cursor, cursor->root);
            const PieceNode* last_node =
                get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
            cursor->piece_start = cursor->total_bytes - static_cast(u64, last_node->piece_len);
        } else {
            cursor_seek_at_byte(cursor, cursor->pos - 1ULL);
        }
    } else if (cursor->pos == cursor->piece_start) {
        cursor_advance_prev(cursor);
        if (cursor->depth == 0) {
            return false;
        }
    }
    const PieceNode* node = get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
    assert(cursor->pos > cursor->piece_start);
    u32 rel_end = narrow_u32(cursor->pos - cursor->piece_start);
    *out_chunk = slice_sub(node_slice(cursor->tree, node), 0, static_cast(u64, rel_end));
    cursor->pos = cursor->piece_start;
    return true;
}
