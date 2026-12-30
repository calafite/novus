/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-30
 */
#pragma once

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef size_t usize;
typedef ptrdiff_t isize;
typedef uintptr_t uptr;
typedef intptr_t iptr;
typedef float f32;
typedef double f64;

#define static_cast(type, value) ((type)(value))
#define reinterpret_cast(type, value) ((type)(value))
#define const_cast(type, value) ((type)(uptr)(value))

typedef enum : u8 {
    STATUS_OK = 0,
    STATUS_ERR_OOM,
    STATUS_ERR_IO,
    STATUS_ERR_INVALID,
    STATUS_ERR_NOT_FOUND,
    STATUS_ERR_OVERFLOW,
    STATUS_ERR_BUSY,
    STATUS_ERR_CONFLICT,
    STATUS_ERR_UNSUPPORTED,
} ExecStatus;

typedef struct {
    u32 raw;
} NodeId;

constexpr NodeId NODE_NULL = { .raw = 0 };

typedef struct {
    u64 raw;
} ByteOffset;

typedef struct {
    u64 raw;
} ByteLength;

typedef struct {
    u64 raw;
} LineIndex;

typedef struct {
    u64 raw;
} ColumnIndex;

typedef struct {
    u32 raw;
} GenStamp;

typedef struct {
    ByteOffset start;
    ByteOffset end;
} ByteRange;

typedef struct {
    ByteOffset start;
    ByteOffset end;
} LineRange;

typedef struct {
    ExecStatus status;
    ByteOffset offset;
} ByteOffsetResult;

typedef struct {
    ExecStatus status;
    ByteOffset start;
    ByteOffset end;
} ByteRangeResult;

typedef struct {
    ExecStatus status;
    ByteOffset start;
    ByteOffset end;
} LineRangeResult;

typedef struct {
    ExecStatus status;
    LineIndex line;
    ByteOffset line_start;
} LineLookupResult;

/**
 * propagate a non-OK ExecStatus by returning immediately from the caller.
 *
 * @param expr expression evaluating to ExecStatus
 */
#define TRY(expr) \
    do { \
        ExecStatus novus_try_status_ = (expr); \
        if (novus_try_status_ != STATUS_OK) { \
            return novus_try_status_; \
        } \
    } while (false)

/**
 * propagate a non-OK ExecStatus into status_var and jump to label.
 *
 * @param expr expression evaluating to ExecStatus
 * @param status_var caller ExecStatus variable receiving the failing status
 * @param label cleanup label to jump to on failure
 */
#define TRY_GOTO(expr, status_var, label) \
    do { \
        ExecStatus novus_try_status_ = (expr); \
        if (novus_try_status_ != STATUS_OK) { \
            (status_var) = novus_try_status_; \
            goto label; \
        } \
    } while (false)

/**
 * propagate a non-OK ExecStatus into caller local status and jump to cleanup.
 *
 * requires the caller scope to define ExecStatus status and a cleanup label.
 *
 * @param expr expression evaluating to ExecStatus
 */
#define TRY_CLEANUP(expr) TRY_GOTO(expr, status, cleanup)

/**
 * return true when a node identifier equals the null sentinel.
 *
 * @param id node identifier to inspect
 * @return true if id has raw value zero, false otherwise
 */
[[nodiscard]] static inline bool node_id_is_null(NodeId id) {
    return id.raw == 0;
}

/**
 * compare two node identifiers for equality.
 *
 * @param left first node identifier
 * @param right second node identifier
 * @return true if both identifiers carry the same raw value
 */
[[nodiscard]] static inline bool node_id_eq(NodeId left, NodeId right) {
    return left.raw == right.raw;
}

/**
 * wrap a raw byte offset into a ByteOffset value.
 *
 * @param raw zero-based byte offset
 * @return strongly typed byte offset
 */
[[nodiscard]] static inline ByteOffset byte_offset(u64 raw) {
    return (ByteOffset){ .raw = raw };
}

/**
 * wrap a raw byte count into a ByteLength value.
 *
 * @param raw byte length value
 * @return strongly typed byte length
 */
[[nodiscard]] static inline ByteLength byte_length(u64 raw) {
    return (ByteLength){ .raw = raw };
}

/**
 * wrap a raw zero-based line number into a LineIndex value.
 *
 * @param raw zero-based line index
 * @return strongly typed line index
 */
[[nodiscard]] static inline LineIndex line_index(u64 raw) {
    return (LineIndex){ .raw = raw };
}

/**
 * wrap a raw zero-based column number into a ColumnIndex value.
 *
 * @param raw zero-based column index
 * @return strongly typed column index
 */
[[nodiscard]] static inline ColumnIndex column_index(u64 raw) {
    return (ColumnIndex){ .raw = raw };
}

/**
 * wrap a raw generation counter into a GenStamp value.
 *
 * @param raw generation stamp value
 * @return strongly typed generation stamp
 */
[[nodiscard]] static inline GenStamp gen_stamp(u32 raw) {
    return (GenStamp){ .raw = raw };
}

/**
 * compare two byte offsets for equality.
 *
 * @param left first byte offset
 * @param right second byte offset
 * @return true if both offsets share the same raw value
 */
[[nodiscard]] static inline bool byte_offset_eq(ByteOffset left, ByteOffset right) {
    return left.raw == right.raw;
}

/**
 * compare two byte lengths for equality.
 *
 * @param left first byte length
 * @param right second byte length
 * @return true if both lengths share the same raw value
 */
[[nodiscard]] static inline bool byte_length_eq(ByteLength left, ByteLength right) {
    return left.raw == right.raw;
}

/**
 * compare two line indices for equality.
 *
 * @param left first line index
 * @param right second line index
 * @return true if both line indices share the same raw value
 */
[[nodiscard]] static inline bool line_index_eq(LineIndex left, LineIndex right) {
    return left.raw == right.raw;
}

/**
 * compare two column indices for equality.
 *
 * @param left first column index
 * @param right second column index
 * @return true if both column indices share the same raw value
 */
[[nodiscard]] static inline bool column_index_eq(ColumnIndex left, ColumnIndex right) {
    return left.raw == right.raw;
}

/**
 * compare two generation stamps for equality.
 *
 * @param left first generation stamp
 * @param right second generation stamp
 * @return true if both generation stamps share the same raw value
 */
[[nodiscard]] static inline bool gen_stamp_eq(GenStamp left, GenStamp right) {
    return left.raw == right.raw;
}

/**
 * construct a byte range from start and end offsets.
 *
 * @param start starting byte offset
 * @param end ending byte offset
 * @return byte range holding start and end
 */
[[nodiscard]] static inline ByteRange byte_range(ByteOffset start, ByteOffset end) {
    return (ByteRange){ .start = start, .end = end };
}

/**
 * compare two byte ranges for equality.
 *
 * @param left first byte range
 * @param right second byte range
 * @return true if both start and end offsets match
 */
[[nodiscard]] static inline bool byte_range_eq(ByteRange left, ByteRange right) {
    return byte_offset_eq(left.start, right.start) && byte_offset_eq(left.end, right.end);
}

/**
 * construct a line range from start and end byte offsets.
 *
 * @param start starting byte offset of the line
 * @param end ending byte offset of the line
 * @return line range holding start and end
 */
[[nodiscard]] static inline LineRange line_range(ByteOffset start, ByteOffset end) {
    return (LineRange){ .start = start, .end = end };
}

/**
 * compare two line ranges for equality.
 *
 * @param left first line range
 * @param right second line range
 * @return true if both start and end offsets match
 */
[[nodiscard]] static inline bool line_range_eq(LineRange left, LineRange right) {
    return byte_offset_eq(left.start, right.start) && byte_offset_eq(left.end, right.end);
}

/**
 * narrow a 32-bit unsigned value to 8 bits, asserting it fits.
 *
 * @param value input value required to be at most UINT8_MAX
 * @return narrowed 8-bit unsigned value
 */
[[nodiscard]] static inline u8 u8_from_u32(u32 value) {
    assert(value <= UINT8_MAX);
    return static_cast(u8, value);
}

/**
 * narrow a 64-bit unsigned value to 8 bits, asserting it fits.
 *
 * @param value input value required to be at most UINT8_MAX
 * @return narrowed 8-bit unsigned value
 */
[[nodiscard]] static inline u8 u8_from_u64(u64 value) {
    assert(value <= UINT8_MAX);
    return static_cast(u8, value);
}

/**
 * narrow a 32-bit unsigned value to 16 bits, asserting it fits.
 *
 * @param value input value required to be at most UINT16_MAX
 * @return narrowed 16-bit unsigned value
 */
[[nodiscard]] static inline u16 u16_from_u32(u32 value) {
    assert(value <= UINT16_MAX);
    return static_cast(u16, value);
}

/**
 * narrow a 64-bit unsigned value to 16 bits, asserting it fits.
 *
 * @param value input value required to be at most UINT16_MAX
 * @return narrowed 16-bit unsigned value
 */
[[nodiscard]] static inline u16 u16_from_u64(u64 value) {
    assert(value <= UINT16_MAX);
    return static_cast(u16, value);
}

/**
 * narrow a 64-bit unsigned value to 32 bits, asserting it fits.
 *
 * @param value input value required to be at most UINT32_MAX
 * @return narrowed 32-bit unsigned value
 */
[[nodiscard]] static inline u32 u32_from_u64(u64 value) {
    assert(value <= UINT32_MAX);
    return static_cast(u32, value);
}

/**
 * narrow a 64-bit unsigned value to signed 32 bits, asserting it fits.
 *
 * @param value input value required to be at most INT32_MAX
 * @return narrowed signed 32-bit value
 */
[[nodiscard]] static inline i32 i32_from_u64(u64 value) {
    assert(value <= static_cast(u64, INT32_MAX));
    return static_cast(i32, value);
}

/**
 * return an 8-bit unsigned value unchanged.
 *
 * @param value 8-bit unsigned input value
 * @return unchanged value
 */
[[nodiscard]] static inline u8 u8_from_u8(u8 value) {
    return value;
}

/**
 * narrow a 16-bit unsigned value to 8 bits, asserting it fits.
 *
 * @param value input value required to be at most UINT8_MAX
 * @return narrowed 8-bit unsigned value
 */
[[nodiscard]] static inline u8 u8_from_u16(u16 value) {
    assert(value <= UINT8_MAX);
    return static_cast(u8, value);
}

/**
 * return a 16-bit unsigned value unchanged.
 *
 * @param value 16-bit unsigned input value
 * @return unchanged value
 */
[[nodiscard]] static inline u16 u16_from_u16(u16 value) {
    return value;
}

/**
 * return a 32-bit unsigned value unchanged.
 *
 * @param value 32-bit unsigned input value
 * @return unchanged value
 */
[[nodiscard]] static inline u32 u32_from_u32(u32 value) {
    return value;
}

/**
 * return a signed 32-bit value unchanged.
 *
 * @param value signed 32-bit input value
 * @return unchanged value
 */
[[nodiscard]] static inline i32 i32_from_i32(i32 value) {
    return value;
}

/**
 * narrow a 32-bit unsigned value to signed 32 bits, asserting it fits.
 *
 * @param value input value required to be at most INT32_MAX
 * @return narrowed signed 32-bit value
 */
[[nodiscard]] static inline i32 i32_from_u32(u32 value) {
    assert(value <= static_cast(u32, INT32_MAX));
    return static_cast(i32, value);
}

/**
 * narrow a signed 64-bit value to signed 32 bits, asserting it fits.
 *
 * @param value input value required to lie between INT32_MIN and INT32_MAX
 * @return narrowed signed 32-bit value
 */
[[nodiscard]] static inline i32 i32_from_i64(i64 value) {
    assert(value >= INT32_MIN && value <= INT32_MAX);
    return static_cast(i32, value);
}

/**
 * checked narrowing conversion to u8 selected by the input integer type.
 *
 * @param value unsigned integer value of type u8, u16, u32, or u64
 * @return narrowed 8-bit unsigned value
 */
#define narrow_u8(value) \
    _Generic((value), u8: u8_from_u8, u16: u8_from_u16, u32: u8_from_u32, u64: u8_from_u64)(value)

/**
 * checked narrowing conversion to u16 selected by the input integer type.
 *
 * @param value unsigned integer value of type u16, u32, or u64
 * @return narrowed 16-bit unsigned value
 */
#define narrow_u16(value) \
    _Generic((value), u16: u16_from_u16, u32: u16_from_u32, u64: u16_from_u64)(value)

/**
 * checked narrowing conversion to u32 selected by the input integer type.
 *
 * @param value unsigned integer value of type u32 or u64
 * @return narrowed 32-bit unsigned value
 */
#define narrow_u32(value) _Generic((value), u32: u32_from_u32, u64: u32_from_u64)(value)

/**
 * checked narrowing conversion to i32 selected by the input integer type.
 *
 * @param value integer value of type i32, i64, u32, or u64
 * @return narrowed signed 32-bit value
 */
#define narrow_i32(value) \
    _Generic((value), i32: i32_from_i32, i64: i32_from_i64, u32: i32_from_u32, u64: i32_from_u64)( \
        value \
    )

/**
 * advance a byte offset by a byte length, asserting against u64 overflow.
 *
 * @param offset starting byte offset
 * @param length byte length to add
 * @return advanced byte offset
 */
[[nodiscard]] static inline ByteOffset offset_add(ByteOffset offset, ByteLength length) {
    assert(offset.raw <= UINT64_MAX - length.raw);
    return byte_offset(offset.raw + length.raw);
}

/**
 * subtract a byte length from a byte offset, saturating at zero.
 *
 * @param offset starting byte offset
 * @param length byte length to subtract
 * @return reduced byte offset, clamped to zero
 */
[[nodiscard]] static inline ByteOffset offset_sub(ByteOffset offset, ByteLength length) {
    if (offset.raw <= length.raw) {
        return byte_offset(0U);
    }
    return byte_offset(offset.raw - length.raw);
}

/**
 * return the byte distance from start to end, saturating at zero when end precedes start.
 *
 * @param end ending byte offset
 * @param start starting byte offset
 * @return byte length separating start and end
 */
[[nodiscard]] static inline ByteLength offset_diff(ByteOffset end, ByteOffset start) {
    if (end.raw <= start.raw) {
        return byte_length(0U);
    }
    return byte_length(end.raw - start.raw);
}

/**
 * test whether left byte offset is strictly less than right.
 *
 * @param left first byte offset
 * @param right second byte offset
 * @return true when left precedes right
 */
[[nodiscard]] static inline bool offset_lt(ByteOffset left, ByteOffset right) {
    return left.raw < right.raw;
}

/**
 * test whether left byte offset is less than or equal to right.
 *
 * @param left first byte offset
 * @param right second byte offset
 * @return true when left precedes or equals right
 */
[[nodiscard]] static inline bool offset_le(ByteOffset left, ByteOffset right) {
    return left.raw <= right.raw;
}

/**
 * return the smaller of two byte offsets.
 *
 * @param left first byte offset
 * @param right second byte offset
 * @return minimum byte offset
 */
[[nodiscard]] static inline ByteOffset offset_min(ByteOffset left, ByteOffset right) {
    if (offset_lt(left, right)) {
        return left;
    }
    return right;
}

/**
 * return the larger of two byte offsets.
 *
 * @param left first byte offset
 * @param right second byte offset
 * @return maximum byte offset
 */
[[nodiscard]] static inline ByteOffset offset_max(ByteOffset left, ByteOffset right) {
    if (offset_lt(right, left)) {
        return left;
    }
    return right;
}

/**
 * construct a byte range from start and end offsets.
 *
 * @param start inclusive starting byte offset
 * @param end exclusive ending byte offset
 * @return byte range holding start and end
 */
[[nodiscard]] static inline ByteRange range_new(ByteOffset start, ByteOffset end) {
    return byte_range(start, end);
}

/**
 * test whether a half-open byte range contains zero bytes.
 *
 * @param range byte range to inspect
 * @return true when start is at or after end
 */
[[nodiscard]] static inline bool range_is_empty(ByteRange range) {
    return range.start.raw >= range.end.raw;
}

/**
 * compute the byte length of a half-open byte range, saturating at zero.
 *
 * @param range byte range to measure
 * @return number of bytes covered by range
 */
[[nodiscard]] static inline ByteLength range_length(ByteRange range) {
    return offset_diff(range.end, range.start);
}

/**
 * test whether a byte offset falls inside the half-open range start to end.
 *
 * @param range half-open byte range
 * @param offset byte offset to test
 * @return true when start is at most offset and offset is strictly less than end
 */
[[nodiscard]] static inline bool range_contains(ByteRange range, ByteOffset offset) {
    return offset.raw >= range.start.raw && offset.raw < range.end.raw;
}

/**
 * test whether two half-open byte ranges have a non-empty intersection.
 *
 * @param left first byte range
 * @param right second byte range
 * @return true when both ranges are non-empty and overlap
 */
[[nodiscard]] static inline bool range_overlaps(ByteRange left, ByteRange right) {
    return !range_is_empty(left) && !range_is_empty(right) && offset_lt(left.start, right.end)
           && offset_lt(right.start, left.end);
}

/**
 * clamp both endpoints of a byte range to at most limit.
 *
 * @param range byte range to clamp
 * @param limit maximum allowed byte offset
 * @return clamped byte range
 */
[[nodiscard]] static inline ByteRange range_clamp(ByteRange range, ByteOffset limit) {
    return range_new(offset_min(range.start, limit), offset_min(range.end, limit));
}

/**
 * compute the half-open intersection of two byte ranges.
 *
 * returns an empty range when the inputs do not overlap.
 *
 * @param left first byte range
 * @param right second byte range
 * @return overlapping sub-range, or empty range at the greater start offset
 */
[[nodiscard]] static inline ByteRange range_intersect(ByteRange left, ByteRange right) {
    ByteOffset start = offset_max(left.start, right.start);
    ByteOffset end = offset_min(left.end, right.end);
    if (!offset_lt(start, end)) {
        return range_new(start, start);
    }
    return range_new(start, end);
}

/**
 * advance a line index by one, asserting against u64 overflow.
 *
 * @param line current line index
 * @return next line index
 */
[[nodiscard]] static inline LineIndex line_next(LineIndex line) {
    assert(line.raw < UINT64_MAX);
    return line_index(line.raw + 1U);
}

/**
 * step a line index backward by one, saturating at zero.
 *
 * @param line current line index
 * @return previous line index, clamped to zero
 */
[[nodiscard]] static inline LineIndex line_prev(LineIndex line) {
    if (line.raw == 0U) {
        return line_index(0U);
    }
    return line_index(line.raw - 1U);
}

/**
 * test whether two line indices refer to the same line.
 *
 * @param left first line index
 * @param right second line index
 * @return true when both indices share the same raw value
 */
[[nodiscard]] static inline bool line_eq(LineIndex left, LineIndex right) {
    return line_index_eq(left, right);
}

/**
 * test whether left line index strictly precedes right.
 *
 * @param left first line index
 * @param right second line index
 * @return true when left is less than right
 */
[[nodiscard]] static inline bool line_lt(LineIndex left, LineIndex right) {
    return left.raw < right.raw;
}

/**
 * test whether a 32-bit unsigned integer is a nonzero power of two.
 *
 * @param value integer to inspect
 * @return true when value is nonzero and has exactly one bit set
 */
[[nodiscard]] static inline bool is_pow2_u32(u32 value) {
    return value != 0 && (value & (value - 1)) == 0;
}

/**
 * test whether a 64-bit unsigned integer is a nonzero power of two.
 *
 * @param value integer to inspect
 * @return true when value is nonzero and has exactly one bit set
 */
[[nodiscard]] static inline bool is_pow2_u64(u64 value) {
    return value != 0 && (value & (value - 1)) == 0;
}

/**
 * return the smaller of two 32-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return minimum of left and right
 */
[[nodiscard]] static inline u32 min_u32(u32 left, u32 right) {
    if (left < right) {
        return left;
    }
    return right;
}

/**
 * return the larger of two 32-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return maximum of left and right
 */
[[nodiscard]] static inline u32 max_u32(u32 left, u32 right) {
    if (left > right) {
        return left;
    }
    return right;
}

/**
 * return the smaller of two 64-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return minimum of left and right
 */
[[nodiscard]] static inline u64 min_u64(u64 left, u64 right) {
    if (left < right) {
        return left;
    }
    return right;
}

/**
 * return the larger of two 64-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return maximum of left and right
 */
[[nodiscard]] static inline u64 max_u64(u64 left, u64 right) {
    if (left > right) {
        return left;
    }
    return right;
}
