/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#include "piece_tree_batch.h"

#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "store_internal.h"

#include <assert.h>

/**
 * cost rule: rebuild a batch of at least two edits when the tree holds at most this many pieces
 * per edit. measured in a release build with 100,000 and 1,000 edits in an open generation at 3 to
 * 65 pieces per edit: per-edit replacement cost about 2.5 us an edit at every density and a
 * rebuild 0.03 to 0.05 us a piece, so the two cross at roughly 65 to 80 pieces per edit. the limit
 * is under half of that: a rebuild also copies every node older than the open generation, which
 * grows undo memory with density.
 */
static constexpr u64 REBUILD_DENSITY = 32;
static constexpr u64 REBUILD_MIN = 2;

/**
 * longest run a rebuild makes by recopying short add pieces. a piece is recopied only into a run
 * at least twice its length, as in a binary counter, so each typed byte is rewritten at most ten
 * times and a cursor keeps about ten pieces plus one for each full run.
 */
static constexpr u32 RUN_CAP = 1024;

typedef struct {
    u64 src_offset;
    u32 length;
    u32 lines;
    u8 source_kind;
} Piece;

typedef struct {
    const PieceTree* tree;
    const NodeId* sources;
    Piece* pieces;
    u64 piece_count;
    u64 source;
    u64 used;
    u64 position;
    u64 total;
} Merge;

/**
 * append the in-order node identifiers of a tree, stopping early once they exceed a limit.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param limit largest node count worth collecting
 * @param out_ids destination for the identifiers
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] static ExecStatus collect_nodes(
    const PieceTree* tree,
    NodeId root,
    u64 limit,
    ByteBuffer* out_ids
) {
    NodeId stack[AVL_MAX_DEPTH] = { 0 };
    u32 depth = 0;
    u64 count = 0;
    NodeId scan = root;
    while (depth > 0 || !node_id_is_null(scan)) {
        while (!node_id_is_null(scan)) {
            assert(depth < AVL_MAX_DEPTH);
            stack[depth] = scan;
            depth += 1U;
            scan = piece_tree_node_const(tree, scan)->left;
        }
        depth -= 1U;
        NodeId id = stack[depth];
        count += 1U;
        if (count > limit) {
            return STATUS_OK;
        }
        TRY(byte_buffer_append(
            out_ids,
            slice_from_parts(reinterpret_cast(const u8*, &id), static_cast(u64, sizeof(id)))
        ));
        scan = piece_tree_node_const(tree, id)->right;
    }
    return STATUS_OK;
}

/**
 * add a piece to the output, joining it to the previous one when their source bytes are
 * contiguous in the same store.
 *
 * @param merge merge state with room for one more piece
 * @param piece non-empty piece to add
 */
static void push_piece(Merge* merge, Piece piece) {
    if (merge->piece_count > 0) {
        Piece* last = &merge->pieces[merge->piece_count - 1U];
        bool contiguous = last->source_kind == piece.source_kind
                          && last->src_offset + last->length == piece.src_offset;
        if (contiguous && last->length + piece.length <= PIECE_MAX_BYTES) {
            last->length += piece.length;
            last->lines += piece.lines;
            return;
        }
    }
    merge->pieces[merge->piece_count] = piece;
    merge->piece_count += 1U;
}

/**
 * report whether the last output piece should be recopied into the run being appended.
 *
 * @param merge merge state holding the output so far
 * @param run_length bytes of the run gathered so far
 * @return true for an add piece no longer than the run that still fits under the cap with it
 */
[[nodiscard]] static bool absorbs_last(const Merge* merge, u32 run_length) {
    if (merge->piece_count == 0 || run_length > RUN_CAP) {
        return false;
    }
    Piece last = merge->pieces[merge->piece_count - 1U];
    return last.source_kind == PIECE_SRC_ADD && last.length <= run_length
           && last.length <= RUN_CAP - run_length;
}

/**
 * report whether text appended now would extend the last output piece in place.
 *
 * @param tree non-null piece tree owning the add store
 * @param merge merge state holding the output so far
 * @param length number of bytes about to be appended
 * @return true when the last piece ends at the tail of the add store and its page has room
 */
[[nodiscard]] static bool extends_tail(const PieceTree* tree, const Merge* merge, u64 length) {
    if (merge->piece_count == 0) {
        return false;
    }
    Piece last = merge->pieces[merge->piece_count - 1U];
    return last.source_kind == PIECE_SRC_ADD
           && add_store_can_coalesce(tree->add, last.src_offset + last.length, length);
}

/**
 * append inserted text, first folding in the preceding add pieces that the run has outgrown.
 *
 * the recopied bytes are appended anew, so bytes that older roots reference are never changed.
 *
 * @param tree non-null piece tree owning the add store
 * @param merge merge state with room for one more piece
 * @param text non-empty bytes of at most one piece
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] static ExecStatus push_text(PieceTree* tree, Merge* merge, ByteSlice text) {
    Piece piece = {
        .length = narrow_u32(text.len),
        .lines = piece_tree_count_lf(text),
        .source_kind = PIECE_SRC_ADD,
    };
    u8 run[RUN_CAP];
    ByteSlice bytes = text;
    if (!extends_tail(tree, merge, text.len)) {
        while (absorbs_last(merge, piece.length)) {
            merge->piece_count -= 1U;
            Piece last = merge->pieces[merge->piece_count];
            if (piece.length == text.len) {
                core_memcpy(run + RUN_CAP - text.len, text.ptr, text.len);
            }
            piece.length += last.length;
            piece.lines += last.lines;
            ByteSlice prior = add_store_slice(tree->add, last.src_offset, last.length);
            core_memcpy(run + RUN_CAP - piece.length, prior.ptr, prior.len);
            bytes = slice_from_parts(run + RUN_CAP - piece.length, piece.length);
        }
    }
    TRY(add_store_append(tree->add, bytes, &piece.src_offset));
    push_piece(merge, piece);
    return STATUS_OK;
}

/**
 * consume source bytes up to a pre-batch offset, either keeping or dropping them.
 *
 * @param merge merge state positioned at or before target
 * @param target pre-batch offset to stop at, at most the document length
 * @param keep true to copy the consumed bytes into the output
 */
static void advance_to(Merge* merge, u64 target, bool keep) {
    while (merge->position < target) {
        const PieceNode* node = piece_tree_node_const(merge->tree, merge->sources[merge->source]);
        u64 left = node->piece_len - merge->used;
        u64 take = min_u64(left, target - merge->position);
        if (keep) {
            PieceSpan span = { .offset = merge->used, .length = take };
            ByteSlice whole = piece_tree_node_slice(merge->tree, node);
            push_piece(
                merge, (Piece){
                           .src_offset = node->src_offset + merge->used,
                           .length = narrow_u32(take),
                           .lines = piece_tree_span_lines(whole, node->piece_lines, span),
                           .source_kind = node->source_kind,
                       }
            );
        }
        merge->position += take;
        merge->used += take;
        if (take == left) {
            merge->source += 1U;
            merge->used = 0;
        }
    }
}

/**
 * report whether the current position needs no codepoint snapping.
 *
 * a byte that cannot continue a codepoint never snaps, whatever earlier edits put before it.
 *
 * @param merge merge state positioned at the boundary
 * @return true at the end of the text or before a non-continuation byte
 */
[[nodiscard]] static bool at_clean_boundary(const Merge* merge) {
    if (merge->position >= merge->total) {
        return true;
    }
    const PieceNode* node = piece_tree_node_const(merge->tree, merge->sources[merge->source]);
    ByteSlice whole = piece_tree_node_slice(merge->tree, node);
    return (whole.ptr[merge->used] & 0xC0U) != 0x80U;
}

/**
 * merge one edit into the output, appending its text to the add store.
 *
 * @param tree non-null piece tree owning the add store
 * @param merge merge state positioned at or before the edit
 * @param edit replacement in pre-batch coordinates
 * @param out_fits output set false when the edit needs the per-edit path
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] static ExecStatus merge_edit(
    PieceTree* tree,
    Merge* merge,
    BufferReplaceSpec edit,
    bool* out_fits
) {
    bool in_range = edit.offset >= merge->position && edit.offset <= merge->total
                    && edit.delete_length <= merge->total - edit.offset;
    if (!in_range) {
        *out_fits = false;
        return STATUS_OK;
    }
    advance_to(merge, edit.offset, true);
    bool clean = at_clean_boundary(merge);
    advance_to(merge, edit.offset + edit.delete_length, false);
    if (!clean || !at_clean_boundary(merge)) {
        *out_fits = false;
        return STATUS_OK;
    }
    if (edit.text.len == 0) {
        return STATUS_OK;
    }
    return push_text(tree, merge, edit.text);
}

/**
 * produce the piece list that results from applying every edit to the flattened tree.
 *
 * each edit adds at most one split fragment and one text piece, which sizes the output.
 *
 * @param tree non-null piece tree
 * @param batch edits to merge
 * @param merge merge state with sources and total filled in
 * @param out_fits output set false when any edit needs the per-edit path
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] static ExecStatus merge_edits(
    PieceTree* tree,
    PieceBatch batch,
    Merge* merge,
    bool* out_fits
) {
    *out_fits = true;
    for (u64 index = 0; index < batch.count && *out_fits; index += 1U) {
        TRY(merge_edit(tree, merge, batch.edits[index], out_fits));
    }
    if (*out_fits) {
        advance_to(merge, merge->total, true);
    }
    return STATUS_OK;
}

/**
 * gather one node slot per output piece, reusing the nodes the open generation already owns.
 *
 * no existing node is changed, so a failure leaves the tree intact.
 *
 * @param tree non-null piece tree
 * @param ids all current node identifiers, replaced by the slots to fill
 * @param needed number of output pieces
 * @param generation open write generation
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] static ExecStatus reserve_nodes(
    PieceTree* tree,
    ByteBuffer* ids,
    u64 needed,
    u32 generation
) {
    u64 current = byte_buffer_length(ids) / static_cast(u64, sizeof(NodeId));
    u64 room = max_u64(current, needed);
    TRY(byte_buffer_resize(ids, room * static_cast(u64, sizeof(NodeId))));
    NodeId* slots = reinterpret_cast(NodeId*, byte_buffer_mutable_data(ids));
    u64 owned = 0;
    for (u64 index = 0; index < current; index += 1U) {
        if (piece_tree_node_const(tree, slots[index])->gen_stamp == generation) {
            slots[owned] = slots[index];
            owned += 1U;
        }
    }
    for (u64 index = owned; index < needed; index += 1U) {
        ExecStatus status = slab_alloc(tree->nodes, &slots[index].raw);
        if (status != STATUS_OK) {
            for (u64 taken = owned; taken < index; taken += 1U) {
                slab_free(tree->nodes, slots[taken].raw);
            }
            return status;
        }
    }
    for (u64 index = needed; index < owned; index += 1U) {
        slab_free(tree->nodes, slots[index].raw);
    }
    return STATUS_OK;
}

/**
 * write the output pieces into their reserved nodes and link them into a balanced tree.
 *
 * @param tree non-null piece tree
 * @param merge completed merge output
 * @param ids reserved node identifiers, one per output piece
 * @param generation open write generation
 * @return root of the new tree, or NODE_NULL when the text is empty
 */
[[nodiscard]] static NodeId build_pieces(
    PieceTree* tree,
    const Merge* merge,
    const NodeId* ids,
    u32 generation
) {
    for (u64 index = 0; index < merge->piece_count; index += 1U) {
        Piece piece = merge->pieces[index];
        *piece_tree_get_node(tree, ids[index]) = (PieceNode){
            .src_offset = piece.src_offset,
            .piece_len = piece.length,
            .piece_lines = piece.lines,
            .gen_stamp = generation,
            .source_kind = piece.source_kind,
        };
    }
    return piece_tree_build_balanced(tree, ids, merge->piece_count);
}

/**
 * flatten, merge, and rebuild using caller-owned scratch buffers.
 *
 * @param tree non-null piece tree
 * @param root non-null pointer to the active root identifier
 * @param batch edits to apply
 * @param scratch two empty buffers for node identifiers and pieces
 * @param out_applied output set true when the root was replaced
 * @return execution status; STATUS_OK on success or decline, or an allocation failure status
 */
[[nodiscard]] static ExecStatus rebuild_with(
    PieceTree* tree,
    NodeId* root,
    PieceBatch batch,
    ByteBuffer* scratch[2],
    bool* out_applied
) {
    u64 limit = batch.count * REBUILD_DENSITY;
    TRY(collect_nodes(tree, *root, limit, scratch[0]));
    u64 sources = byte_buffer_length(scratch[0]) / static_cast(u64, sizeof(NodeId));
    u64 total = piece_tree_total_bytes(tree, *root);
    Merge merge = {
        .tree = tree,
        .sources = reinterpret_cast(const NodeId*, byte_buffer_data(scratch[0])),
        .total = total,
    };
    u64 covered = 0;
    for (u64 index = 0; index < sources; index += 1U) {
        covered += piece_tree_node_const(tree, merge.sources[index])->piece_len;
    }
    if (covered != total) {
        return STATUS_OK;
    }
    u64 capacity = sources + (2U * batch.count);
    TRY(byte_buffer_resize(scratch[1], capacity * static_cast(u64, sizeof(Piece))));
    merge.pieces = reinterpret_cast(Piece*, byte_buffer_mutable_data(scratch[1]));
    bool fits = false;
    TRY(merge_edits(tree, batch, &merge, &fits));
    if (!fits) {
        return STATUS_OK;
    }
    TRY(reserve_nodes(tree, scratch[0], merge.piece_count, batch.generation));
    const NodeId* ids = reinterpret_cast(const NodeId*, byte_buffer_data(scratch[0]));
    *root = build_pieces(tree, &merge, ids, batch.generation);
    *out_applied = true;
    return STATUS_OK;
}

/**
 * report whether every inserted text fits in one piece, checked before any byte is appended.
 *
 * @param batch edits to inspect
 * @return true when no text exceeds the piece limit
 */
[[nodiscard]] static bool texts_fit(PieceBatch batch) {
    for (u64 index = 0; index < batch.count; index += 1U) {
        if (batch.edits[index].text.len > PIECE_MAX_BYTES) {
            return false;
        }
    }
    return true;
}

/**
 * apply a whole batch by flattening the tree, merging the edits, and building one balanced tree.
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
) {
    assert(tree != nullptr && root != nullptr && out_applied != nullptr);
    *out_applied = false;
    if (batch.count < REBUILD_MIN || !texts_fit(batch)) {
        return STATUS_OK;
    }
    ByteBuffer* scratch[2] = { nullptr, nullptr };
    ExecStatus status = byte_buffer_create(tree->allocator, 0, &scratch[0]);
    if (status == STATUS_OK) {
        status = byte_buffer_create(tree->allocator, 0, &scratch[1]);
    }
    if (status == STATUS_OK) {
        status = rebuild_with(tree, root, batch, scratch, out_applied);
    }
    byte_buffer_destroy(scratch[1]);
    byte_buffer_destroy(scratch[0]);
    return status;
}
