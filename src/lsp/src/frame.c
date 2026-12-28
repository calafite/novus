/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/frame.h"

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/jsonw.h"

#include <assert.h>
#include <stdint.h>

/**
 * locate the CRLF CRLF header terminator inside head and store its exclusive offset.
 */
static bool find_header_end(ByteSlice head, u64* out_len) {
    for (u64 index = 0; index + 4U <= head.len; index += 1U) {
        if (head.ptr[index] != '\r') {
            continue;
        }
        if (head.ptr[index + 1U] != '\n') {
            continue;
        }
        if (head.ptr[index + 2U] != '\r') {
            continue;
        }
        if (head.ptr[index + 3U] != '\n') {
            continue;
        }
        *out_len = index + 4U;
        return true;
    }
    return false;
}

/**
 * fold an ASCII uppercase letter byte to lowercase.
 */
static u8 ascii_lower(u8 byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return narrow_u8(static_cast(u32, byte) + 32U);
    }
    return byte;
}

/**
 * compare a header name slice case-insensitively against a lowercase literal.
 */
static bool name_is(ByteSlice name, ByteSlice lowered) {
    if (name.len != lowered.len) {
        return false;
    }
    for (u64 index = 0; index < name.len; index += 1U) {
        if (ascii_lower(name.ptr[index]) != lowered.ptr[index]) {
            return false;
        }
    }
    return true;
}

/**
 * return true for an ASCII space or horizontal tab byte.
 */
static bool is_blank(u8 byte) {
    return byte == ' ' || byte == '\t';
}

/**
 * parse an unsigned decimal Content-Length value surrounded by optional horizontal whitespace.
 */
static bool parse_length(ByteSlice value, u64* out) {
    u64 start = 0;
    u64 end = value.len;
    while (start < end && is_blank(value.ptr[start])) {
        start += 1U;
    }
    while (end > start && is_blank(value.ptr[end - 1U])) {
        end -= 1U;
    }
    if (start == end) {
        return false;
    }
    u64 total = 0;
    for (u64 index = start; index < end; index += 1U) {
        u8 byte = value.ptr[index];
        if (byte < '0' || byte > '9') {
            return false;
        }
        u64 digit = static_cast(u64, byte - '0');
        if (total > (UINT64_MAX - digit) / 10U) {
            return false;
        }
        total = (total * 10U) + digit;
    }
    *out = total;
    return true;
}

/**
 * return true when head contains a CRLF line terminator at index.
 */
static bool is_crlf(ByteSlice head, u64 index) {
    return head.ptr[index] == '\r' && head.ptr[index + 1U] == '\n';
}

/**
 * parse all header lines in head and validate that exactly one bounded Content-Length appears.
 */
static LspFrameStatus parse_headers(ByteSlice head, u64* out_len) {
    u64 offset = 0;
    bool have_length = false;
    while (offset < head.len) {
        u64 eol = offset;
        while (eol + 1U < head.len && !is_crlf(head, eol)) {
            eol += 1U;
        }
        ByteSlice line = slice_sub(head, offset, eol);
        offset = eol + 2U;
        if (line.len == 0) {
            break;
        }
        u64 colon = 0;
        if (!slice_find_byte(line, ':', &colon)) {
            return LSP_FRAME_ERR_HEADER;
        }
        if (name_is(slice_take(line, colon), SLICE_LIT("content-length"))) {
            u64 value = 0;
            if (have_length || !parse_length(slice_drop(line, colon + 1U), &value)) {
                return LSP_FRAME_ERR_HEADER;
            }
            if (value > LSP_MESSAGE_MAX) {
                return LSP_FRAME_ERR_TOO_LARGE;
            }
            *out_len = value;
            have_length = true;
        }
    }
    if (have_length) {
        return LSP_FRAME_READY;
    }
    return LSP_FRAME_ERR_HEADER;
}

/**
 * parse one framed LSP message header and check whether the full body is available.
 */
LspFrameStatus lsp_frame_parse(const PageList* in, u64 offset, LspFrame* out) {
    assert(in != nullptr);
    assert(out != nullptr);
    u64 input_len = page_list_length(in);
    assert(offset <= input_len);
    u64 avail = input_len - offset;
    u8 head[LSP_HEADER_MAX];
    u64 take = min_u64(avail, LSP_HEADER_MAX);
    page_list_read(in, offset, head, take);
    u64 head_len = 0;
    if (!find_header_end(slice_from_parts(head, take), &head_len)) {
        if (take >= LSP_HEADER_MAX) {
            return LSP_FRAME_ERR_HEADER;
        }
        return LSP_FRAME_NEED_MORE;
    }
    u64 body_len = 0;
    LspFrameStatus status = parse_headers(slice_from_parts(head, head_len), &body_len);
    if (status != LSP_FRAME_READY) {
        return status;
    }
    if (avail - head_len < body_len) {
        return LSP_FRAME_NEED_MORE;
    }
    *out = (LspFrame){ .body_off = offset + head_len, .body_len = body_len };
    return LSP_FRAME_READY;
}

/**
 * write the Content-Length header for an outgoing message body.
 */
[[nodiscard]] ExecStatus lsp_frame_write_header(PageList* out, u64 body_len) {
    ExecStatus status = jsonw_raw(out, SLICE_LIT("Content-Length: "));
    if (status == STATUS_OK) {
        status = jsonw_u64(out, body_len);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT("\r\n\r\n"));
    }
    return status;
}
