/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-28
 */
#include "core/pages.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

typedef struct {
    u8* data;
    u64 length;
    u64 capacity;
} PageBlock;

struct PageList {
    Allocator allocator;
    ByteBuffer* pages;
    u64 length;
};

/**
 * return the number of allocated page descriptors held by list.
 *
 * @param list non-null page list handle
 * @return count of PageBlock entries stored in the internal index buffer
 */
static u64 page_count(const PageList* list) {
    return byte_buffer_length(list->pages) / static_cast(u64, sizeof(PageBlock));
}

/**
 * copy out the PageBlock descriptor at index without requiring pointer alignment on index storage.
 *
 * @param list non-null page list handle
 * @param index page index strictly less than page_count(list)
 * @return value copy of the requested PageBlock descriptor
 */
static PageBlock load_page(const PageList* list, u64 index) {
    assert(index < page_count(list));
    PageBlock block = { 0 };
    const u8* raw = byte_buffer_data(list->pages);
    core_memcpy(
        &block, raw + index * static_cast(u64, sizeof(block)), static_cast(u64, sizeof(block))
    );
    return block;
}

/**
 * overwrite the PageBlock descriptor at index in the internal index buffer.
 *
 * @param list non-null page list handle
 * @param index page index strictly less than page_count(list)
 * @param block updated PageBlock descriptor to store
 */
static void store_page(PageList* list, u64 index, PageBlock block) {
    assert(index < page_count(list));
    u8* raw = byte_buffer_mutable_data(list->pages);
    core_memcpy(
        raw + index * static_cast(u64, sizeof(block)), &block, static_cast(u64, sizeof(block))
    );
}

/**
 * create an empty append-only page list owned by allocator.
 *
 * pages never move or reallocate, doubling from PAGE_LIST_MIN_PAGE_BYTES to
 * PAGE_LIST_MAX_PAGE_BYTES so small lists remain compact and large lists avoid excessive page
 * counts. leaves out_list set to null on failure.
 *
 * @param allocator valid allocator owning the handle, page index, and page blocks
 * @param out_list non-null output receiving the created page list handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus page_list_create(Allocator allocator, PageList** out_list) {
    if (out_list == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_list = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    void* raw_list = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(PageList)), static_cast(u64, alignof(PageList)),
        &raw_list
    );
    if (status != STATUS_OK) {
        return status;
    }
    PageList* list = static_cast(PageList*, raw_list);
    list->allocator = allocator;
    status = byte_buffer_create(allocator, 0, &list->pages);
    if (status != STATUS_OK) {
        allocator_free(allocator, list, static_cast(u64, sizeof(PageList)));
        return status;
    }
    *out_list = list;
    return STATUS_OK;
}

/**
 * release all stored pages and reset the logical length to zero.
 *
 * safely ignores a null list pointer.
 *
 * @param list target page list handle, or null for a no-op
 */
void page_list_clear(PageList* list) {
    if (list == nullptr) {
        return;
    }
    u64 count = page_count(list);
    for (u64 index = 0; index < count; index += 1U) {
        PageBlock block = load_page(list, index);
        allocator_free(list->allocator, block.data, block.capacity);
    }
    byte_buffer_clear(list->pages);
    list->length = 0;
}

/**
 * release all page storage, the page index, and the PageList handle itself.
 *
 * safely ignores a null list pointer.
 *
 * @param list handle to destroy, or null for a no-op
 */
void page_list_destroy(PageList* list) {
    if (list == nullptr) {
        return;
    }
    page_list_clear(list);
    byte_buffer_destroy(list->pages);
    Allocator allocator = list->allocator;
    allocator_free(allocator, list, static_cast(u64, sizeof(PageList)));
}

/**
 * compute the byte capacity to allocate for the next page in list.
 *
 * @param list non-null page list handle
 * @return page size clamped between PAGE_LIST_MIN_PAGE_BYTES and PAGE_LIST_MAX_PAGE_BYTES
 */
static u64 next_page_bytes(const PageList* list) {
    u64 count = page_count(list);
    u64 bytes = PAGE_LIST_MIN_PAGE_BYTES;
    for (u64 index = 0; index < count && bytes < PAGE_LIST_MAX_PAGE_BYTES; index += 1U) {
        bytes *= 2U;
    }
    return bytes;
}

/**
 * allocate a new empty page block and append its descriptor to the internal index.
 *
 * @param list non-null page list handle
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM on allocation failure
 */
static ExecStatus push_page(PageList* list) {
    u64 capacity = next_page_bytes(list);
    void* raw_data = nullptr;
    ExecStatus status = allocator_alloc(list->allocator, capacity, 1U, &raw_data);
    if (status != STATUS_OK) {
        return status;
    }
    PageBlock block = { .data = static_cast(u8*, raw_data), .length = 0, .capacity = capacity };
    status = byte_buffer_append(
        list->pages,
        slice_from_parts(reinterpret_cast(const u8*, &block), static_cast(u64, sizeof(block)))
    );
    if (status != STATUS_OK) {
        allocator_free(list->allocator, raw_data, capacity);
    }
    return status;
}

/**
 * expose at least one writable byte at the tail of the list for direct filling.
 *
 * allocates a new page when no tail space remains. callers commit written bytes with
 * page_list_commit.
 *
 * @param list target page list handle
 * @param out_room non-null output slice describing the writable tail space
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null arguments, or
 * STATUS_ERR_OOM when allocating a new page fails
 */
[[nodiscard]] ExecStatus page_list_tail(PageList* list, MutByteSlice* out_room) {
    if (list == nullptr || out_room == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u64 count = page_count(list);
    PageBlock last = { 0 };
    if (count > 0) {
        last = load_page(list, count - 1U);
    }
    if (count == 0 || last.length >= last.capacity) {
        ExecStatus status = push_page(list);
        if (status != STATUS_OK) {
            return status;
        }
        last = load_page(list, count);
    }
    *out_room = (MutByteSlice){
        .ptr = last.data + last.length,
        .len = last.capacity - last.length,
    };
    return STATUS_OK;
}

/**
 * record count bytes previously written into the slice returned by page_list_tail.
 *
 * asserts that list is non-null, at least one page exists, and count fits in the current tail page.
 *
 * @param list target page list handle
 * @param count number of bytes committed to the tail page
 */
void page_list_commit(PageList* list, u64 count) {
    assert(list != nullptr);
    u64 pages = page_count(list);
    assert(pages > 0);
    PageBlock last = load_page(list, pages - 1U);
    assert(count <= last.capacity - last.length);
    last.length += count;
    store_page(list, pages - 1U, last);
    list->length += count;
}

/**
 * append all bytes from data to the end of the page list.
 *
 * allocates additional pages as needed without moving previously stored bytes.
 *
 * @param list target page list handle
 * @param data byte slice to append
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null list or null
 * non-empty data, or STATUS_ERR_OOM when allocating a new page fails
 */
[[nodiscard]] ExecStatus page_list_append(PageList* list, ByteSlice data) {
    bool null_data = data.ptr == nullptr && data.len > 0;
    if (list == nullptr || null_data) {
        return STATUS_ERR_INVALID;
    }
    u64 offset = 0;
    while (offset < data.len) {
        MutByteSlice room = { 0 };
        ExecStatus status = page_list_tail(list, &room);
        if (status != STATUS_OK) {
            return status;
        }
        u64 take = min_u64(room.len, data.len - offset);
        core_memcpy(room.ptr, data.ptr + offset, take);
        page_list_commit(list, take);
        offset += take;
    }
    return STATUS_OK;
}

/**
 * append the entire contents of the page list contiguously to dest.
 *
 * @param list source page list handle
 * @param dest non-null destination ByteBuffer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null arguments,
 * STATUS_ERR_OVERFLOW on length overflow, or STATUS_ERR_OOM when destination growth fails
 */
[[nodiscard]] ExecStatus page_list_flatten(const PageList* list, ByteBuffer* dest) {
    if (list == nullptr || dest == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u64 dest_len = byte_buffer_length(dest);
    if (dest_len > UINT64_MAX - list->length) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus status = byte_buffer_reserve(dest, dest_len + list->length);
    u64 count = page_count(list);
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        PageBlock block = load_page(list, index);
        status = byte_buffer_append(dest, slice_from_parts(block.data, block.length));
    }
    return status;
}

/**
 * return the longest contiguous run of stored bytes starting at offset.
 *
 * returns an empty slice when list is null or offset is at or past the end.
 *
 * @param list source page list handle, or null
 * @param offset byte offset from the start of the list
 * @return contiguous slice starting at offset, or an empty slice past the end
 */
[[nodiscard]] ByteSlice page_list_chunk(const PageList* list, u64 offset) {
    if (list == nullptr) {
        return slice_empty();
    }
    u64 base = 0;
    u64 count = page_count(list);
    for (u64 index = 0; index < count; index += 1U) {
        PageBlock block = load_page(list, index);
        if (offset < base + block.length) {
            u64 inner = offset - base;
            return slice_from_parts(block.data + inner, block.length - inner);
        }
        base += block.length;
    }
    return slice_empty();
}

/**
 * copy length bytes starting at offset from the page list into dest.
 *
 * asserts that list is non-null and the requested range lies within the stored length.
 *
 * @param list source page list handle
 * @param offset inclusive starting byte offset
 * @param dest destination buffer receiving length bytes
 * @param length number of bytes to copy
 */
void page_list_read(const PageList* list, u64 offset, u8* dest, u64 length) {
    assert(list != nullptr);
    assert(offset <= list->length && length <= list->length - offset);
    u64 done = 0;
    while (done < length) {
        ByteSlice chunk = page_list_chunk(list, offset + done);
        assert(chunk.len > 0);
        u64 take = min_u64(chunk.len, length - done);
        core_memcpy(dest + done, chunk.ptr, take);
        done += take;
    }
}

/**
 * return the total number of bytes stored in the page list.
 *
 * @param list target page list handle, or null
 * @return total stored byte length, or zero when list is null
 */
[[nodiscard]] u64 page_list_length(const PageList* list) {
    if (list == nullptr) {
        return 0;
    }
    return list->length;
}
