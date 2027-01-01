/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-31
 */
#pragma once

#include "core/allocator.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct OrigStore OrigStore;
typedef struct AddStore AddStore;

constexpr u32 AVL_MAX_DEPTH = 64;

typedef enum : u8 {
    PIECE_SRC_ORIG = 0,
    PIECE_SRC_ADD = 1,
} PieceSourceKind;

typedef struct {
    u64 offset;
    u64 length;
} PieceSpan;

typedef struct {
    u64 src_offset;
    u64 subtree_bytes;
    u64 subtree_lines;
    NodeId left;
    NodeId right;
    u32 piece_len;
    u32 piece_lines;
    u32 gen_stamp;
    u8 height;
    u8 source_kind;
} PieceNode;

static_assert(sizeof(PieceNode) == 48);

typedef struct PieceTree {
    Allocator allocator;
    SlabPool* nodes;
    u32 last_compact_cap;
    OrigStore* orig;
    AddStore* add;
} PieceTree;

typedef struct {
    const PieceTree* tree;
    NodeId root;
    u64 total_bytes;
    u64 pos;
    u64 piece_start;
    NodeId stack[AVL_MAX_DEPTH];
    u8 depth;
} PieceCursor;

typedef struct {
    u32 generation;
    u64 offset;
    ByteSlice text;
} PieceInsertSpec;

typedef struct {
    u32 generation;
    u64 offset;
    u64 length;
} PieceDeleteSpec;

typedef struct {
    u32 generation;
    u64 offset;
    u64 delete_length;
    ByteSlice text;
} PieceReplaceSpec;

typedef struct {
    u8 source_kind;
    u64 src_offset;
    u32 piece_len;
    u32 piece_lines;
    u32 generation;
} NodeAllocSpec;

typedef struct {
    NodeId root;
    u32 generation;
    u64 offset;
} SplitSpec;

/**
 * return a mutable pointer to a piece node by identifier.
 *
 * @param tree non-null piece tree
 * @param id live node identifier
 * @return mutable pointer to the piece node
 */
PieceNode* piece_tree_get_node(PieceTree* tree, NodeId id);

/**
 * return a read-only pointer to a piece node by identifier.
 *
 * @param tree non-null piece tree
 * @param id live node identifier
 * @return const pointer to the piece node
 */
const PieceNode* piece_tree_node_const(const PieceTree* tree, NodeId id);

/**
 * return the height of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree height
 */
u8 piece_tree_node_height(const PieceTree* tree, NodeId id);

/**
 * return the byte count of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree byte length
 */
u64 piece_tree_node_bytes(const PieceTree* tree, NodeId id);

/**
 * return the line-feed count of a subtree, or zero for NODE_NULL.
 *
 * @param tree non-null piece tree
 * @param id subtree root identifier
 * @return subtree line-feed count
 */
u64 piece_tree_node_lines(const PieceTree* tree, NodeId id);

/**
 * return the backing byte slice spanned by a single piece node.
 *
 * @param tree non-null piece tree
 * @param node non-null piece node
 * @return immutable byte slice for node
 */
ByteSlice piece_tree_node_slice(const PieceTree* tree, const PieceNode* node);

/**
 * count LF bytes inside a byte slice.
 *
 * @param slice byte slice to scan
 * @return number of LF bytes found
 */
u32 piece_tree_count_lf(ByteSlice slice);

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
u32 piece_tree_span_lines(ByteSlice piece, u32 piece_lines, PieceSpan span);

/**
 * recompute height, subtree byte length, and subtree line count for a node.
 *
 * @param tree non-null piece tree
 * @param id live node identifier to refresh
 */
void piece_tree_refresh_node(PieceTree* tree, NodeId id);

/**
 * allocate and initialize a new leaf piece node in the slab pool.
 *
 * @param tree non-null piece tree
 * @param spec node metadata and generation stamp
 * @param out_id non-null output receiving the allocated node identifier
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_alloc_node(PieceTree* tree, NodeAllocSpec spec, NodeId* out_id);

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
);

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
);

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
);

/**
 * link an array of piece identifiers into a balanced AVL tree without recursion.
 *
 * @param tree non-null piece tree
 * @param ids contiguous array of allocated piece node identifiers
 * @param count number of identifiers in ids
 * @return root node identifier of the balanced tree, or NODE_NULL when empty
 */
NodeId piece_tree_build_balanced(PieceTree* tree, const NodeId* ids, u64 count);

/**
 * initialize a piece tree bound to allocator, original store, and add store.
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
);

/**
 * release slab storage owned by a piece tree and reset its fields.
 *
 * @param tree non-null piece tree to destroy
 */
void piece_tree_destroy(PieceTree* tree);

/**
 * build a balanced initial tree covering the full original store.
 *
 * @param tree non-null initialized piece tree
 * @param out_root non-null output receiving the created root node identifier
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_build_orig(PieceTree* tree, NodeId* out_root);

/**
 * return the total byte length spanned by a tree root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier, or NODE_NULL for empty text
 * @return total byte length
 */
u64 piece_tree_total_bytes(const PieceTree* tree, NodeId root);

/**
 * return the total line count spanned by a tree root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier, or NODE_NULL for empty text
 * @return line count, always at least one
 */
u64 piece_tree_line_count(const PieceTree* tree, NodeId root);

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
);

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
);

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
[[nodiscard]] ExecStatus piece_tree_line_of(
    const PieceTree* tree,
    NodeId root,
    u64 byte_offset,
    u64* out_line_index,
    u64* out_line_start
);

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
);

/**
 * snap a byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
u64 piece_tree_snap_floor(const PieceTree* tree, NodeId root, u64 offset);

/**
 * snap a byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
u64 piece_tree_snap_ceil(const PieceTree* tree, NodeId root, u64 offset);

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
);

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
);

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
);

/**
 * compact the slab pool to keep only nodes reachable from the supplied root array.
 *
 * @param tree non-null piece tree
 * @param roots array of live root identifiers updated in place
 * @param root_count number of entries in roots
 * @return execution status; STATUS_OK on success or allocation failure status
 */
[[nodiscard]] ExecStatus piece_tree_compact(PieceTree* tree, NodeId* roots, u64 root_count);

/**
 * free all nodes stamped with generation that are reachable from root.
 *
 * @param tree non-null piece tree
 * @param root root node identifier of the discarded open edit
 * @param generation generation stamp owned by the discarded open edit
 */
void piece_tree_release_open(PieceTree* tree, NodeId root, u32 generation);

/**
 * assert structural, balance, line count, and backing slice invariants on a tree.
 *
 * @param tree non-null piece tree
 * @param root root node identifier to verify
 */
void piece_tree_verify_invariants(const PieceTree* tree, NodeId root);

/**
 * position a streaming piece cursor at a byte offset clamped to document bounds.
 *
 * @param cursor non-null cursor to initialize
 * @param tree non-null piece tree
 * @param root root node identifier
 * @param offset requested byte offset
 */
void piece_cursor_seek(PieceCursor* cursor, const PieceTree* tree, NodeId root, u64 offset);

/**
 * yield the next contiguous piece chunk at or after the cursor offset.
 *
 * @param cursor non-null positioned cursor
 * @param out_chunk non-null output receiving the next byte slice
 * @return true when a chunk was yielded, false at EOF
 */
bool piece_cursor_next_chunk(PieceCursor* cursor, ByteSlice* out_chunk);

/**
 * yield the previous contiguous piece chunk strictly before the cursor offset.
 *
 * @param cursor non-null positioned cursor
 * @param out_chunk non-null output receiving the previous byte slice
 * @return true when a chunk was yielded, false at offset zero
 */
bool piece_cursor_prev_chunk(PieceCursor* cursor, ByteSlice* out_chunk);
