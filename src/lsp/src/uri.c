/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "lsp/uri.h"

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * return true when byte is allowed unescaped inside a file URI path segment.
 */
static bool is_unreserved(u8 byte) {
    if (byte >= 'a' && byte <= 'z') {
        return true;
    }
    if (byte >= 'A' && byte <= 'Z') {
        return true;
    }
    if (byte >= '0' && byte <= '9') {
        return true;
    }
    switch (byte) {
    case '-':
    case '.':
    case '_':
    case '~':
    case '/':
        return true;
    default:
        return false;
    }
}

/**
 * format path as a file URI, percent-encoding reserved and non-ASCII bytes.
 */
[[nodiscard]] ExecStatus lsp_uri_from_path(ByteSlice path, ByteBuffer* out) {
    static const u8 HEX[] = "0123456789ABCDEF";
    byte_buffer_clear(out);
    ExecStatus status = byte_buffer_append(out, SLICE_LIT("file://"));
    for (u64 index = 0; status == STATUS_OK && index < path.len; index += 1U) {
        u8 byte = path.ptr[index];
        if (is_unreserved(byte)) {
            status = byte_buffer_append(out, slice_from_parts(&byte, 1));
        } else {
            u8 escaped[3] = { '%', HEX[byte >> 4], HEX[byte & 0xFU] };
            status = byte_buffer_append(out, slice_from_parts(escaped, 3));
        }
    }
    return status;
}

/**
 * decode one ASCII hexadecimal digit byte into out.
 */
static bool hex_value(u8 byte, u8* out) {
    if (byte >= '0' && byte <= '9') {
        *out = narrow_u8(static_cast(u32, byte - '0'));
        return true;
    }
    if (byte >= 'a' && byte <= 'f') {
        *out = narrow_u8(static_cast(u32, byte - 'a' + 10));
        return true;
    }
    if (byte >= 'A' && byte <= 'F') {
        *out = narrow_u8(static_cast(u32, byte - 'A' + 10));
        return true;
    }
    return false;
}

/**
 * decode a percent-escaped triplet at offset into out when valid.
 */
static bool read_escape(ByteSlice uri, u64 offset, u8* out) {
    if (uri.ptr[offset] != '%' || offset + 2U >= uri.len) {
        return false;
    }
    u8 high = 0;
    u8 low = 0;
    if (!hex_value(uri.ptr[offset + 1U], &high)) {
        return false;
    }
    if (!hex_value(uri.ptr[offset + 2U], &low)) {
        return false;
    }
    *out = narrow_u8((static_cast(u32, high) << 4) | static_cast(u32, low));
    return true;
}

/**
 * return the next logical byte from uri, decoding a valid percent escape when present.
 */
static u8 uri_next(ByteSlice uri, u64* offset) {
    u8 decoded = 0;
    if (read_escape(uri, *offset, &decoded)) {
        *offset += 3U;
        return decoded;
    }
    u8 byte = uri.ptr[*offset];
    *offset += 1U;
    return byte;
}

/**
 * compare two URIs after decoding valid percent-encoded bytes on the fly.
 */
bool lsp_uri_equal(ByteSlice first, ByteSlice second) {
    u64 left = 0;
    u64 right = 0;
    while (left < first.len && right < second.len) {
        if (uri_next(first, &left) != uri_next(second, &right)) {
            return false;
        }
    }
    return left == first.len && right == second.len;
}

/**
 * parse a file URI and write its decoded absolute path into out.
 */
[[nodiscard]] ExecStatus lsp_uri_to_path(ByteSlice uri, ByteBuffer* out) {
    ByteSlice scheme = SLICE_LIT("file://");
    byte_buffer_clear(out);
    if (!slice_starts_with(uri, scheme)) {
        return STATUS_ERR_INVALID;
    }
    u64 offset = scheme.len;
    u64 host_end = offset;
    while (host_end < uri.len && uri.ptr[host_end] != '/') {
        host_end += 1U;
    }
    ByteSlice host = slice_sub(uri, offset, host_end);
    if (host.len > 0 && !slice_eq(host, SLICE_LIT("localhost"))) {
        return STATUS_ERR_INVALID;
    }
    offset = host_end;
    if (offset >= uri.len) {
        return STATUS_ERR_INVALID;
    }
    while (offset < uri.len) {
        u8 byte = 0;
        if (uri.ptr[offset] == '%') {
            if (!read_escape(uri, offset, &byte)) {
                return STATUS_ERR_INVALID;
            }
            offset += 3U;
        } else {
            byte = uri.ptr[offset];
            offset += 1U;
        }
        if (byte == 0) {
            return STATUS_ERR_INVALID;
        }
        ExecStatus status = byte_buffer_append(out, slice_from_parts(&byte, 1));
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}
