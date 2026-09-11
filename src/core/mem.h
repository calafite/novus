#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct {
    uint8_t* data;
    uint64_t len;
    uint64_t cap;
} HeapBuf;

typedef struct {
    const uint8_t* data;
    uint64_t len;
    bool is_mapped;
} MappedBuf;

void core_memcpy(void* dst, const void* src, uint64_t len);
void core_memmove(void* dst, const void* src, uint64_t len);
void core_memset(void* dst, uint8_t val, uint64_t len);

void heap_buf_init(HeapBuf* buf);
[[nodiscard]] ExecStatus heap_buf_reserve(HeapBuf* buf, uint64_t needed_cap);
[[nodiscard]] ExecStatus heap_buf_resize(HeapBuf* buf, uint64_t new_len);
[[nodiscard]] ExecStatus heap_buf_append(HeapBuf* buf, const void* data, uint64_t len);
void heap_buf_destroy(HeapBuf* buf);

[[nodiscard]] ExecStatus mapped_buf_load_fd(
    MappedBuf* mb,
    int32_t fd,
    uint64_t size,
    uint64_t mmap_threshold
);
[[nodiscard]] ExecStatus mapped_buf_from_slice(MappedBuf* mb, ByteSlice src);
[[nodiscard]] ExecStatus mapped_buf_promote_to_heap(MappedBuf* mb);
void mapped_buf_destroy(MappedBuf* mb);
