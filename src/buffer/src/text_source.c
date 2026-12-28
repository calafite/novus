/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#include "buffer/text_source.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>

/**
 * return the total byte length of a slice-backed text source.
 *
 * @param context pointer to the backing ByteSlice
 * @return byte length of the slice
 */
static u64 slice_source_total_bytes(const void* context) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    return slice->len;
}

/**
 * return the total line count of a slice-backed text source.
 *
 * @param context pointer to the backing ByteSlice
 * @return count of LF delimiters plus one
 */
static u64 slice_source_line_count(const void* context) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    u64 lines = 1;
    u64 offset = 0;
    u64 found = 0;
    while (offset < slice->len) {
        if (!slice_find_byte(slice_sub(*slice, offset, slice->len), '\n', &found)) {
            break;
        }
        lines += 1;
        offset += found + 1;
    }
    return lines;
}

/**
 * resolve the starting byte offset of a zero-based line within a slice.
 *
 * @param context pointer to the backing ByteSlice
 * @param line zero-based line index
 * @return status and starting byte offset of the requested line
 */
static ByteOffsetResult slice_source_line_start(const void* context, LineIndex line) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    if (line.raw == 0) {
        return (ByteOffsetResult){ .status = STATUS_OK, .offset = byte_offset(0) };
    }
    u64 remaining = line.raw;
    u64 offset = 0;
    u64 found = 0;
    while (offset < slice->len) {
        if (!slice_find_byte(slice_sub(*slice, offset, slice->len), '\n', &found)) {
            break;
        }
        offset += found + 1;
        remaining -= 1;
        if (remaining == 0) {
            return (ByteOffsetResult){ .status = STATUS_OK, .offset = byte_offset(offset) };
        }
    }
    return (ByteOffsetResult){ .status = STATUS_ERR_INVALID, .offset = byte_offset(0) };
}

/**
 * resolve the byte range of a zero-based line excluding any trailing LF.
 *
 * @param context pointer to the backing ByteSlice
 * @param line zero-based line index
 * @return status and half-open byte range for the requested line
 */
static LineRangeResult slice_source_line_range(const void* context, LineIndex line) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    ByteOffsetResult start = slice_source_line_start(context, line);
    if (start.status != STATUS_OK) {
        return (LineRangeResult){
            .status = start.status,
            .start = byte_offset(0),
            .end = byte_offset(0),
        };
    }
    u64 found = 0;
    ByteSlice tail = slice_sub(*slice, start.offset.raw, slice->len);
    u64 end = slice->len;
    if (slice_find_byte(tail, '\n', &found)) {
        end = start.offset.raw + found;
    }
    return (LineRangeResult){
        .status = STATUS_OK,
        .start = start.offset,
        .end = byte_offset(end),
    };
}

/**
 * map a byte offset within a slice to its zero-based line and line start offset.
 *
 * @param context pointer to the backing ByteSlice
 * @param offset byte offset to map
 * @return status, containing line index, and starting byte offset of that line
 */
static LineLookupResult slice_source_byte_to_line(const void* context, ByteOffset offset) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    if (offset.raw > slice->len) {
        return (LineLookupResult){
            .status = STATUS_ERR_INVALID,
            .line = line_index(0),
            .line_start = byte_offset(0),
        };
    }
    ByteSlice prefix = slice_take(*slice, offset.raw);
    u64 lines = 0;
    u64 line_start = 0;
    u64 scan = 0;
    u64 found = 0;
    while (scan < prefix.len) {
        if (!slice_find_byte(slice_sub(prefix, scan, prefix.len), '\n', &found)) {
            break;
        }
        lines += 1;
        scan += found + 1;
        line_start = scan;
    }
    return (LineLookupResult){
        .status = STATUS_OK,
        .line = line_index(lines),
        .line_start = byte_offset(line_start),
    };
}

/**
 * copy a byte range from a slice-backed text source into a caller buffer.
 *
 * @param context pointer to the backing ByteSlice
 * @param offset starting byte offset to copy from
 * @param length number of bytes to copy
 * @param dest destination buffer, nullable only when length is zero
 * @return execution status indicating success or bounds failure
 */
static ExecStatus slice_source_read_bytes(
    const void* context,
    ByteOffset offset,
    u64 length,
    u8* dest
) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    assert(dest != nullptr || length == 0);
    if (offset.raw > slice->len || length > slice->len - offset.raw) {
        return STATUS_ERR_INVALID;
    }
    if (length > 0) {
        core_memcpy(dest, slice->ptr + offset.raw, length);
    }
    return STATUS_OK;
}

/**
 * return the full slice chunk containing offset, or empty at or past EOF.
 *
 * @param context pointer to the backing ByteSlice
 * @param offset byte offset to locate
 * @param out_start optional output receiving zero for non-empty chunks or slice length at EOF
 * @return full slice when offset precedes EOF, otherwise empty slice
 */
static ByteSlice slice_source_chunk_at(
    const void* context,
    ByteOffset offset,
    ByteOffset* out_start
) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    if (offset.raw >= slice->len) {
        if (out_start != nullptr) {
            *out_start = byte_offset(slice->len);
        }
        return slice_empty();
    }
    if (out_start != nullptr) {
        *out_start = byte_offset(0);
    }
    return *slice;
}

/**
 * return the contiguous slice prefix strictly before offset.
 *
 * @param context pointer to the backing ByteSlice
 * @param offset exclusive ending byte offset, clamped to slice length
 * @param out_start optional output receiving zero
 * @return prefix ending at clamped offset, or empty when offset is zero or slice is empty
 */
static ByteSlice slice_source_chunk_before(
    const void* context,
    ByteOffset offset,
    ByteOffset* out_start
) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    if (out_start != nullptr) {
        *out_start = byte_offset(0);
    }
    if (offset.raw == 0 || slice->len == 0) {
        return slice_empty();
    }
    u64 end = min_u64(offset.raw, slice->len);
    return slice_sub(*slice, 0, end);
}

/**
 * snap a byte offset within a slice downward or upward to a UTF-8 codepoint boundary.
 *
 * @param slice backing byte slice
 * @param offset byte offset to snap
 * @param ceil_dir true to snap upward, false to snap downward
 * @return snapped byte offset clamped to slice length
 */
static ByteOffset slice_snap_codepoint(ByteSlice slice, ByteOffset offset, bool ceil_dir) {
    if (offset.raw >= slice.len) {
        return byte_offset(slice.len);
    }
    if (offset.raw == 0) {
        return byte_offset(0);
    }
    u64 pos = offset.raw;
    if ((slice.ptr[pos] & 0xC0U) != 0x80U) {
        return offset;
    }
    u64 back = 1;
    while (back < 4 && pos >= back) {
        if ((slice.ptr[pos - back] & 0xC0U) != 0x80U) {
            break;
        }
        back += 1;
    }
    if (pos < back) {
        return offset;
    }
    u64 lead = pos - back;
    TextToken token = { 0 };
    bool decoded = utf8_decode_next(slice, lead, &token);
    if (decoded && !token.is_raw_byte) {
        if (lead + token.byte_len > pos) {
            if (ceil_dir) {
                return byte_offset(lead + token.byte_len);
            }
            return byte_offset(lead);
        }
    }
    return offset;
}

/**
 * snap a slice byte offset downward to a UTF-8 codepoint boundary.
 *
 * @param context pointer to the backing ByteSlice
 * @param offset byte offset to snap
 * @return snapped byte offset at or before offset
 */
static ByteOffset slice_source_snap_floor(const void* context, ByteOffset offset) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    return slice_snap_codepoint(*slice, offset, false);
}

/**
 * snap a slice byte offset upward to a UTF-8 codepoint boundary.
 *
 * @param context pointer to the backing ByteSlice
 * @param offset byte offset to snap
 * @return snapped byte offset at or after offset
 */
static ByteOffset slice_source_snap_ceil(const void* context, ByteOffset offset) {
    const ByteSlice* slice = reinterpret_cast(const ByteSlice*, context);
    assert(slice != nullptr);
    return slice_snap_codepoint(*slice, offset, true);
}

static const TextSourceVtable SLICE_TEXT_VTABLE = {
    .total_bytes = slice_source_total_bytes,
    .line_count = slice_source_line_count,
    .line_start = slice_source_line_start,
    .line_range = slice_source_line_range,
    .byte_to_line = slice_source_byte_to_line,
    .read_bytes = slice_source_read_bytes,
    .chunk_at = slice_source_chunk_at,
    .chunk_before = slice_source_chunk_before,
    .snap_codepoint_floor = slice_source_snap_floor,
    .snap_codepoint_ceil = slice_source_snap_ceil,
};

/**
 * construct a text source viewing an immutable byte slice.
 *
 * the slice descriptor and its backing bytes must outlive the returned source.
 *
 * @param slice non-null pointer to the backing byte slice
 * @return text source bound to the slice
 */
[[nodiscard]] TextSource text_source_from_slice(const ByteSlice* slice) {
    assert(slice != nullptr);
    return (TextSource){
        .vtable = &SLICE_TEXT_VTABLE,
        .context = slice,
    };
}
