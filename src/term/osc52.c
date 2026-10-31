#include "term/osc52.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

constexpr uint8_t B64_ALPHABET[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint8_t b64_decode_char(uint8_t ch) {
    if (ch >= 'A' && ch <= 'Z') {
        return u8_from_u32((uint32_t)(ch - 'A'));
    }
    if (ch >= 'a' && ch <= 'z') {
        return u8_from_u32(26U + (uint32_t)(ch - 'a'));
    }
    if (ch >= '0' && ch <= '9') {
        return u8_from_u32(52U + (uint32_t)(ch - '0'));
    }
    if (ch == '+') {
        return 62U;
    }
    if (ch == '/') {
        return 63U;
    }
    return 0xFFU;
}

static bool is_ascii_ws(uint8_t ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

static ExecStatus base64_append(ByteSlice src, HeapBuf* out) {
    if (src.len == 0) {
        return STATUS_OK;
    }
    if (src.len > (UINT64_MAX - 2ULL) / 4ULL * 3ULL) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t enc_len = ((src.len + 2ULL) / 3ULL) * 4ULL;
    if (out->len > UINT64_MAX - enc_len) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = heap_buf_reserve(out, out->len + enc_len);
    if (st != STATUS_OK) {
        return st;
    }

    uint64_t i = 0;
    while (i + 3ULL <= src.len) {
        uint32_t v = ((uint32_t)src.ptr[i] << 16)
            | ((uint32_t)src.ptr[i + 1ULL] << 8)
            | (uint32_t)src.ptr[i + 2ULL];
        out->data[out->len] = B64_ALPHABET[(v >> 18) & 0x3FU];
        out->data[out->len + 1ULL] = B64_ALPHABET[(v >> 12) & 0x3FU];
        out->data[out->len + 2ULL] = B64_ALPHABET[(v >> 6) & 0x3FU];
        out->data[out->len + 3ULL] = B64_ALPHABET[v & 0x3FU];
        out->len += 4ULL;
        i += 3ULL;
    }
    uint64_t rem = src.len - i;
    if (rem == 1ULL) {
        uint32_t v = (uint32_t)src.ptr[i] << 16;
        out->data[out->len] = B64_ALPHABET[(v >> 18) & 0x3FU];
        out->data[out->len + 1ULL] = B64_ALPHABET[(v >> 12) & 0x3FU];
        out->data[out->len + 2ULL] = '=';
        out->data[out->len + 3ULL] = '=';
        out->len += 4ULL;
    } else if (rem == 2ULL) {
        uint32_t v = ((uint32_t)src.ptr[i] << 16) | ((uint32_t)src.ptr[i + 1ULL] << 8);
        out->data[out->len] = B64_ALPHABET[(v >> 18) & 0x3FU];
        out->data[out->len + 1ULL] = B64_ALPHABET[(v >> 12) & 0x3FU];
        out->data[out->len + 2ULL] = B64_ALPHABET[(v >> 6) & 0x3FU];
        out->data[out->len + 3ULL] = '=';
        out->len += 4ULL;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus base64_encode(ByteSlice src, HeapBuf* out) {
    assert(out != nullptr);
    assert(src.ptr != nullptr || src.len == 0);
    out->len = 0;
    return base64_append(src, out);
}

[[nodiscard]] ExecStatus base64_decode(ByteSlice src, HeapBuf* out) {
    assert(out != nullptr);
    assert(src.ptr != nullptr || src.len == 0);
    out->len = 0;

    uint8_t quad[4] = { 0 };
    uint8_t q_len = 0;
    bool seen_pad = false;

    for (uint64_t i = 0; i < src.len; i += 1ULL) {
        uint8_t ch = src.ptr[i];
        if (is_ascii_ws(ch)) {
            continue;
        }
        if (ch == '=') {
            if (q_len < 2U) {
                out->len = 0;
                return STATUS_ERR_INVALID;
            }
            seen_pad = true;
            quad[q_len] = '=';
            q_len += 1U;
        } else {
            if (seen_pad || b64_decode_char(ch) == 0xFFU) {
                out->len = 0;
                return STATUS_ERR_INVALID;
            }
            quad[q_len] = ch;
            q_len += 1U;
        }
        if (q_len == 4U) {
            uint8_t d0 = b64_decode_char(quad[0]);
            uint8_t d1 = b64_decode_char(quad[1]);
            assert(d0 < 64U && d1 < 64U);
            uint32_t v = ((uint32_t)d0 << 18) | ((uint32_t)d1 << 12);
            if (quad[2] == '=') {
                if (quad[3] != '=') {
                    out->len = 0;
                    return STATUS_ERR_INVALID;
                }
                uint8_t b0 = (uint8_t)(v >> 16);
                ExecStatus st = heap_buf_append(out, &b0, 1ULL);
                if (st != STATUS_OK) {
                    out->len = 0;
                    return st;
                }
            } else if (quad[3] == '=') {
                uint8_t d2 = b64_decode_char(quad[2]);
                assert(d2 < 64U);
                v |= (uint32_t)d2 << 6;
                uint8_t bytes[2] = { (uint8_t)(v >> 16), (uint8_t)(v >> 8) };
                ExecStatus st = heap_buf_append(out, bytes, 2ULL);
                if (st != STATUS_OK) {
                    out->len = 0;
                    return st;
                }
            } else {
                uint8_t d2 = b64_decode_char(quad[2]);
                uint8_t d3 = b64_decode_char(quad[3]);
                assert(d2 < 64U && d3 < 64U);
                v |= ((uint32_t)d2 << 6) | (uint32_t)d3;
                uint8_t bytes[3] = {
                    (uint8_t)(v >> 16),
                    (uint8_t)(v >> 8),
                    (uint8_t)v,
                };
                ExecStatus st = heap_buf_append(out, bytes, 3ULL);
                if (st != STATUS_OK) {
                    out->len = 0;
                    return st;
                }
            }
            q_len = 0;
        }
    }
    if (q_len != 0) {
        out->len = 0;
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus osc52_build_copy(ByteSlice text, HeapBuf* out_seq) {
    assert(out_seq != nullptr);
    assert(text.ptr != nullptr || text.len == 0);
    out_seq->len = 0;
    ByteSlice prefix = slice_from_cstr("\x1b]52;c;");
    ExecStatus st = heap_buf_append(out_seq, prefix.ptr, prefix.len);
    if (st == STATUS_OK) {
        st = base64_append(text, out_seq);
    }
    if (st == STATUS_OK) {
        uint8_t bel = 0x07U;
        st = heap_buf_append(out_seq, &bel, 1ULL);
    }
    if (st != STATUS_OK) {
        out_seq->len = 0;
    }
    return st;
}

[[nodiscard]] ExecStatus osc52_build_query(HeapBuf* out_seq) {
    assert(out_seq != nullptr);
    out_seq->len = 0;
    ByteSlice query = slice_from_cstr("\x1b]52;c;?\x07");
    return heap_buf_append(out_seq, query.ptr, query.len);
}
