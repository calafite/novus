/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint64_t PAGE_LIST_MIN_PAGE_BYTES = 256;
constexpr uint64_t PAGE_LIST_MAX_PAGE_BYTES = 65536;

/*
 * Append-only byte accumulator made of pages that never move or reallocate, so growth costs O(1)
 * amortized per byte and never copies what was already stored. Page sizes double from the
 * minimum to the maximum, which keeps many tiny lists cheap and a huge one in large pages. The
 * zero value is an empty list.
 */
typedef struct {
    HeapBuf pages;
    uint64_t len;
} PageList;

void page_list_init(PageList* list);
void page_list_destroy(PageList* list);
void page_list_clear(PageList* list);

/*
 * Exposes writable room of at least one byte at the end of the list, so a reader can fill it
 * directly; page_list_commit then records how many of those bytes were written.
 */
[[nodiscard]] ExecStatus page_list_tail(PageList* list, MutByteSlice* out_room);
void page_list_commit(PageList* list, uint64_t count);

[[nodiscard]] ExecStatus page_list_append(PageList* list, ByteSlice data);

/* Appends the whole content of the list to dst contiguously. */
[[nodiscard]] ExecStatus page_list_flatten(const PageList* list, HeapBuf* dst);

/* The longest contiguous run of stored bytes starting at off; empty at or past the end. */
ByteSlice page_list_chunk(const PageList* list, uint64_t off);

/* Copies len bytes starting at off, which must lie within the list, to dst. */
void page_list_read(const PageList* list, uint64_t off, uint8_t* dst, uint64_t len);
