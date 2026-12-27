/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#include "core/slice.h"

#include "core/types.h"

#include <assert.h>
#include <string.h>

/**
 * return an empty byte slice with null pointer and zero length.
 *
 * @return empty byte slice
 */
ByteSlice slice_empty(void) {
    return (ByteSlice){ .ptr = nullptr, .len = 0 };
}

/**
 * construct a byte slice from a pointer and byte length.
 *
 * asserts that data is non-null whenever length is nonzero.
 *
 * @param data pointer to start of bytes, or null when length is zero
 * @param length number of bytes referenced
 * @return byte slice viewing the provided range
 */
ByteSlice slice_from_parts(const u8* data, u64 length) {
    assert(data != nullptr || length == 0);
    return (ByteSlice){ .ptr = data, .len = length };
}

/**
 * construct a byte slice from a NUL-terminated string.
 *
 * asserts that text is non-null.
 *
 * @param text non-null pointer to NUL-terminated string
 * @return byte slice excluding the terminating NUL byte
 */
ByteSlice slice_from_cstr(const char* text) {
    assert(text != nullptr);
    return (ByteSlice){
        .ptr = reinterpret_cast(const u8*, text),
        .len = static_cast(u64, strlen(text)),
    };
}

/**
 * view a mutable byte slice as an immutable byte slice.
 *
 * asserts that the backing pointer is non-null whenever length is nonzero.
 *
 * @param slice mutable slice to convert
 * @return immutable byte slice viewing the same bytes
 */
ByteSlice slice_from_mut(MutByteSlice slice) {
    assert(slice.ptr != nullptr || slice.len == 0);
    return (ByteSlice){ .ptr = slice.ptr, .len = slice.len };
}

/**
 * test whether two byte slices have identical lengths and byte contents.
 *
 * asserts non-null backing pointers and size_t bounds when length is nonzero.
 *
 * @param left first byte slice
 * @param right second byte slice
 * @return true when lengths and all bytes match
 */
bool slice_eq(ByteSlice left, ByteSlice right) {
    if (left.len != right.len) {
        return false;
    }
    if (left.len == 0) {
        return true;
    }
    assert(left.ptr != nullptr && right.ptr != nullptr);
    assert(left.len <= static_cast(u64, SIZE_MAX));
    return memcmp(left.ptr, right.ptr, static_cast(usize, left.len)) == 0;
}

/**
 * test whether a byte slice begins with the given prefix.
 *
 * asserts non-null backing pointers and size_t bounds when prefix length is nonzero.
 *
 * @param slice byte slice to inspect
 * @param prefix candidate prefix bytes
 * @return true when slice starts with prefix
 */
bool slice_starts_with(ByteSlice slice, ByteSlice prefix) {
    if (prefix.len > slice.len) {
        return false;
    }
    if (prefix.len == 0) {
        return true;
    }
    assert(slice.ptr != nullptr && prefix.ptr != nullptr);
    assert(prefix.len <= static_cast(u64, SIZE_MAX));
    return memcmp(slice.ptr, prefix.ptr, static_cast(usize, prefix.len)) == 0;
}

/**
 * test whether a byte slice ends with the given suffix.
 *
 * asserts non-null backing pointers and size_t bounds when suffix length is nonzero.
 *
 * @param slice byte slice to inspect
 * @param suffix candidate suffix bytes
 * @return true when slice ends with suffix
 */
bool slice_ends_with(ByteSlice slice, ByteSlice suffix) {
    if (suffix.len > slice.len) {
        return false;
    }
    if (suffix.len == 0) {
        return true;
    }
    assert(slice.ptr != nullptr && suffix.ptr != nullptr);
    assert(suffix.len <= static_cast(u64, SIZE_MAX));
    return memcmp(slice.ptr + (slice.len - suffix.len), suffix.ptr, static_cast(usize, suffix.len))
           == 0;
}

/**
 * return a sub-slice covering half-open byte range start to end.
 *
 * asserts start <= end <= slice length and a non-null pointer when length is nonzero.
 *
 * @param slice source byte slice
 * @param start inclusive starting byte offset
 * @param end exclusive ending byte offset
 * @return sub-slice covering the requested range, or empty when start equals end
 */
ByteSlice slice_sub(ByteSlice slice, u64 start, u64 end) {
    assert(start <= end && end <= slice.len);
    u64 length = end - start;
    if (length == 0) {
        return slice_empty();
    }
    assert(slice.ptr != nullptr);
    return (ByteSlice){ .ptr = slice.ptr + start, .len = length };
}

/**
 * drop up to count leading bytes from a byte slice.
 *
 * @param slice source byte slice
 * @param count number of leading bytes to discard, clamped to slice length
 * @return remaining trailing byte slice
 */
ByteSlice slice_drop(ByteSlice slice, u64 count) {
    u64 clamped = min_u64(count, slice.len);
    return slice_sub(slice, clamped, slice.len);
}

/**
 * take up to count leading bytes from a byte slice.
 *
 * @param slice source byte slice
 * @param count number of leading bytes to keep, clamped to slice length
 * @return leading byte slice
 */
ByteSlice slice_take(ByteSlice slice, u64 count) {
    u64 clamped = min_u64(count, slice.len);
    return slice_sub(slice, 0, clamped);
}

/**
 * find the first occurrence of a byte value inside a byte slice.
 *
 * asserts out_index is non-null, and leaves it unchanged when target is absent.
 *
 * @param slice byte slice to search
 * @param target byte value to locate
 * @param out_index non-null output receiving the zero-based offset on success
 * @return true when target is found, false otherwise
 */
bool slice_find_byte(ByteSlice slice, u8 target, u64* out_index) {
    assert(out_index != nullptr);
    if (slice.len == 0) {
        return false;
    }
    assert(slice.ptr != nullptr);
    assert(slice.len <= static_cast(u64, SIZE_MAX));
    const void* found = memchr(slice.ptr, static_cast(int, target), static_cast(usize, slice.len));
    if (found == nullptr) {
        return false;
    }
    assert(reinterpret_cast(uptr, found) >= reinterpret_cast(uptr, slice.ptr));
    *out_index =
        static_cast(u64, reinterpret_cast(uptr, found) - reinterpret_cast(uptr, slice.ptr));
    return true;
}

/**
 * test whether a byte slice contains zero bytes.
 *
 * @param slice byte slice to inspect
 * @return true when slice length is zero
 */
[[nodiscard]] bool slice_is_empty(ByteSlice slice) {
    return slice.len == 0;
}

/**
 * test whether a byte slice contains at least one occurrence of byte.
 *
 * @param slice byte slice to search
 * @param byte target byte value to look for
 * @return true when byte appears in slice
 */
[[nodiscard]] bool slice_contains_byte(ByteSlice slice, u8 byte) {
    u64 index = 0;
    return slice_find_byte(slice, byte, &index);
}

/**
 * test whether a byte is an ASCII whitespace character trimmed by slice_trim_ascii.
 *
 * @param byte byte value to classify
 * @return true for space, tab, carriage return, or line feed
 */
static bool is_ascii_trim_byte(u8 byte) {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}

/**
 * trim leading and trailing ASCII space, tab, CR, and LF bytes from a slice.
 *
 * @param slice source byte slice
 * @return sub-slice with surrounding ASCII whitespace removed
 */
[[nodiscard]] ByteSlice slice_trim_ascii(ByteSlice slice) {
    if (slice.len == 0) {
        return slice_empty();
    }
    assert(slice.ptr != nullptr);
    u64 start = 0;
    while (start < slice.len && is_ascii_trim_byte(slice.ptr[start])) {
        start += 1U;
    }
    u64 end = slice.len;
    while (end > start && is_ascii_trim_byte(slice.ptr[end - 1U])) {
        end -= 1U;
    }
    return slice_sub(slice, start, end);
}
