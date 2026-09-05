#include "core/slice.h"

#include "core/types.h"

#include <assert.h>
#include <string.h>

ByteSlice slice_empty(void) {
    return (ByteSlice){ .ptr = nullptr, .len = 0 };
}

ByteSlice slice_from_parts(const uint8_t* ptr, size_t len) {
    assert(ptr != nullptr || len == 0);
    return (ByteSlice){ .ptr = ptr, .len = len };
}

ByteSlice slice_from_cstr(const char* cstr) {
    assert(cstr != nullptr);
    return (ByteSlice){ .ptr = (const uint8_t*)cstr, .len = strlen(cstr) };
}

ByteSlice slice_from_mut(MutByteSlice m) {
    assert(m.ptr != nullptr || m.len == 0);
    return (ByteSlice){ .ptr = m.ptr, .len = m.len };
}

bool slice_eq(ByteSlice a, ByteSlice b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    assert(a.ptr != nullptr && b.ptr != nullptr);
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}

bool slice_starts_with(ByteSlice s, ByteSlice prefix) {
    if (prefix.len > s.len) {
        return false;
    }
    if (prefix.len == 0) {
        return true;
    }
    assert(s.ptr != nullptr && prefix.ptr != nullptr);
    return memcmp(s.ptr, prefix.ptr, prefix.len) == 0;
}

bool slice_ends_with(ByteSlice s, ByteSlice suffix) {
    if (suffix.len > s.len) {
        return false;
    }
    if (suffix.len == 0) {
        return true;
    }
    assert(s.ptr != nullptr && suffix.ptr != nullptr);
    return memcmp(s.ptr + (s.len - suffix.len), suffix.ptr, suffix.len) == 0;
}

ByteSlice slice_sub(ByteSlice s, size_t start, size_t end) {
    assert(start <= end && end <= s.len);
    size_t len = end - start;
    if (len == 0) {
        return slice_empty();
    }
    assert(s.ptr != nullptr);
    return (ByteSlice){ .ptr = s.ptr + start, .len = len };
}

ByteSlice slice_drop(ByteSlice s, size_t count) {
    size_t clamped = min_size(count, s.len);
    return slice_sub(s, clamped, s.len);
}

ByteSlice slice_take(ByteSlice s, size_t count) {
    size_t clamped = min_size(count, s.len);
    return slice_sub(s, 0, clamped);
}

bool slice_find_byte(ByteSlice s, uint8_t b, size_t* out_idx) {
    assert(out_idx != nullptr);
    if (s.len == 0) {
        return false;
    }
    assert(s.ptr != nullptr);
    const void* found = memchr(s.ptr, (int)b, s.len);
    if (found == nullptr) {
        return false;
    }
    ptrdiff_t diff = (const uint8_t*)found - s.ptr;
    assert(diff >= 0);
    *out_idx = (size_t)diff;
    return true;
}
