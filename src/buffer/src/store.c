/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-27
 */
#include "store_internal.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

/**
 * initialize an original store to the empty state.
 *
 * @param store original store to initialize
 */
void orig_store_init_empty(OrigStore* store) {
    assert(store != nullptr);
    *store = (OrigStore){ 0 };
}

/**
 * replace an original store backing with bytes loaded or mapped from a file descriptor.
 *
 * @param store original store to populate
 * @param descriptor open readable file descriptor
 * @param size byte length of the file
 * @param mmap_threshold size threshold at or above which the file is mapped
 * @return execution status indicating success or load failure
 */
[[nodiscard]] ExecStatus orig_store_load_fd(
    OrigStore* store,
    i32 descriptor,
    u64 size,
    u64 mmap_threshold
) {
    assert(store != nullptr);
    orig_store_destroy(store);
    return mapped_buffer_load_descriptor(
        allocator_heap(), descriptor, size, mmap_threshold, &store->backing
    );
}

/**
 * replace an original store backing with a heap copy of a byte slice.
 *
 * @param store original store to populate
 * @param source source byte slice to copy
 * @return execution status indicating success or allocation failure
 */
[[nodiscard]] ExecStatus orig_store_from_slice(OrigStore* store, ByteSlice source) {
    assert(store != nullptr);
    orig_store_destroy(store);
    return mapped_buffer_from_slice(allocator_heap(), source, &store->backing);
}

/**
 * promote a mapped original store backing to private heap memory.
 *
 * @param store original store to promote
 * @return execution status indicating success or copy failure
 */
[[nodiscard]] ExecStatus orig_store_promote_to_heap(OrigStore* store) {
    assert(store != nullptr);
    if (store->backing == nullptr) {
        return STATUS_OK;
    }
    return mapped_buffer_promote(store->backing);
}

/**
 * return a byte slice viewing a subrange of an original store.
 *
 * @param store original store to view
 * @param offset starting byte offset within the backing store
 * @param length number of bytes to view
 * @return immutable byte slice referencing the requested range
 */
ByteSlice orig_store_slice(const OrigStore* store, u64 offset, u32 length) {
    assert(store != nullptr);
    if (length == 0) {
        return slice_empty();
    }
    ByteSlice data = mapped_buffer_slice(store->backing);
    assert(offset <= data.len);
    assert(static_cast(u64, length) <= data.len - offset);
    return slice_from_parts(data.ptr + offset, static_cast(u64, length));
}

/**
 * release resources owned by an original store.
 *
 * @param store original store to destroy
 */
void orig_store_destroy(OrigStore* store) {
    assert(store != nullptr);
    mapped_buffer_destroy(store->backing);
    store->backing = nullptr;
}

/**
 * initialize an append-only add store to the empty state.
 *
 * @param store add store to initialize
 */
void add_store_init(AddStore* store) {
    assert(store != nullptr);
    heap_buf_init(&store->pages);
}

/**
 * release all backing pages owned by an add store.
 *
 * @param store add store to destroy
 */
void add_store_destroy(AddStore* store) {
    assert(store != nullptr);
    u64 page_count = store->pages.len / static_cast(u64, sizeof(HeapBuf));
    HeapBuf* pages = reinterpret_cast(HeapBuf*, store->pages.data);
    for (u64 index = 0; index < page_count; index += 1) {
        heap_buf_destroy(&pages[index]);
    }
    heap_buf_destroy(&store->pages);
}

/**
 * append bytes to an add store and return their packed source offset.
 *
 * @param store add store receiving the bytes
 * @param data byte slice to append
 * @param out_src_offset output receiving the packed page index and offset
 * @return execution status indicating success, overflow, or allocation failure
 */
[[nodiscard]] ExecStatus add_store_append(AddStore* store, ByteSlice data, u64* out_src_offset) {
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
    u64 page_count = store->pages.len / static_cast(u64, sizeof(HeapBuf));
    if (page_count > 0) {
        HeapBuf* pages = reinterpret_cast(HeapBuf*, store->pages.data);
        HeapBuf* tail = &pages[page_count - 1];
        if (tail->cap - tail->len >= data.len && tail->len <= UINT32_MAX - data.len) {
            u32 page_idx = u32_from_u64(page_count - 1);
            u32 page_off = u32_from_u64(tail->len);
            core_memcpy(tail->data + tail->len, data.ptr, data.len);
            tail->len += data.len;
            *out_src_offset = (static_cast(u64, page_idx) << 32) | static_cast(u64, page_off);
            return STATUS_OK;
        }
    }
    if (page_count >= UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 page_cap = max_u64(static_cast(u64, PIECE_MAX_BYTES), data.len);
    HeapBuf new_page = { 0 };
    heap_buf_init(&new_page);
    ExecStatus status = heap_buf_reserve(&new_page, page_cap);
    if (status != STATUS_OK) {
        return status;
    }
    core_memcpy(new_page.data, data.ptr, data.len);
    new_page.len = data.len;
    status = heap_buf_append(&store->pages, &new_page, static_cast(u64, sizeof(HeapBuf)));
    if (status != STATUS_OK) {
        heap_buf_destroy(&new_page);
        return status;
    }
    u32 new_idx = u32_from_u64(page_count);
    *out_src_offset = static_cast(u64, new_idx) << 32;
    return STATUS_OK;
}

/**
 * report whether additional bytes can coalesce contiguously at the tail of an add store.
 *
 * @param store add store to inspect
 * @param end_src_offset packed source offset of the prior piece end
 * @param add_len number of bytes to append
 * @return true when add_len fits immediately after end_src_offset in the tail page
 */
bool add_store_can_coalesce(const AddStore* store, u64 end_src_offset, u64 add_len) {
    assert(store != nullptr);
    u64 page_count = store->pages.len / static_cast(u64, sizeof(HeapBuf));
    if (page_count == 0 || add_len == 0) {
        return false;
    }
    u32 tail_idx = u32_from_u64(page_count - 1);
    const HeapBuf* pages = reinterpret_cast(const HeapBuf*, store->pages.data);
    const HeapBuf* tail = &pages[tail_idx];
    u64 expected_end = (static_cast(u64, tail_idx) << 32) | tail->len;
    if (end_src_offset != expected_end) {
        return false;
    }
    return tail->cap - tail->len >= add_len;
}

/**
 * return a byte slice viewing a subrange of an add store.
 *
 * @param store add store to view
 * @param src_offset packed page index and byte offset within that page
 * @param length number of bytes to view
 * @return immutable byte slice referencing the requested range
 */
ByteSlice add_store_slice(const AddStore* store, u64 src_offset, u32 length) {
    assert(store != nullptr);
    if (length == 0) {
        return slice_empty();
    }
    u32 page_idx = static_cast(u32, src_offset >> 32);
    u32 page_off = static_cast(u32, src_offset & 0xFFFFFFFFU);
    assert(static_cast(u64, page_idx) < store->pages.len / static_cast(u64, sizeof(HeapBuf)));
    const HeapBuf* pages = reinterpret_cast(const HeapBuf*, store->pages.data);
    const HeapBuf* page = &pages[page_idx];
    assert(static_cast(u64, page_off) <= page->len);
    assert(static_cast(u64, length) <= page->len - static_cast(u64, page_off));
    return slice_from_parts(page->data + page_off, static_cast(u64, length));
}
