/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-27
 */
#include "core/mem.h"

#include "core/types.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

constexpr uint64_t HEAP_BUF_INITIAL_CAP = 64;

static ExecStatus read_fd_into_heap(int32_t fd, uint64_t size, uint8_t** out_buf) {
    if (size > (uint64_t)SIZE_MAX || size > (uint64_t)INT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint8_t* buf = malloc((size_t)size);
    if (buf == nullptr) {
        return STATUS_ERR_OOM;
    }
    uint64_t total = 0;
    while (total < size) {
        int64_t n = (int64_t)pread((int)fd, buf + total, (size_t)(size - total), (off_t)total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            free(buf);
            return STATUS_ERR_IO;
        }
        total += (uint64_t)n;
    }
    *out_buf = buf;
    return STATUS_OK;
}

[[nodiscard]] void* core_alloc(uint64_t len) {
    if (len > (uint64_t)SIZE_MAX) {
        return nullptr;
    }
    return malloc((size_t)len);
}

[[nodiscard]] void* core_calloc(uint64_t count, uint64_t size) {
    if (count > (uint64_t)SIZE_MAX || size > (uint64_t)SIZE_MAX) {
        return nullptr;
    }
    return calloc((size_t)count, (size_t)size);
}

[[nodiscard]] void* core_realloc(void* ptr, uint64_t len) {
    if (len > (uint64_t)SIZE_MAX) {
        return nullptr;
    }
    return realloc(ptr, (size_t)len);
}

void core_free(void* ptr) {
    free(ptr);
}

void core_memcpy(void* dst, const void* src, uint64_t len) {
    if (len == 0) {
        return;
    }
    assert(dst != nullptr && src != nullptr);
    assert(len <= (uint64_t)SIZE_MAX);
    memcpy(dst, src, (size_t)len);
}

void core_memmove(void* dst, const void* src, uint64_t len) {
    if (len == 0) {
        return;
    }
    assert(dst != nullptr && src != nullptr);
    assert(len <= (uint64_t)SIZE_MAX);
    memmove(dst, src, (size_t)len);
}

void core_memset(void* dst, uint8_t val, uint64_t len) {
    if (len == 0) {
        return;
    }
    assert(dst != nullptr);
    assert(len <= (uint64_t)SIZE_MAX);
    memset(dst, (int)val, (size_t)len);
}

void heap_buf_init(HeapBuf* buf) {
    assert(buf != nullptr);
    *buf = (HeapBuf){ 0 };
}

[[nodiscard]] ExecStatus heap_buf_reserve(HeapBuf* buf, uint64_t needed_cap) {
    assert(buf != nullptr);
    if (needed_cap <= buf->cap) {
        return STATUS_OK;
    }
    if (needed_cap > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t new_cap = buf->cap == 0 ? HEAP_BUF_INITIAL_CAP : buf->cap;
    if (new_cap < needed_cap) {
        if (buf->cap > (uint64_t)SIZE_MAX / 2) {
            new_cap = needed_cap;
        } else {
            uint64_t doubled = buf->cap == 0 ? HEAP_BUF_INITIAL_CAP : buf->cap * 2;
            new_cap = max_u64(needed_cap, doubled);
        }
    }
    uint8_t* next = realloc(buf->data, (size_t)new_cap);
    if (next == nullptr) {
        return STATUS_ERR_OOM;
    }
    buf->data = next;
    buf->cap = new_cap;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus heap_buf_resize(HeapBuf* buf, uint64_t new_len) {
    assert(buf != nullptr);
    if (new_len > buf->cap) {
        ExecStatus st = heap_buf_reserve(buf, new_len);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (new_len > buf->len && buf->data != nullptr) {
        memset(buf->data + buf->len, 0, (size_t)(new_len - buf->len));
    }
    buf->len = new_len;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus heap_buf_append(HeapBuf* buf, const void* data, uint64_t len) {
    assert(buf != nullptr);
    if (len == 0) {
        return STATUS_OK;
    }
    assert(data != nullptr);
    if (buf->len > UINT64_MAX - len) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = heap_buf_reserve(buf, buf->len + len);
    if (st != STATUS_OK) {
        return st;
    }
    assert(len <= (uint64_t)SIZE_MAX);
    memcpy(buf->data + buf->len, data, (size_t)len);
    buf->len += len;
    return STATUS_OK;
}

void heap_buf_destroy(HeapBuf* buf) {
    assert(buf != nullptr);
    free(buf->data);
    *buf = (HeapBuf){ 0 };
}

[[nodiscard]] ExecStatus mapped_buf_load_fd(
    MappedBuf* mb,
    int32_t fd,
    uint64_t size,
    uint64_t mmap_threshold
) {
    assert(mb != nullptr);
    *mb = (MappedBuf){ 0 };
    if (size == 0) {
        return STATUS_OK;
    }
    if (size > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    if (size >= mmap_threshold) {
        void* mapped = mmap(nullptr, (size_t)size, PROT_READ, MAP_PRIVATE, (int)fd, 0);
        if (mapped != MAP_FAILED) {
            *mb = (MappedBuf){
                .data = (const uint8_t*)mapped,
                .len = size,
                .is_mapped = true,
            };
            return STATUS_OK;
        }
    }
    uint8_t* heap_data = nullptr;
    ExecStatus st = read_fd_into_heap(fd, size, &heap_data);
    if (st != STATUS_OK) {
        return st;
    }
    *mb = (MappedBuf){
        .data = heap_data,
        .len = size,
        .is_mapped = false,
    };
    return STATUS_OK;
}

[[nodiscard]] ExecStatus mapped_buf_from_slice(MappedBuf* mb, ByteSlice src) {
    assert(mb != nullptr);
    assert(src.ptr != nullptr || src.len == 0);
    *mb = (MappedBuf){ 0 };
    if (src.len == 0) {
        return STATUS_OK;
    }
    if (src.len > (uint64_t)SIZE_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint8_t* buf = malloc((size_t)src.len);
    if (buf == nullptr) {
        return STATUS_ERR_OOM;
    }
    memcpy(buf, src.ptr, (size_t)src.len);
    *mb = (MappedBuf){
        .data = buf,
        .len = src.len,
        .is_mapped = false,
    };
    return STATUS_OK;
}

[[nodiscard]] ExecStatus mapped_buf_promote_to_heap(MappedBuf* mb) {
    assert(mb != nullptr);
    if (!mb->is_mapped) {
        return STATUS_OK;
    }
    if (mb->len == 0 || mb->data == nullptr) {
        mb->is_mapped = false;
        return STATUS_OK;
    }
    assert(mb->len <= (uint64_t)SIZE_MAX);
    uint8_t* copy = malloc((size_t)mb->len);
    if (copy == nullptr) {
        return STATUS_ERR_OOM;
    }
    memcpy(copy, mb->data, (size_t)mb->len);
    munmap((void*)(uintptr_t)mb->data, (size_t)mb->len);
    mb->data = copy;
    mb->is_mapped = false;
    return STATUS_OK;
}

void mapped_buf_destroy(MappedBuf* mb) {
    assert(mb != nullptr);
    if (mb->data != nullptr && mb->len > 0) {
        assert(mb->len <= (uint64_t)SIZE_MAX);
        if (mb->is_mapped) {
            munmap((void*)(uintptr_t)mb->data, (size_t)mb->len);
        } else {
            free((void*)(uintptr_t)mb->data);
        }
    }
    *mb = (MappedBuf){ 0 };
}
