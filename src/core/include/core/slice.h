/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"

typedef struct {
    const u8* ptr;
    u64 len;
} ByteSlice;

typedef struct {
    u8* ptr;
    u64 len;
} MutByteSlice;

typedef struct {
    u64 off;
    u64 len;
} ByteSpan;

/**
 * construct a byte slice from a string literal at compile time.
 *
 * @param literal string literal excluding the terminating NUL byte
 * @return byte slice viewing the literal bytes
 */
#define SLICE_LIT(literal) \
    ((ByteSlice){ \
        .ptr = reinterpret_cast(const u8*, "" literal), \
        .len = static_cast(u64, sizeof(literal) - 1U), \
    })

/**
 * return an empty byte slice with null pointer and zero length.
 *
 * @return empty byte slice
 */
ByteSlice slice_empty(void);

/**
 * construct a byte slice from a pointer and byte length.
 *
 * data may be null only when length is zero.
 *
 * @param data pointer to start of bytes, or null when length is zero
 * @param length number of bytes referenced
 * @return byte slice viewing the provided range
 */
ByteSlice slice_from_parts(const u8* data, u64 length);

/**
 * construct a byte slice from a NUL-terminated string.
 *
 * @param text non-null pointer to NUL-terminated string
 * @return byte slice excluding the terminating NUL byte
 */
ByteSlice slice_from_cstr(const char* text);

/**
 * view a mutable byte slice as an immutable byte slice.
 *
 * @param slice mutable slice whose pointer is non-null when length is nonzero
 * @return immutable byte slice viewing the same bytes
 */
ByteSlice slice_from_mut(MutByteSlice slice);

/**
 * test whether two byte slices have identical lengths and byte contents.
 *
 * @param left first byte slice
 * @param right second byte slice
 * @return true when lengths and all bytes match
 */
bool slice_eq(ByteSlice left, ByteSlice right);

/**
 * test whether a byte slice begins with the given prefix.
 *
 * @param slice byte slice to inspect
 * @param prefix candidate prefix bytes
 * @return true when slice starts with prefix
 */
bool slice_starts_with(ByteSlice slice, ByteSlice prefix);

/**
 * test whether a byte slice ends with the given suffix.
 *
 * @param slice byte slice to inspect
 * @param suffix candidate suffix bytes
 * @return true when slice ends with suffix
 */
bool slice_ends_with(ByteSlice slice, ByteSlice suffix);

/**
 * return a sub-slice covering half-open byte range start to end.
 *
 * caller must ensure start is at most end and end is at most slice length.
 *
 * @param slice source byte slice
 * @param start inclusive starting byte offset
 * @param end exclusive ending byte offset
 * @return sub-slice covering the requested range, or empty when start equals end
 */
ByteSlice slice_sub(ByteSlice slice, u64 start, u64 end);

/**
 * drop up to count leading bytes from a byte slice.
 *
 * @param slice source byte slice
 * @param count number of leading bytes to discard, clamped to slice length
 * @return remaining trailing byte slice
 */
ByteSlice slice_drop(ByteSlice slice, u64 count);

/**
 * take up to count leading bytes from a byte slice.
 *
 * @param slice source byte slice
 * @param count number of leading bytes to keep, clamped to slice length
 * @return leading byte slice
 */
ByteSlice slice_take(ByteSlice slice, u64 count);

/**
 * find the first occurrence of a byte value inside a byte slice.
 *
 * leaves out_index unchanged when the target byte is absent.
 *
 * @param slice byte slice to search
 * @param target byte value to locate
 * @param out_index non-null output receiving the zero-based offset on success
 * @return true when target is found, false otherwise
 */
bool slice_find_byte(ByteSlice slice, u8 target, u64* out_index);

/**
 * test whether a byte slice contains zero bytes.
 *
 * @param slice byte slice to inspect
 * @return true when slice length is zero
 */
[[nodiscard]] bool slice_is_empty(ByteSlice slice);

/**
 * test whether a byte slice contains at least one occurrence of byte.
 *
 * @param slice byte slice to search
 * @param byte target byte value to look for
 * @return true when byte appears in slice
 */
[[nodiscard]] bool slice_contains_byte(ByteSlice slice, u8 byte);

/**
 * trim leading and trailing ASCII space, tab, CR, and LF bytes from a slice.
 *
 * @param slice source byte slice
 * @return sub-slice with surrounding ASCII whitespace removed
 */
[[nodiscard]] ByteSlice slice_trim_ascii(ByteSlice slice);
