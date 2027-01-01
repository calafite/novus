/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-31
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

static constexpr u64 LF_SEARCH_TAIL = 4096;
static constexpr u32 EDIT_NODES_PER_LEVEL = 26;
static constexpr u32 EDIT_NODES_CUT = 2;

typedef struct {
    NodeId root;
    u32 generation;
    PieceSpan span;
} SplitDeleteSpec;

typedef struct {
    NodeId inline_ids[16];
    u64 inline_count;
    ByteBuffer* heap_ids;
    bool use_heap;
} PieceIdList;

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
        was_right[index] =
            node_id_eq(piece_tree_node_const(tree, path[index])->right, path[index + 1U]);
        u32 prev_gen = piece_tree_node_const(tree, path[index])->gen_stamp;
        ExecStatus status =
            piece_tree_ensure_mutable(tree, path[index], generation, &mut_path[index]);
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
    PieceNode* target_ptr = piece_tree_get_node(tree, target);
    assert(appended_offset == target_ptr->src_offset + target_ptr->piece_len);
    target_ptr->piece_len += narrow_u32(text.len);
    target_ptr->piece_lines += piece_tree_count_lf(text);
    piece_tree_refresh_node(tree, target);
    NodeId child = target;
    u32 index = depth - 1U;
    while (index > 0) {
        index -= 1U;
        NodeId mut_parent = mut_path[index];
        if (was_right[index]) {
            piece_tree_get_node(tree, mut_parent)->right = child;
        } else {
            piece_tree_get_node(tree, mut_parent)->left = child;
        }
        piece_tree_refresh_node(tree, mut_parent);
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
        const PieceNode* node = piece_tree_node_const(tree, scan);
        u64 left_b = piece_tree_node_bytes(tree, node->left);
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
            .piece_lines = piece_tree_count_lf(chunk),
            .generation = generation,
        };
        NodeId id = NODE_NULL;
        TRY_CLEANUP(piece_tree_alloc_node(tree, spec, &id));
        status = piece_id_list_push(&list, tree->allocator, id);
        if (status != STATUS_OK) {
            slab_free(tree->nodes, id.raw);
            goto cleanup;
        }
        offset += static_cast(u64, chunk_len);
    }
    u64 count = 0;
    const NodeId* ids = piece_id_list_data(&list, &count);
    *out_mid = piece_tree_build_balanced(tree, ids, count);
    byte_buffer_destroy(list.heap_ids);
    return STATUS_OK;

cleanup:
    u64 count_cleanup = 0;
    free_node_ids(tree, piece_id_list_data(&list, &count_cleanup), count_cleanup);
    byte_buffer_destroy(list.heap_ids);
    return status;
}

/**
 * initialize a piece tree bound to original and add stores.
 *
 * @param tree piece tree to initialize
 * @param allocator valid allocator owning slab and scratch allocations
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
    SlabSpec spec = {
        .elem_size = static_cast(u32, sizeof(PieceNode)),
        .elem_align = static_cast(u32, alignof(PieceNode)),
        .initial_cap = initial_cap,
    };
    ExecStatus status = slab_create(allocator, spec, &tree->nodes);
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
            .piece_lines = piece_tree_count_lf(piece_slice),
            .generation = 0,
        };
        NodeId id = NODE_NULL;
        TRY_CLEANUP(piece_tree_alloc_node(tree, spec, &id));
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
    *out_root = piece_tree_build_balanced(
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
 * build the inserted text and reserve every node the edit can allocate, before changing the tree.
 *
 * the open generation changes its own nodes in place, so an edit that failed halfway would leave a
 * broken tree. with the nodes reserved nothing after this call can fail.
 *
 * let h be one more than the taller of the two trees. a split copies at most h path nodes, and
 * descends at most h levels on either side to join the pieces again, copying three nodes a level,
 * plus one node for the piece it cuts: 7h + 1. a join copies three nodes a level to take out its
 * pivot and three a level to descend: 6h. an edit makes at most two of each.
 *
 * @param tree non-null piece tree
 * @param root current root identifier
 * @param generation active write generation
 * @param text text bytes to insert, possibly empty
 * @param out_mid non-null output receiving the subtree holding text
 * @return execution status; STATUS_OK on success, or an overflow or allocation failure status that
 * leaves the tree unchanged
 */
static ExecStatus prepare_edit(
    PieceTree* tree,
    NodeId root,
    u32 generation,
    ByteSlice text,
    NodeId* out_mid
) {
    NodeId mid = NODE_NULL;
    TRY(build_add_pieces_tree(tree, generation, text, &mid));
    u32 tallest = max_u32(piece_tree_node_height(tree, root), piece_tree_node_height(tree, mid));
    ExecStatus status =
        slab_reserve(tree->nodes, (EDIT_NODES_PER_LEVEL * (tallest + 1U)) + EDIT_NODES_CUT);
    if (status != STATUS_OK) {
        piece_tree_release_open(tree, mid, generation);
        return status;
    }
    *out_mid = mid;
    return STATUS_OK;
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
    TRY(prepare_edit(tree, *root, spec.generation, spec.text, &mid));
    SplitSpec split_spec = {
        .root = *root,
        .generation = spec.generation,
        .offset = spec.offset,
    };
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(piece_tree_avl_split(tree, split_spec, &left, &right));
    NodeId left_mid = NODE_NULL;
    TRY(piece_tree_avl_join(tree, left, mid, spec.generation, &left_mid));
    return piece_tree_avl_join(tree, left_mid, right, spec.generation, root);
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
    u64 actual_offset = piece_tree_snap_floor(tree, *root, spec.offset);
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
    u64 start = piece_tree_snap_floor(tree, root, clamped_start);
    u64 end = start;
    if (clamped_end != clamped_start) {
        end = piece_tree_snap_ceil(tree, root, clamped_end);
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
    TRY(piece_tree_avl_split(tree, first_split, &left, &mid_right));
    SplitSpec second_split = {
        .root = mid_right,
        .generation = spec.generation,
        .offset = spec.span.length,
    };
    NodeId deleted = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(piece_tree_avl_split(tree, second_split, &deleted, &right));
    piece_tree_release_open(tree, deleted, spec.generation);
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
    NodeId empty = NODE_NULL;
    TRY(prepare_edit(tree, *root, spec.generation, slice_empty(), &empty));
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(split_delete_span(tree, del_spec, &left, &right));
    return piece_tree_avl_join(tree, left, right, spec.generation, root);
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
    NodeId mid = NODE_NULL;
    TRY(prepare_edit(tree, *root, spec.generation, spec.text, &mid));
    NodeId left = NODE_NULL;
    NodeId right = NODE_NULL;
    TRY(split_delete_span(tree, del_spec, &left, &right));
    NodeId left_mid = NODE_NULL;
    TRY(piece_tree_avl_join(tree, left, mid, spec.generation, &left_mid));
    return piece_tree_avl_join(tree, left_mid, right, spec.generation, root);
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
            const PieceNode* node = piece_tree_node_const(tree, (NodeId){ .raw = raw });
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
 * the pool gets as much free room as it has nodes, so the cost of the next compaction is spread
 * over that many allocations.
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
    if (new_cap <= UINT32_MAX / 2U) {
        new_cap *= 2U;
    }
    SlabPool* new_pool = nullptr;
    SlabSpec spec = {
        .elem_size = static_cast(u32, sizeof(PieceNode)),
        .elem_align = static_cast(u32, alignof(PieceNode)),
        .initial_cap = new_cap,
    };
    TRY(slab_create(tree->allocator, spec, &new_pool));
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
        const PieceNode* orig_node = piece_tree_node_const(tree, (NodeId){ .raw = index });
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
