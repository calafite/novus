/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

typedef struct {
    u64 (*total_bytes)(const void* context);
    u64 (*line_count)(const void* context);
    ByteOffsetResult (*line_start)(const void* context, LineIndex line);
    LineRangeResult (*line_range)(const void* context, LineIndex line);
    LineLookupResult (*byte_to_line)(const void* context, ByteOffset offset);
    ExecStatus (*read_bytes)(const void* context, ByteOffset offset, u64 length, u8* dest);
    ByteSlice (*chunk_at)(const void* context, ByteOffset offset, ByteOffset* out_start);
    ByteSlice (*chunk_before)(const void* context, ByteOffset offset, ByteOffset* out_start);
    ByteOffset (*snap_codepoint_floor)(const void* context, ByteOffset offset);
    ByteOffset (*snap_codepoint_ceil)(const void* context, ByteOffset offset);
} TextSourceVtable;

typedef struct {
    const TextSourceVtable* vtable;
    const void* context;
} TextSource;

/**
 * return true when a text source has a non-null vtable.
 *
 * @param source text source handle to inspect
 * @return true when source is bound to a vtable
 */
[[nodiscard]] static inline bool text_source_is_valid(TextSource source) {
    return source.vtable != nullptr;
}

/**
 * return the total byte length of a text source.
 *
 * @param source valid text source handle
 * @return total number of bytes in source
 */
[[nodiscard]] static inline u64 text_source_total_bytes(TextSource source) {
    assert(source.vtable != nullptr);
    assert(source.vtable->total_bytes != nullptr);
    return source.vtable->total_bytes(source.context);
}

/**
 * return the total line count of a text source.
 *
 * @param source valid text source handle
 * @return number of lines, always at least one
 */
[[nodiscard]] static inline u64 text_source_line_count(TextSource source) {
    assert(source.vtable != nullptr);
    assert(source.vtable->line_count != nullptr);
    return source.vtable->line_count(source.context);
}

/**
 * resolve the starting byte offset of a zero-based line.
 *
 * @param source valid text source handle
 * @param line zero-based line index
 * @return status and starting byte offset for the requested line
 */
[[nodiscard]] static inline ByteOffsetResult text_source_line_start(
    TextSource source,
    LineIndex line
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->line_start != nullptr);
    return source.vtable->line_start(source.context, line);
}

/**
 * resolve the byte range of a zero-based line excluding any trailing LF.
 *
 * @param source valid text source handle
 * @param line zero-based line index
 * @return status and half-open byte range for the requested line
 */
[[nodiscard]] static inline LineRangeResult text_source_line_range(
    TextSource source,
    LineIndex line
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->line_range != nullptr);
    return source.vtable->line_range(source.context, line);
}

/**
 * map a byte offset to its containing zero-based line and line start offset.
 *
 * @param source valid text source handle
 * @param offset byte offset within the source
 * @return status, containing line index, and starting byte offset of that line
 */
[[nodiscard]] static inline LineLookupResult text_source_byte_to_line(
    TextSource source,
    ByteOffset offset
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->byte_to_line != nullptr);
    return source.vtable->byte_to_line(source.context, offset);
}

/**
 * copy a contiguous byte range from a text source into a caller buffer.
 *
 * @param source valid text source handle
 * @param offset starting byte offset to read from
 * @param length number of bytes to copy
 * @param dest destination buffer, nullable only when length is zero
 * @return execution status indicating success or bounds failure
 */
[[nodiscard]] static inline ExecStatus text_source_read_bytes(
    TextSource source,
    ByteOffset offset,
    u64 length,
    u8* dest
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->read_bytes != nullptr);
    return source.vtable->read_bytes(source.context, offset, length, dest);
}

/**
 * return the contiguous chunk containing offset.
 *
 * when non-empty, writes the chunk starting byte offset at or before offset to out_start.
 * returns an empty slice at or past EOF.
 *
 * @param source valid text source handle
 * @param offset byte offset to locate
 * @param out_start optional output receiving the starting byte offset of the chunk
 * @return contiguous slice containing offset, or empty at or past EOF
 */
[[nodiscard]] static inline ByteSlice text_source_chunk_at(
    TextSource source,
    ByteOffset offset,
    ByteOffset* out_start
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->chunk_at != nullptr);
    return source.vtable->chunk_at(source.context, offset, out_start);
}

/**
 * return the contiguous chunk strictly before offset ending at offset.
 *
 * when non-empty, writes the chunk starting byte offset strictly before offset to out_start.
 * returns an empty slice when offset is zero or source is empty.
 *
 * @param source valid text source handle
 * @param offset exclusive ending byte offset
 * @param out_start optional output receiving the starting byte offset of the chunk
 * @return contiguous slice ending at offset, or empty when offset is zero
 */
[[nodiscard]] static inline ByteSlice text_source_chunk_before(
    TextSource source,
    ByteOffset offset,
    ByteOffset* out_start
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->chunk_before != nullptr);
    return source.vtable->chunk_before(source.context, offset, out_start);
}

/**
 * snap a byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param source valid text source handle
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset, clamped to total bytes
 */
[[nodiscard]] static inline ByteOffset text_source_snap_floor(
    TextSource source,
    ByteOffset offset
) {
    assert(source.vtable != nullptr);
    assert(source.vtable->snap_codepoint_floor != nullptr);
    return source.vtable->snap_codepoint_floor(source.context, offset);
}

/**
 * snap a byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param source valid text source handle
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset, clamped to total bytes
 */
[[nodiscard]] static inline ByteOffset text_source_snap_ceil(TextSource source, ByteOffset offset) {
    assert(source.vtable != nullptr);
    assert(source.vtable->snap_codepoint_ceil != nullptr);
    return source.vtable->snap_codepoint_ceil(source.context, offset);
}

/**
 * construct a text source viewing an immutable byte slice.
 *
 * the slice descriptor and its backing bytes must outlive the returned source.
 *
 * @param slice non-null pointer to the backing byte slice
 * @return text source bound to the slice
 */
[[nodiscard]] TextSource text_source_from_slice(const ByteSlice* slice);
