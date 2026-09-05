#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t* ptr;
    size_t len;
} ByteSlice;

typedef struct {
    uint8_t* ptr;
    size_t len;
} MutByteSlice;

typedef struct {
    uint64_t off;
    uint64_t len;
} ByteSpan;

ByteSlice slice_empty(void);
ByteSlice slice_from_parts(const uint8_t* ptr, size_t len);
ByteSlice slice_from_cstr(const char* cstr);
ByteSlice slice_from_mut(MutByteSlice m);
bool slice_eq(ByteSlice a, ByteSlice b);
bool slice_starts_with(ByteSlice s, ByteSlice prefix);
bool slice_ends_with(ByteSlice s, ByteSlice suffix);
ByteSlice slice_sub(ByteSlice s, size_t start, size_t end);
ByteSlice slice_drop(ByteSlice s, size_t count);
ByteSlice slice_take(ByteSlice s, size_t count);
bool slice_find_byte(ByteSlice s, uint8_t b, size_t* out_idx);
