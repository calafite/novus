/*
 * author: Walter Linhares
 * created: 2026-11-18
 * modified: 2026-12-27
 */
#include "core/pages.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

static uint64_t page_count(const PageList* list) {
    return list->pages.len / (uint64_t)sizeof(HeapBuf);
}

static HeapBuf* page_at(const PageList* list, uint64_t index) {
    assert(index < page_count(list));
    return &((HeapBuf*)list->pages.data)[index];
}

void page_list_init(PageList* list) {
    assert(list != nullptr);
    *list = (PageList){ 0 };
}

void page_list_clear(PageList* list) {
    assert(list != nullptr);
    uint64_t count = page_count(list);
    for (uint64_t i = 0; i < count; i += 1U) {
        heap_buf_destroy(page_at(list, i));
    }
    list->pages.len = 0;
    list->len = 0;
}

void page_list_destroy(PageList* list) {
    assert(list != nullptr);
    page_list_clear(list);
    heap_buf_destroy(&list->pages);
}

static uint64_t next_page_bytes(const PageList* list) {
    uint64_t count = page_count(list);
    uint64_t bytes = PAGE_LIST_MIN_PAGE_BYTES;
    for (uint64_t i = 0; i < count && bytes < PAGE_LIST_MAX_PAGE_BYTES; i += 1U) {
        bytes *= 2U;
    }
    return bytes;
}

static ExecStatus push_page(PageList* list) {
    HeapBuf page = { 0 };
    heap_buf_init(&page);
    ExecStatus st = heap_buf_reserve(&page, next_page_bytes(list));
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(&list->pages, &page, (uint64_t)sizeof(page));
    if (st != STATUS_OK) {
        heap_buf_destroy(&page);
    }
    return st;
}

[[nodiscard]] ExecStatus page_list_tail(PageList* list, MutByteSlice* out_room) {
    assert(list != nullptr);
    assert(out_room != nullptr);
    uint64_t count = page_count(list);
    if (count == 0 || page_at(list, count - 1U)->len >= page_at(list, count - 1U)->cap) {
        ExecStatus st = push_page(list);
        if (st != STATUS_OK) {
            return st;
        }
        count += 1U;
    }
    HeapBuf* last = page_at(list, count - 1U);
    *out_room = (MutByteSlice){ .ptr = last->data + last->len, .len = last->cap - last->len };
    return STATUS_OK;
}

void page_list_commit(PageList* list, uint64_t count) {
    assert(list != nullptr);
    uint64_t pages = page_count(list);
    assert(pages > 0);
    HeapBuf* last = page_at(list, pages - 1U);
    assert(count <= last->cap - last->len);
    last->len += count;
    list->len += count;
}

[[nodiscard]] ExecStatus page_list_append(PageList* list, ByteSlice data) {
    assert(list != nullptr);
    uint64_t off = 0;
    while (off < data.len) {
        MutByteSlice room = { 0 };
        ExecStatus st = page_list_tail(list, &room);
        if (st != STATUS_OK) {
            return st;
        }
        uint64_t take = min_u64(room.len, data.len - off);
        core_memcpy(room.ptr, data.ptr + off, take);
        page_list_commit(list, take);
        off += take;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus page_list_flatten(const PageList* list, HeapBuf* dst) {
    assert(list != nullptr);
    assert(dst != nullptr);
    ExecStatus st = heap_buf_reserve(dst, dst->len + list->len);
    uint64_t count = page_count(list);
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        const HeapBuf* page = page_at(list, i);
        st = heap_buf_append(dst, page->data, page->len);
    }
    return st;
}

ByteSlice page_list_chunk(const PageList* list, uint64_t off) {
    assert(list != nullptr);
    uint64_t base = 0;
    uint64_t count = page_count(list);
    for (uint64_t i = 0; i < count; i += 1U) {
        const HeapBuf* page = page_at(list, i);
        if (off < base + page->len) {
            return slice_from_parts(page->data + (off - base), page->len - (off - base));
        }
        base += page->len;
    }
    return slice_empty();
}

void page_list_read(const PageList* list, uint64_t off, uint8_t* dst, uint64_t len) {
    assert(list != nullptr);
    assert(off <= list->len && len <= list->len - off);
    uint64_t done = 0;
    while (done < len) {
        ByteSlice chunk = page_list_chunk(list, off + done);
        assert(chunk.len > 0);
        uint64_t take = min_u64(chunk.len, len - done);
        core_memcpy(dst + done, chunk.ptr, take);
        done += take;
    }
}
