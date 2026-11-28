#include "lsp/uri.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

static bool is_unreserved(uint8_t ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
        || ch == '-' || ch == '.' || ch == '_' || ch == '~' || ch == '/';
}

[[nodiscard]] ExecStatus lsp_uri_from_path(ByteSlice path, HeapBuf* out) {
    static const uint8_t HEX[] = "0123456789ABCDEF";
    out->len = 0;
    ExecStatus st = heap_buf_append(out, "file://", 7);
    for (uint64_t i = 0; st == STATUS_OK && i < path.len; i += 1U) {
        uint8_t ch = path.ptr[i];
        if (is_unreserved(ch)) {
            st = heap_buf_append(out, &ch, 1);
        } else {
            uint8_t esc[3] = { '%', HEX[ch >> 4], HEX[ch & 0xFU] };
            st = heap_buf_append(out, esc, 3);
        }
    }
    return st;
}

static bool hex_value(uint8_t ch, uint8_t* out) {
    if (ch >= '0' && ch <= '9') {
        *out = u8_from_u32((uint32_t)(ch - '0'));
    } else if (ch >= 'a' && ch <= 'f') {
        *out = u8_from_u32((uint32_t)(ch - 'a' + 10));
    } else if (ch >= 'A' && ch <= 'F') {
        *out = u8_from_u32((uint32_t)(ch - 'A' + 10));
    } else {
        return false;
    }
    return true;
}

static uint8_t uri_next(ByteSlice uri, uint64_t* pos) {
    uint8_t hi = 0;
    uint8_t lo = 0;
    if (uri.ptr[*pos] == '%' && *pos + 2U < uri.len && hex_value(uri.ptr[*pos + 1U], &hi)
        && hex_value(uri.ptr[*pos + 2U], &lo)) {
        *pos += 3U;
        return u8_from_u32(((uint32_t)hi << 4) | lo);
    }
    uint8_t ch = uri.ptr[*pos];
    *pos += 1U;
    return ch;
}

bool lsp_uri_equal(ByteSlice a, ByteSlice b) {
    uint64_t i = 0;
    uint64_t j = 0;
    while (i < a.len && j < b.len) {
        if (uri_next(a, &i) != uri_next(b, &j)) {
            return false;
        }
    }
    return i == a.len && j == b.len;
}

[[nodiscard]] ExecStatus lsp_uri_to_path(ByteSlice uri, HeapBuf* out) {
    ByteSlice scheme = slice_from_cstr("file://");
    out->len = 0;
    if (!slice_starts_with(uri, scheme)) {
        return STATUS_ERR_INVALID;
    }
    uint64_t pos = scheme.len;
    uint64_t host_end = pos;
    while (host_end < uri.len && uri.ptr[host_end] != '/') {
        host_end += 1U;
    }
    ByteSlice host = slice_sub(uri, pos, host_end);
    if (host.len > 0 && !slice_eq(host, slice_from_cstr("localhost"))) {
        return STATUS_ERR_INVALID;
    }
    pos = host_end;
    if (pos >= uri.len) {
        return STATUS_ERR_INVALID;
    }
    while (pos < uri.len) {
        if (uri.ptr[pos] == '%') {
            uint8_t hi = 0;
            uint8_t lo = 0;
            if (pos + 2U >= uri.len || !hex_value(uri.ptr[pos + 1U], &hi)
                || !hex_value(uri.ptr[pos + 2U], &lo)) {
                return STATUS_ERR_INVALID;
            }
        }
        uint8_t ch = uri_next(uri, &pos);
        if (ch == 0) {
            return STATUS_ERR_INVALID;
        }
        ExecStatus st = heap_buf_append(out, &ch, 1);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}
