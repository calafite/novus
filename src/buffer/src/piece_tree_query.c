/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "piece_tree_internal.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>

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
        node_id = piece_tree_get_node_const(cursor->tree, node_id)->left;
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
        node_id = piece_tree_get_node_const(cursor->tree, node_id)->right;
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
        const PieceNode* node = piece_tree_get_node_const(cursor->tree, node_id);
        u64 left_b = piece_tree_node_bytes(cursor->tree, node->left);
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
    const PieceNode* node = piece_tree_get_node_const(cursor->tree, top);
    cursor->piece_start += node->piece_len;
    if (!node_id_is_null(node->right)) {
        cursor_push_leftmost(cursor, node->right);
        return;
    }
    while (cursor->depth > 1U) {
        NodeId child = cursor->stack[cursor->depth - 1U];
        NodeId parent = cursor->stack[cursor->depth - 2U];
        cursor->depth = static_cast(u8, cursor->depth - 1U);
        if (node_id_eq(piece_tree_get_node_const(cursor->tree, parent)->left, child)) {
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
    const PieceNode* node = piece_tree_get_node_const(cursor->tree, top);
    if (!node_id_is_null(node->left)) {
        cursor_push_rightmost(cursor, node->left);
        const PieceNode* prev_node =
            piece_tree_get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
        assert(cursor->piece_start >= prev_node->piece_len);
        cursor->piece_start -= prev_node->piece_len;
        return;
    }
    while (cursor->depth > 1U) {
        NodeId child = cursor->stack[cursor->depth - 1U];
        NodeId parent = cursor->stack[cursor->depth - 2U];
        cursor->depth = static_cast(u8, cursor->depth - 1U);
        if (node_id_eq(piece_tree_get_node_const(cursor->tree, parent)->right, child)) {
            const PieceNode* prev_node = piece_tree_get_node_const(cursor->tree, parent);
            assert(cursor->piece_start >= prev_node->piece_len);
            cursor->piece_start -= prev_node->piece_len;
            return;
        }
    }
    cursor->depth = 0;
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
    return piece_tree_node_bytes(tree, root);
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
    return piece_tree_node_lines(tree, root) + 1ULL;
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
        const PieceNode* node = piece_tree_get_node_const(tree, scan);
        u64 left_l = piece_tree_node_lines(tree, node->left);
        u64 left_b = piece_tree_node_bytes(tree, node->left);
        if (rem_lf < left_l) {
            scan = node->left;
        } else if (rem_lf < left_l + static_cast(u64, node->piece_lines)) {
            byte_acc += left_b;
            rem_lf -= left_l;
            ByteSlice slice = piece_tree_node_slice(tree, node);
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
        const PieceNode* node = piece_tree_get_node_const(tree, scan);
        u64 left_b = piece_tree_node_bytes(tree, node->left);
        u64 left_l = piece_tree_node_lines(tree, node->left);
        u64 piece_end = left_b + static_cast(u64, node->piece_len);
        if (rem <= left_b) {
            scan = node->left;
        } else if (rem <= piece_end) {
            lines_before += left_l;
            piece_base += left_b;
            u64 last_lf_after = 0;
            u64 local_lfs = scan_prefix_lfs(
                slice_take(piece_tree_node_slice(tree, node), rem - left_b), &last_lf_after
            );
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
        const PieceNode* last_node =
            piece_tree_get_node_const(tree, cursor->stack[cursor->depth - 1U]);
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
    const PieceNode* node =
        piece_tree_get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
    if (cursor->pos >= cursor->piece_start + static_cast(u64, node->piece_len)) {
        cursor_advance_next(cursor);
        if (cursor->depth == 0) {
            return false;
        }
        node = piece_tree_get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
    }
    u32 rel = narrow_u32(cursor->pos - cursor->piece_start);
    *out_chunk = slice_sub(
        piece_tree_node_slice(cursor->tree, node), static_cast(u64, rel),
        static_cast(u64, node->piece_len)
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
                piece_tree_get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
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
    const PieceNode* node =
        piece_tree_get_node_const(cursor->tree, cursor->stack[cursor->depth - 1U]);
    assert(cursor->pos > cursor->piece_start);
    u32 rel_end = narrow_u32(cursor->pos - cursor->piece_start);
    *out_chunk = slice_sub(piece_tree_node_slice(cursor->tree, node), 0, static_cast(u64, rel_end));
    cursor->pos = cursor->piece_start;
    return true;
}
