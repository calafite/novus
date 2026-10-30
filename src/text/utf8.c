#include "text/utf8.h"

#include "core/types.h"

#include <assert.h>

static void copy_small_bytes(uint8_t* dst, const uint8_t* src, uint8_t len) {
    for (uint8_t i = 0; i < len; i += 1) {
        dst[i] = src[i];
    }
}

static bool is_cont(uint8_t b) {
    return (b & 0xC0U) == 0x80U;
}

static TextToken make_raw_token(uint8_t b) {
    return (TextToken){
        .codepoint = 0,
        .raw_byte = b,
        .byte_len = 1,
        .is_raw_byte = true,
    };
}

static TextToken make_cp_token(uint32_t cp, uint8_t byte_len) {
    return (TextToken){
        .codepoint = cp,
        .raw_byte = 0,
        .byte_len = byte_len,
        .is_raw_byte = false,
    };
}

static bool is_valid_b1(uint8_t b0, uint8_t b1) {
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        return is_cont(b1);
    }
    if (b0 == 0xE0U) {
        return b1 >= 0xA0U && b1 <= 0xBFU;
    }
    if (b0 == 0xEDU) {
        return b1 >= 0x80U && b1 <= 0x9FU;
    }
    if ((b0 >= 0xE1U && b0 <= 0xECU) || (b0 >= 0xEEU && b0 <= 0xEFU)) {
        return is_cont(b1);
    }
    if (b0 == 0xF0U) {
        return b1 >= 0x90U && b1 <= 0xBFU;
    }
    if (b0 >= 0xF1U && b0 <= 0xF3U) {
        return is_cont(b1);
    }
    if (b0 == 0xF4U) {
        return b1 >= 0x80U && b1 <= 0x8FU;
    }
    return false;
}

static uint8_t expected_utf8_len(uint8_t b0) {
    if (b0 <= 0x7FU) {
        return 1;
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        return 2;
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
        return 3;
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
        return 4;
    }
    return 1;
}

static bool is_valid_prefix(const uint8_t* bytes, uint64_t len) {
    if (len == 0) {
        return false;
    }
    uint8_t b0 = bytes[0];
    uint8_t need = expected_utf8_len(b0);
    if (need == 1 || len >= need) {
        return false;
    }
    if (len >= 2 && !is_valid_b1(b0, bytes[1])) {
        return false;
    }
    if (len >= 3 && !is_cont(bytes[2])) {
        return false;
    }
    return true;
}

static TextToken decode_window(const uint8_t* p, uint64_t avail) {
    uint8_t b0 = p[0];
    if (b0 <= 0x7FU) {
        return make_cp_token((uint32_t)b0, 1);
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        if (avail < 2 || !is_cont(p[1])) {
            return make_raw_token(b0);
        }
        uint32_t cp = (((uint32_t)b0 & 0x1FU) << 6) | ((uint32_t)p[1] & 0x3FU);
        return make_cp_token(cp, 2);
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
        if (avail < 3 || !is_valid_b1(b0, p[1]) || !is_cont(p[2])) {
            return make_raw_token(b0);
        }
        uint32_t cp = (((uint32_t)b0 & 0x0FU) << 12)
            | (((uint32_t)p[1] & 0x3FU) << 6)
            | ((uint32_t)p[2] & 0x3FU);
        return make_cp_token(cp, 3);
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
        if (avail < 4 || !is_valid_b1(b0, p[1]) || !is_cont(p[2]) || !is_cont(p[3])) {
            return make_raw_token(b0);
        }
        uint32_t cp = (((uint32_t)b0 & 0x07U) << 18)
            | (((uint32_t)p[1] & 0x3FU) << 12)
            | (((uint32_t)p[2] & 0x3FU) << 6)
            | ((uint32_t)p[3] & 0x3FU);
        return make_cp_token(cp, 4);
    }
    return make_raw_token(b0);
}

bool utf8_decode_next(ByteSlice slice, uint64_t offset, TextToken* out) {
    assert(out != nullptr);
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset >= slice.len) {
        return false;
    }
    *out = decode_window(slice.ptr + offset, slice.len - offset);
    return true;
}

bool utf8_decode_prev(ByteSlice slice, uint64_t offset, TextToken* out) {
    assert(out != nullptr);
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset == 0 || slice.len == 0) {
        return false;
    }
    assert(offset <= slice.len);
    uint64_t k = 1;
    while (k < 4 && k < offset && is_cont(slice.ptr[offset - k])) {
        k += 1;
    }
    TextToken cand = { 0 };
    if (utf8_decode_next(slice, offset - k, &cand) && !cand.is_raw_byte && cand.byte_len == k) {
        *out = cand;
        return true;
    }
    *out = make_raw_token(slice.ptr[offset - 1]);
    return true;
}

uint8_t utf8_encode(uint32_t codepoint, uint8_t out[static 4]) {
    if (codepoint <= 0x7FU) {
        out[0] = (uint8_t)codepoint;
        return 1;
    }
    if (codepoint <= 0x7FFU) {
        out[0] = (uint8_t)(0xC0U | (codepoint >> 6));
        out[1] = (uint8_t)(0x80U | (codepoint & 0x3FU));
        return 2;
    }
    if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) {
        return 0;
    }
    if (codepoint <= 0xFFFFU) {
        out[0] = (uint8_t)(0xE0U | (codepoint >> 12));
        out[1] = (uint8_t)(0x80U | ((codepoint >> 6) & 0x3FU));
        out[2] = (uint8_t)(0x80U | (codepoint & 0x3FU));
        return 3;
    }
    if (codepoint <= 0x10FFFFU) {
        out[0] = (uint8_t)(0xF0U | (codepoint >> 18));
        out[1] = (uint8_t)(0x80U | ((codepoint >> 12) & 0x3FU));
        out[2] = (uint8_t)(0x80U | ((codepoint >> 6) & 0x3FU));
        out[3] = (uint8_t)(0x80U | (codepoint & 0x3FU));
        return 4;
    }
    return 0;
}

void raw_byte_format_hex(uint8_t raw_byte, uint8_t out[static 4]) {
    constexpr uint8_t HEX_DIGITS[17] = "0123456789ABCDEF";
    out[0] = '<';
    out[1] = HEX_DIGITS[(raw_byte >> 4) & 0x0FU];
    out[2] = HEX_DIGITS[raw_byte & 0x0FU];
    out[3] = '>';
}

void utf8_stream_init(Utf8StreamDecoder* dec) {
    assert(dec != nullptr);
    *dec = (Utf8StreamDecoder){ 0 };
}

void utf8_stream_reset(Utf8StreamDecoder* dec) {
    assert(dec != nullptr);
    *dec = (Utf8StreamDecoder){ 0 };
}

bool utf8_stream_next(
    Utf8StreamDecoder* dec,
    ByteSlice* chunk,
    bool is_eof,
    TextToken* out
) {
    assert(dec != nullptr);
    assert(chunk != nullptr);
    assert(out != nullptr);
    assert(dec->pending_len <= 3);
    assert(chunk->ptr != nullptr || chunk->len == 0);
    if (dec->pending_len == 0 && chunk->len == 0) {
        return false;
    }
    if (dec->pending_len == 0 && chunk->len >= 4) {
        *out = decode_window(chunk->ptr, chunk->len);
        *chunk = slice_drop(*chunk, out->byte_len);
        return true;
    }
    uint8_t win[4] = { 0 };
    uint8_t old_plen = dec->pending_len;
    copy_small_bytes(win, dec->pending, old_plen);
    uint64_t take = min_u64(chunk->len, (uint64_t)(4U - old_plen));
    copy_small_bytes(win + old_plen, chunk->ptr, u8_from_u64(take));
    uint64_t win_len = (uint64_t)old_plen + take;
    if (!is_eof && is_valid_prefix(win, win_len)) {
        copy_small_bytes(dec->pending, win, u8_from_u64(win_len));
        dec->pending_len = u8_from_u64(win_len);
        *chunk = slice_drop(*chunk, take);
        return false;
    }
    TextToken tok = decode_window(win, win_len);
    if (tok.byte_len <= old_plen) {
        uint8_t rem = old_plen <= 3U
            ? u8_from_u32((uint32_t)old_plen - (uint32_t)tok.byte_len)
            : 0U;
        for (uint8_t i = 0; i < rem; i += 1) {
            dec->pending[i] = dec->pending[tok.byte_len + i];
        }
        dec->pending_len = rem;
    } else {
        uint64_t from_chunk = (uint64_t)(tok.byte_len - old_plen);
        dec->pending_len = 0;
        *chunk = slice_drop(*chunk, from_chunk);
    }
    *out = tok;
    return true;
}
