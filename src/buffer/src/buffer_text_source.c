/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
/** the buffer definition is needed for direct access to the piece tree. */
/* NOLINTNEXTLINE(misc-include-cleaner) */
#include "buffer_internal.h"

#include "buffer/text_source.h"
#include "core/slab.h"
#include "core/slice.h"
#include "piece_tree_internal.h"
#include "store_internal.h"

#include <assert.h>

/**
 * report the current byte length of the buffer active root.
 *
 * @param context non-null pointer to the backing buffer.
 * @return total number of bytes in the buffer.
 */
static u64 buffer_source_total_bytes(const void* context) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_total_bytes(buffer);
}

/**
 * return the total line count of a buffer-backed text source.
 *
 * @param context pointer to the backing Buffer
 * @return line count in the buffer active root
 */
static u64 buffer_source_line_count(const void* context) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_line_count(buffer);
}

/**
 * resolve the starting byte offset of a zero-based line in a buffer.
 *
 * @param context pointer to the backing Buffer
 * @param line zero-based line index
 * @return status and starting byte offset of the requested line
 */
static ByteOffsetResult buffer_source_line_start(const void* context, LineIndex line) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_line_offset(buffer, line);
}

/**
 * resolve the byte range of a zero-based line in a buffer excluding any trailing LF.
 *
 * @param context pointer to the backing Buffer
 * @param line zero-based line index
 * @return status and half-open byte range for the requested line
 */
static LineRangeResult buffer_source_line_range(const void* context, LineIndex line) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_line_span(buffer, line);
}

/**
 * map a byte offset in a buffer to its zero-based line and line start offset.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to map
 * @return status, containing line index, and starting byte offset of that line
 */
static LineLookupResult buffer_source_line_of(const void* context, ByteOffset offset) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_lookup_line(buffer, offset);
}

/**
 * copy a byte range from a buffer-backed text source into a caller buffer.
 *
 * @param context pointer to the backing Buffer
 * @param offset starting byte offset to copy from
 * @param length number of bytes to copy
 * @param dest destination buffer, nullable only when length is zero
 * @return execution status from buffer_read
 */
static ExecStatus buffer_source_read_bytes(
    const void* context,
    ByteOffset offset,
    u64 length,
    u8* dest
) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return buffer_read(buffer, offset.raw, length, dest);
}

/**
 * return the contiguous piece slice containing offset in a buffer.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to locate
 * @param out_start optional output receiving the starting byte offset of the piece
 * @return full piece slice containing offset, or empty at or past EOF
 */
static ByteSlice buffer_source_chunk_at(
    const void* context,
    ByteOffset offset,
    ByteOffset* out_start
) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    u64 total = buffer_total_bytes(buffer);
    if (offset.raw >= total || node_id_is_null(buffer->active_root)) {
        if (out_start != nullptr) {
            *out_start = byte_offset(total);
        }
        return slice_empty();
    }
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, &buffer->pieces, buffer->active_root, offset.raw);
    assert(cursor.depth > 0);
    const PieceNode* node = reinterpret_cast(
        const PieceNode*, slab_get_const(buffer->pieces.nodes, cursor.stack[cursor.depth - 1].raw)
    );
    if (out_start != nullptr) {
        *out_start = byte_offset(cursor.piece_start);
    }
    if (node->source_kind == PIECE_SRC_ORIG) {
        return orig_store_slice(&buffer->orig, node->src_offset, node->piece_len);
    }
    assert(node->source_kind == PIECE_SRC_ADD);
    return add_store_slice(&buffer->add, node->src_offset, node->piece_len);
}

/**
 * return the contiguous piece slice strictly before offset ending at offset.
 *
 * @param context pointer to the backing Buffer
 * @param offset exclusive ending byte offset
 * @param out_start optional output receiving the starting byte offset of the returned slice
 * @return contiguous slice ending at clamped offset, or empty when offset is zero
 */
static ByteSlice buffer_source_chunk_before(
    const void* context,
    ByteOffset offset,
    ByteOffset* out_start
) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, &buffer->pieces, buffer->active_root, offset.raw);
    ByteSlice chunk = slice_empty();
    if (!piece_cursor_prev_chunk(&cursor, &chunk)) {
        if (out_start != nullptr) {
            *out_start = byte_offset(0);
        }
        return slice_empty();
    }
    if (out_start != nullptr) {
        *out_start = byte_offset(cursor.pos);
    }
    return chunk;
}

/**
 * snap a buffer byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
static ByteOffset buffer_source_snap_floor(const void* context, ByteOffset offset) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return byte_offset(piece_tree_snap_floor(&buffer->pieces, buffer->active_root, offset.raw));
}

/**
 * snap a buffer byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param context pointer to the backing Buffer
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
static ByteOffset buffer_source_snap_ceil(const void* context, ByteOffset offset) {
    const Buffer* buffer = reinterpret_cast(const Buffer*, context);
    assert(buffer != nullptr);
    return byte_offset(piece_tree_snap_ceil(&buffer->pieces, buffer->active_root, offset.raw));
}

static const TextSourceVtable BUFFER_TEXT_VTABLE = {
    .total_bytes = buffer_source_total_bytes,
    .line_count = buffer_source_line_count,
    .line_start = buffer_source_line_start,
    .line_range = buffer_source_line_range,
    .byte_to_line = buffer_source_line_of,
    .read_bytes = buffer_source_read_bytes,
    .chunk_at = buffer_source_chunk_at,
    .chunk_before = buffer_source_chunk_before,
    .snap_floor = buffer_source_snap_floor,
    .snap_ceil = buffer_source_snap_ceil,
};

/**
 * construct a text source reflecting the current active root of a buffer.
 *
 * queries observe the buffer active root dynamically without storing a snapshot pointer.
 * the buffer must outlive the returned source.
 *
 * @param buffer non-null pointer to the backing buffer
 * @return text source bound to the buffer
 */
[[nodiscard]] TextSource buffer_text_source(const Buffer* buffer) {
    assert(buffer != nullptr);
    return (TextSource){
        .vtable = &BUFFER_TEXT_VTABLE,
        .context = buffer,
    };
}
