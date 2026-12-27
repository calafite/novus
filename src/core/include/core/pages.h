/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint64_t PAGE_LIST_MIN_PAGE_BYTES = 256;
constexpr uint64_t PAGE_LIST_MAX_PAGE_BYTES = 65536;

typedef struct PageList PageList;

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
[[nodiscard]] ExecStatus page_list_create(Allocator allocator, PageList** out_list);

/**
 * release all page storage, the page index, and the PageList handle itself.
 *
 * safely ignores a null list pointer.
 *
 * @param list handle to destroy, or null for a no-op
 */
void page_list_destroy(PageList* list);

/**
 * release all stored pages and reset the logical length to zero.
 *
 * safely ignores a null list pointer.
 *
 * @param list target page list handle, or null for a no-op
 */
void page_list_clear(PageList* list);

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
[[nodiscard]] ExecStatus page_list_tail(PageList* list, MutByteSlice* out_room);

/**
 * record count bytes previously written into the slice returned by page_list_tail.
 *
 * asserts that list is non-null, at least one page exists, and count fits in the current tail page.
 *
 * @param list target page list handle
 * @param count number of bytes committed to the tail page
 */
void page_list_commit(PageList* list, uint64_t count);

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
[[nodiscard]] ExecStatus page_list_append(PageList* list, ByteSlice data);

/**
 * append the entire contents of the page list contiguously to dest.
 *
 * @param list source page list handle
 * @param dest non-null destination HeapBuf
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null arguments,
 * STATUS_ERR_OVERFLOW on length overflow, or STATUS_ERR_OOM when destination growth fails
 */
[[nodiscard]] ExecStatus page_list_flatten(const PageList* list, HeapBuf* dest);

/**
 * return the longest contiguous run of stored bytes starting at offset.
 *
 * returns an empty slice when list is null or offset is at or past the end.
 *
 * @param list source page list handle, or null
 * @param offset byte offset from the start of the list
 * @return contiguous slice starting at offset, or an empty slice past the end
 */
[[nodiscard]] ByteSlice page_list_chunk(const PageList* list, uint64_t offset);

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
void page_list_read(const PageList* list, uint64_t offset, uint8_t* dest, uint64_t length);

/**
 * return the total number of bytes stored in the page list.
 *
 * @param list target page list handle, or null
 * @return total stored byte length, or zero when list is null
 */
[[nodiscard]] uint64_t page_list_length(const PageList* list);
