/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-27
 */
#pragma once

/*
 * transitional legacy header until regex, grammar, term, and lsp switch to TextSource.
 */

#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct OrigStore OrigStore;
typedef struct AddStore AddStore;

constexpr uint32_t AVL_MAX_DEPTH = 64;

typedef enum : uint8_t {
    PIECE_SRC_ORIG = 0,
    PIECE_SRC_ADD = 1,
} PieceSourceKind;

typedef struct {
    uint64_t src_offset;
    uint64_t subtree_bytes;
    uint64_t subtree_lines;
    NodeId left;
    NodeId right;
    uint32_t piece_len;
    uint32_t piece_lines;
    uint32_t gen_stamp;
    uint8_t height;
    uint8_t source_kind;
} PieceNode;

static_assert(sizeof(PieceNode) == 48);

typedef struct PieceTree {
    SlabPool* nodes;
    uint32_t last_compact_cap;
    OrigStore* orig;
    AddStore* add;
} PieceTree;

typedef struct {
    const PieceTree* tree;
    NodeId root;
    uint64_t total_bytes;
    uint64_t pos;
    uint64_t piece_start;
    NodeId stack[AVL_MAX_DEPTH];
    uint8_t depth;
} PieceCursor;

[[nodiscard]] ExecStatus piece_tree_init(
    PieceTree* tree,
    OrigStore* orig,
    AddStore* add,
    uint32_t initial_cap
);
void piece_tree_destroy(PieceTree* tree);
[[nodiscard]] ExecStatus piece_tree_build_orig(PieceTree* tree, NodeId* out_root);

uint64_t piece_tree_total_bytes(const PieceTree* tree, NodeId root);
uint64_t piece_tree_line_count(const PieceTree* tree, NodeId root);
[[nodiscard]] ExecStatus piece_tree_line_start(
    const PieceTree* tree,
    NodeId root,
    uint64_t line_idx,
    uint64_t* out_byte_offset
);
[[nodiscard]] ExecStatus piece_tree_line_range(
    const PieceTree* tree,
    NodeId root,
    uint64_t line_idx,
    uint64_t* out_start,
    uint64_t* out_end_excl_lf
);
[[nodiscard]] ExecStatus piece_tree_byte_to_line(
    const PieceTree* tree,
    NodeId root,
    uint64_t byte_offset,
    uint64_t* out_line_idx,
    uint64_t* out_line_start
);
[[nodiscard]] ExecStatus piece_tree_read(
    const PieceTree* tree,
    NodeId root,
    uint64_t offset,
    uint64_t len,
    uint8_t* dst
);

uint64_t piece_tree_snap_codepoint_floor(const PieceTree* tree, NodeId root, uint64_t pos);
uint64_t piece_tree_snap_codepoint_ceil(const PieceTree* tree, NodeId root, uint64_t pos);

[[nodiscard]] ExecStatus piece_tree_insert(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    ByteSlice text,
    uint64_t* out_actual_pos
);
[[nodiscard]] ExecStatus piece_tree_delete(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    uint64_t len,
    uint64_t* out_actual_pos,
    uint64_t* out_actual_len
);
[[nodiscard]] ExecStatus piece_tree_replace(
    PieceTree* tree,
    NodeId* root,
    uint32_t gen,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins_text,
    uint64_t* out_actual_pos,
    uint64_t* out_actual_del_len
);

[[nodiscard]] ExecStatus piece_tree_compact(PieceTree* tree, NodeId* roots, uint64_t root_count);
void piece_tree_release_open(PieceTree* tree, NodeId root, uint32_t gen);
void piece_tree_verify_invariants(const PieceTree* tree, NodeId root);

void piece_cursor_seek(PieceCursor* cur, const PieceTree* tree, NodeId root, uint64_t pos);
bool piece_cursor_next_chunk(PieceCursor* cur, ByteSlice* out_chunk);
bool piece_cursor_prev_chunk(PieceCursor* cur, ByteSlice* out_chunk);
