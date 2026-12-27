/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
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
    return left < right ? left : right;
}

/**
 * return the larger of two 32-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return maximum of left and right
 */
[[nodiscard]] static inline u32 max_u32(u32 left, u32 right) {
    return left > right ? left : right;
}

/**
 * return the smaller of two 64-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return minimum of left and right
 */
[[nodiscard]] static inline u64 min_u64(u64 left, u64 right) {
    return left < right ? left : right;
}

/**
 * return the larger of two 64-bit unsigned integers.
 *
 * @param left first operand
 * @param right second operand
 * @return maximum of left and right
 */
[[nodiscard]] static inline u64 max_u64(u64 left, u64 right) {
    return left > right ? left : right;
}
