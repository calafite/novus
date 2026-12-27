/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-27
 */
#include "buffer/store.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

void orig_store_init_empty(OrigStore* store) {
    assert(store != nullptr);
    *store = (OrigStore){ 0 };
}

[[nodiscard]] ExecStatus orig_store_load_fd(
    OrigStore* store,
    int32_t fd,
    uint64_t size,
    uint64_t mmap_threshold
) {
    assert(store != nullptr);
    orig_store_destroy(store);
    return mapped_buffer_load_descriptor(
        allocator_heap(), fd, size, mmap_threshold, &store->backing
    );
}

[[nodiscard]] ExecStatus orig_store_from_slice(OrigStore* store, ByteSlice src) {
    assert(store != nullptr);
    orig_store_destroy(store);
    return mapped_buffer_from_slice(allocator_heap(), src, &store->backing);
}

[[nodiscard]] ExecStatus orig_store_promote_to_heap(OrigStore* store) {
    assert(store != nullptr);
    if (store->backing == nullptr) {
        return STATUS_OK;
    }
    return mapped_buffer_promote(store->backing);
}

ByteSlice orig_store_slice(const OrigStore* store, uint64_t offset, uint32_t len) {
    assert(store != nullptr);
    if (len == 0) {
        return slice_empty();
    }
    ByteSlice data = mapped_buffer_slice(store->backing);
    assert(offset <= data.len);
    assert((uint64_t)len <= data.len - offset);
    return slice_from_parts(data.ptr + offset, (uint64_t)len);
}

void orig_store_destroy(OrigStore* store) {
    assert(store != nullptr);
    mapped_buffer_destroy(store->backing);
    store->backing = nullptr;
}

void add_store_init(AddStore* store) {
    assert(store != nullptr);
    heap_buf_init(&store->pages);
}

void add_store_destroy(AddStore* store) {
    assert(store != nullptr);
    uint64_t page_count = store->pages.len / (uint64_t)sizeof(HeapBuf);
    HeapBuf* pages = (HeapBuf*)store->pages.data;
    for (uint64_t i = 0; i < page_count; i += 1) {
        heap_buf_destroy(&pages[i]);
    }
    heap_buf_destroy(&store->pages);
}

[[nodiscard]] ExecStatus add_store_append(
    AddStore* store,
    ByteSlice data,
    uint64_t* out_src_offset
) {
    assert(store != nullptr);
    assert(out_src_offset != nullptr);
    assert(data.ptr != nullptr || data.len == 0);
    if (data.len == 0) {
        *out_src_offset = 0;
        return STATUS_OK;
    }
    if (data.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t page_count = store->pages.len / (uint64_t)sizeof(HeapBuf);
    if (page_count > 0) {
        HeapBuf* pages = (HeapBuf*)store->pages.data;
        HeapBuf* tail = &pages[page_count - 1];
        if (tail->cap - tail->len >= data.len && tail->len <= UINT32_MAX - data.len) {
            uint32_t page_idx = u32_from_u64(page_count - 1);
            uint32_t page_off = u32_from_u64(tail->len);
            core_memcpy(tail->data + tail->len, data.ptr, data.len);
            tail->len += data.len;
            *out_src_offset = ((uint64_t)page_idx << 32) | (uint64_t)page_off;
            return STATUS_OK;
        }
    }
    if (page_count >= UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t page_cap = max_u64((uint64_t)PIECE_MAX_BYTES, data.len);
    HeapBuf new_page = { 0 };
    heap_buf_init(&new_page);
    ExecStatus st = heap_buf_reserve(&new_page, page_cap);
    if (st != STATUS_OK) {
        return st;
    }
    core_memcpy(new_page.data, data.ptr, data.len);
    new_page.len = data.len;
    st = heap_buf_append(&store->pages, &new_page, (uint64_t)sizeof(HeapBuf));
    if (st != STATUS_OK) {
        heap_buf_destroy(&new_page);
        return st;
    }
    uint32_t new_idx = u32_from_u64(page_count);
    *out_src_offset = (uint64_t)new_idx << 32;
    return STATUS_OK;
}

bool add_store_can_coalesce(const AddStore* store, uint64_t end_src_offset, uint64_t add_len) {
    assert(store != nullptr);
    uint64_t page_count = store->pages.len / (uint64_t)sizeof(HeapBuf);
    if (page_count == 0 || add_len == 0) {
        return false;
    }
    uint32_t tail_idx = u32_from_u64(page_count - 1);
    const HeapBuf* pages = (const HeapBuf*)store->pages.data;
    const HeapBuf* tail = &pages[tail_idx];
    uint64_t expected_end = ((uint64_t)tail_idx << 32) | tail->len;
    if (end_src_offset != expected_end) {
        return false;
    }
    return tail->cap - tail->len >= add_len;
}

ByteSlice add_store_slice(const AddStore* store, uint64_t src_offset, uint32_t len) {
    assert(store != nullptr);
    if (len == 0) {
        return slice_empty();
    }
    uint32_t page_idx = (uint32_t)(src_offset >> 32);
    uint32_t page_off = (uint32_t)(src_offset & 0xFFFFFFFFU);
    assert((uint64_t)page_idx < store->pages.len / (uint64_t)sizeof(HeapBuf));
    const HeapBuf* pages = (const HeapBuf*)store->pages.data;
    const HeapBuf* page = &pages[page_idx];
    assert((uint64_t)page_off <= page->len);
    assert((uint64_t)len <= page->len - (uint64_t)page_off);
    return slice_from_parts(page->data + page_off, (uint64_t)len);
}
