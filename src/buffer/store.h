/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t PIECE_MAX_BYTES = 65536U;
constexpr uint64_t DEFAULT_MMAP_THRESHOLD = 1024ULL * 1024ULL;

typedef struct {
    MappedBuffer* backing;
} OrigStore;

typedef struct {
    HeapBuf pages;
} AddStore;

void orig_store_init_empty(OrigStore* store);
[[nodiscard]] ExecStatus orig_store_load_fd(
    OrigStore* store,
    int32_t fd,
    uint64_t size,
    uint64_t mmap_threshold
);
[[nodiscard]] ExecStatus orig_store_from_slice(OrigStore* store, ByteSlice src);
[[nodiscard]] ExecStatus orig_store_promote_to_heap(OrigStore* store);
ByteSlice orig_store_slice(const OrigStore* store, uint64_t offset, uint32_t len);
void orig_store_destroy(OrigStore* store);

void add_store_init(AddStore* store);
void add_store_destroy(AddStore* store);
[[nodiscard]] ExecStatus add_store_append(
    AddStore* store,
    ByteSlice data,
    uint64_t* out_src_offset
);
bool add_store_can_coalesce(const AddStore* store, uint64_t end_src_offset, uint64_t add_len);
ByteSlice add_store_slice(const AddStore* store, uint64_t src_offset, uint32_t len);
