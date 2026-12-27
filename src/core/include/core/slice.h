/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#pragma once

#include <stdint.h>

typedef struct {
    const uint8_t* ptr;
    uint64_t len;
} ByteSlice;

typedef struct {
    uint8_t* ptr;
    uint64_t len;
} MutByteSlice;

typedef struct {
    uint64_t off;
    uint64_t len;
} ByteSpan;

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
ByteSlice slice_from_parts(const uint8_t* data, uint64_t length);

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
ByteSlice slice_sub(ByteSlice slice, uint64_t start, uint64_t end);

/**
 * drop up to count leading bytes from a byte slice.
 *
 * @param slice source byte slice
 * @param count number of leading bytes to discard, clamped to slice length
 * @return remaining trailing byte slice
 */
ByteSlice slice_drop(ByteSlice slice, uint64_t count);

/**
 * take up to count leading bytes from a byte slice.
 *
 * @param slice source byte slice
 * @param count number of leading bytes to keep, clamped to slice length
 * @return leading byte slice
 */
ByteSlice slice_take(ByteSlice slice, uint64_t count);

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
bool slice_find_byte(ByteSlice slice, uint8_t target, uint64_t* out_index);
