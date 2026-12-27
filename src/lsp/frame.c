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

#include <stdint.h>

static bool find_header_end(ByteSlice head, uint64_t* out_len) {
    for (uint64_t i = 0; i + 4U <= head.len; i += 1U) {
        if (head.ptr[i] == '\r' && head.ptr[i + 1U] == '\n' && head.ptr[i + 2U] == '\r'
            && head.ptr[i + 3U] == '\n') {
            *out_len = i + 4U;
            return true;
        }
    }
    return false;
}

static uint8_t lower(uint8_t ch) {
    return ch >= 'A' && ch <= 'Z' ? u8_from_u32((uint32_t)ch + 32U) : ch;
}

static bool name_is(ByteSlice name, const char* lowered) {
    ByteSlice want = slice_from_cstr(lowered);
    if (name.len != want.len) {
        return false;
    }
    for (uint64_t i = 0; i < name.len; i += 1U) {
        if (lower(name.ptr[i]) != want.ptr[i]) {
            return false;
        }
    }
    return true;
}

static bool parse_length(ByteSlice value, uint64_t* out) {
    uint64_t start = 0;
    uint64_t end = value.len;
    while (start < end && (value.ptr[start] == ' ' || value.ptr[start] == '\t')) {
        start += 1U;
    }
    while (end > start && (value.ptr[end - 1U] == ' ' || value.ptr[end - 1U] == '\t')) {
        end -= 1U;
    }
    if (start == end) {
        return false;
    }
    uint64_t total = 0;
    for (uint64_t i = start; i < end; i += 1U) {
        uint8_t ch = value.ptr[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(ch - '0');
        if (total > (UINT64_MAX - digit) / 10U) {
            return false;
        }
        total = total * 10U + digit;
    }
    *out = total;
    return true;
}

static LspFrameStatus parse_headers(ByteSlice head, uint64_t* out_len) {
    uint64_t pos = 0;
    bool have_length = false;
    while (pos < head.len) {
        uint64_t eol = pos;
        while (eol + 1U < head.len && !(head.ptr[eol] == '\r' && head.ptr[eol + 1U] == '\n')) {
            eol += 1U;
        }
        ByteSlice line = slice_sub(head, pos, eol);
        pos = eol + 2U;
        if (line.len == 0) {
            break;
        }
        uint64_t colon = 0;
        if (!slice_find_byte(line, ':', &colon)) {
            return LSP_FRAME_ERR_HEADER;
        }
        if (name_is(slice_take(line, colon), "content-length")) {
            uint64_t value = 0;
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
    return have_length ? LSP_FRAME_READY : LSP_FRAME_ERR_HEADER;
}

LspFrameStatus lsp_frame_parse(const PageList* in, uint64_t off, LspFrame* out) {
    assert(in != nullptr);
    assert(out != nullptr);
    uint64_t in_len = page_list_length(in);
    assert(off <= in_len);
    uint64_t avail = in_len - off;
    uint8_t head[LSP_HEADER_MAX];
    uint64_t take = min_u64(avail, LSP_HEADER_MAX);
    page_list_read(in, off, head, take);
    uint64_t head_len = 0;
    if (!find_header_end(slice_from_parts(head, take), &head_len)) {
        return take >= LSP_HEADER_MAX ? LSP_FRAME_ERR_HEADER : LSP_FRAME_NEED_MORE;
    }
    uint64_t body_len = 0;
    LspFrameStatus st = parse_headers(slice_from_parts(head, head_len), &body_len);
    if (st != LSP_FRAME_READY) {
        return st;
    }
    if (avail - head_len < body_len) {
        return LSP_FRAME_NEED_MORE;
    }
    *out = (LspFrame){ .body_off = off + head_len, .body_len = body_len };
    return LSP_FRAME_READY;
}

[[nodiscard]] ExecStatus lsp_frame_write_header(PageList* out, uint64_t body_len) {
    ExecStatus st = jsonw_raw(out, slice_from_cstr("Content-Length: "));
    if (st == STATUS_OK) {
        st = jsonw_u64(out, body_len);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr("\r\n\r\n"));
    }
    return st;
}
