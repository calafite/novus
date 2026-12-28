/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-27
 */

#include "text/utf8.h"

#include "core/types.h"

#include <assert.h>

/**
 * copies at most a byte-sized run of bytes between non-overlapping small buffers.
 *
 * @param target destination byte array.
 * @param source source byte array.
 * @param count number of bytes to copy.
 */
static void copy_small_bytes(u8* target, const u8* source, u8 count) {
    for (u8 index = 0; index < count; index += 1) {
        target[index] = source[index];
    }
}

/**
 * tests whether a byte is a UTF-8 continuation byte (10xxxxxx).
 *
 * @param byte byte value to classify.
 * @return true when byte lies in [0x80, 0xBF].
 */
static bool is_continuation(u8 byte) {
    return (byte & 0xC0U) == 0x80U;
}

/**
 * constructs a lossless single-byte raw token for invalid UTF-8 input.
 *
 * @param byte invalid byte value to preserve.
 * @return token marked as raw with byte length 1.
 */
static TextToken make_raw_token(u8 byte) {
    return (TextToken){
        .codepoint = 0,
        .raw_byte = byte,
        .byte_len = 1,
        .is_raw_byte = true,
    };
}

/**
 * constructs a decoded scalar-value token with its encoded byte length.
 *
 * @param codepoint validated Unicode scalar value.
 * @param byte_len UTF-8 sequence length in [1, 4].
 * @return token marked as a valid codepoint.
 */
static TextToken make_codepoint_token(u32 codepoint, u8 byte_len) {
    return (TextToken){
        .codepoint = codepoint,
        .raw_byte = 0,
        .byte_len = byte_len,
        .is_raw_byte = false,
    };
}

/**
 * validates the second byte of a multi-byte UTF-8 sequence against overlong and surrogate ranges.
 *
 * @param lead first byte of the sequence.
 * @param second candidate second byte.
 * @return true when second is valid following lead.
 */
static bool is_valid_second_byte(u8 lead, u8 second) {
    if (lead >= 0xC2U && lead <= 0xDFU) {
        return is_continuation(second);
    }
    if (lead == 0xE0U) {
        return second >= 0xA0U && second <= 0xBFU;
    }
    if (lead == 0xEDU) {
        return second >= 0x80U && second <= 0x9FU;
    }
    bool mid_three = lead >= 0xE1U && lead <= 0xECU;
    bool hi_three = lead >= 0xEEU && lead <= 0xEFU;
    if (mid_three || hi_three) {
        return is_continuation(second);
    }
    if (lead == 0xF0U) {
        return second >= 0x90U && second <= 0xBFU;
    }
    if (lead >= 0xF1U && lead <= 0xF3U) {
        return is_continuation(second);
    }
    if (lead == 0xF4U) {
        return second >= 0x80U && second <= 0x8FU;
    }
    return false;
}

/**
 * returns the expected sequence length implied by a UTF-8 lead byte.
 *
 * @param lead first byte of a candidate sequence.
 * @return length in [1, 4], returning 1 for ASCII and invalid lead bytes.
 */
static u8 expected_utf8_len(u8 lead) {
    if (lead <= 0x7FU) {
        return 1;
    }
    if (lead >= 0xC2U && lead <= 0xDFU) {
        return 2;
    }
    if (lead >= 0xE0U && lead <= 0xEFU) {
        return 3;
    }
    if (lead >= 0xF0U && lead <= 0xF4U) {
        return 4;
    }
    return 1;
}

/**
 * checks whether bytes form a strictly incomplete but still valid UTF-8 prefix.
 *
 * @param bytes candidate prefix buffer.
 * @param count number of available bytes in bytes.
 * @return true when appending more bytes could complete a valid UTF-8 sequence.
 */
static bool is_valid_prefix(const u8* bytes, u64 count) {
    if (count == 0) {
        return false;
    }
    u8 lead = bytes[0];
    u8 needed = expected_utf8_len(lead);
    if (needed == 1 || count >= needed) {
        return false;
    }
    if (count >= 2 && !is_valid_second_byte(lead, bytes[1])) {
        return false;
    }
    if (count >= 3 && !is_continuation(bytes[2])) {
        return false;
    }
    return true;
}

/**
 * decodes one valid UTF-8 scalar value or falls back to a raw byte token at bytes[0].
 *
 * @param bytes non-empty input window.
 * @param available number of readable bytes starting at bytes.
 * @return decoded codepoint token or single raw byte token.
 */
static TextToken decode_window(const u8* bytes, u64 available) {
    u8 lead = bytes[0];
    if (lead <= 0x7FU) {
        return make_codepoint_token(static_cast(u32, lead), 1);
    }
    if (lead >= 0xC2U && lead <= 0xDFU) {
        if (available < 2 || !is_continuation(bytes[1])) {
            return make_raw_token(lead);
        }
        u32 codepoint =
            ((static_cast(u32, lead) & 0x1FU) << 6) | (static_cast(u32, bytes[1]) & 0x3FU);
        return make_codepoint_token(codepoint, 2);
    }
    if (lead >= 0xE0U && lead <= 0xEFU) {
        if (available < 3 || !is_valid_second_byte(lead, bytes[1])) {
            return make_raw_token(lead);
        }
        if (!is_continuation(bytes[2])) {
            return make_raw_token(lead);
        }
        u32 codepoint = ((static_cast(u32, lead) & 0x0FU) << 12)
                        | ((static_cast(u32, bytes[1]) & 0x3FU) << 6)
                        | (static_cast(u32, bytes[2]) & 0x3FU);
        return make_codepoint_token(codepoint, 3);
    }
    if (lead >= 0xF0U && lead <= 0xF4U) {
        if (available < 4 || !is_valid_second_byte(lead, bytes[1])) {
            return make_raw_token(lead);
        }
        if (!is_continuation(bytes[2]) || !is_continuation(bytes[3])) {
            return make_raw_token(lead);
        }
        u32 codepoint =
            ((static_cast(u32, lead) & 0x07U) << 18) | ((static_cast(u32, bytes[1]) & 0x3FU) << 12)
            | ((static_cast(u32, bytes[2]) & 0x3FU) << 6) | (static_cast(u32, bytes[3]) & 0x3FU);
        return make_codepoint_token(codepoint, 4);
    }
    return make_raw_token(lead);
}

/**
 * decodes the next UTF-8 codepoint or raw invalid byte starting at offset.
 *
 * @param slice source byte span.
 * @param offset byte index at which decoding begins.
 * @param out_token receives the decoded codepoint or single raw byte.
 * @return true when a token was produced, or false if offset is at or past the end.
 */
[[nodiscard]] bool utf8_decode_next(ByteSlice slice, u64 offset, TextToken* out_token) {
    assert(out_token != nullptr);
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset >= slice.len) {
        return false;
    }
    *out_token = decode_window(slice.ptr + offset, slice.len - offset);
    return true;
}

/**
 * decodes the UTF-8 codepoint or raw invalid byte immediately before offset.
 *
 * @param slice source byte span.
 * @param offset exclusive end byte index at which reverse decoding begins.
 * @param out_token receives the decoded codepoint or single raw byte.
 * @return true when a token was produced, or false if offset is zero or slice is empty.
 */
[[nodiscard]] bool utf8_decode_prev(ByteSlice slice, u64 offset, TextToken* out_token) {
    assert(out_token != nullptr);
    assert(slice.ptr != nullptr || slice.len == 0);
    if (offset == 0 || slice.len == 0) {
        return false;
    }
    assert(offset <= slice.len);
    u64 backtrack = 1;
    while (backtrack < 4 && backtrack < offset) {
        if (!is_continuation(slice.ptr[offset - backtrack])) {
            break;
        }
        backtrack += 1;
    }
    TextToken candidate = { 0 };
    bool decoded = utf8_decode_next(slice, offset - backtrack, &candidate);
    if (decoded && !candidate.is_raw_byte) {
        if (candidate.byte_len == backtrack) {
            *out_token = candidate;
            return true;
        }
    }
    *out_token = make_raw_token(slice.ptr[offset - 1]);
    return true;
}

/**
 * encodes one Unicode scalar value into UTF-8 bytes.
 *
 * @param codepoint scalar value to encode.
 * @param out_bytes destination buffer holding up to 4 encoded bytes.
 * @return encoded byte count in [1, 4], or 0 for surrogates and out-of-range values.
 */
[[nodiscard]] u8 utf8_encode(u32 codepoint, u8 out_bytes[static 4]) {
    if (codepoint <= 0x7FU) {
        out_bytes[0] = static_cast(u8, codepoint);
        return 1;
    }
    if (codepoint <= 0x7FFU) {
        out_bytes[0] = static_cast(u8, 0xC0U | (codepoint >> 6));
        out_bytes[1] = static_cast(u8, 0x80U | (codepoint & 0x3FU));
        return 2;
    }
    if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) {
        return 0;
    }
    if (codepoint <= 0xFFFFU) {
        out_bytes[0] = static_cast(u8, 0xE0U | (codepoint >> 12));
        out_bytes[1] = static_cast(u8, 0x80U | ((codepoint >> 6) & 0x3FU));
        out_bytes[2] = static_cast(u8, 0x80U | (codepoint & 0x3FU));
        return 3;
    }
    if (codepoint <= 0x10FFFFU) {
        out_bytes[0] = static_cast(u8, 0xF0U | (codepoint >> 18));
        out_bytes[1] = static_cast(u8, 0x80U | ((codepoint >> 12) & 0x3FU));
        out_bytes[2] = static_cast(u8, 0x80U | ((codepoint >> 6) & 0x3FU));
        out_bytes[3] = static_cast(u8, 0x80U | (codepoint & 0x3FU));
        return 4;
    }
    return 0;
}

/**
 * formats an invalid raw byte as a 4-byte uppercase hexadecimal escape like <FF>.
 *
 * @param raw_byte byte value to format.
 * @param out_bytes destination buffer receiving the 4 formatted bytes.
 */
void raw_byte_format_hex(u8 raw_byte, u8 out_bytes[static 4]) {
    constexpr u8 HEX_DIGITS[17] = "0123456789ABCDEF";
    out_bytes[0] = '<';
    out_bytes[1] = HEX_DIGITS[(raw_byte >> 4) & 0x0FU];
    out_bytes[2] = HEX_DIGITS[raw_byte & 0x0FU];
    out_bytes[3] = '>';
}

/**
 * initializes a streaming UTF-8 decoder to the empty state.
 *
 * @param decoder decoder state to initialize.
 */
void utf8_stream_init(Utf8StreamDecoder* decoder) {
    assert(decoder != nullptr);
    *decoder = (Utf8StreamDecoder){ 0 };
}

/**
 * clears any buffered incomplete UTF-8 prefix from a streaming decoder.
 *
 * @param decoder decoder state to reset.
 */
void utf8_stream_reset(Utf8StreamDecoder* decoder) {
    assert(decoder != nullptr);
    *decoder = (Utf8StreamDecoder){ 0 };
}

/**
 * emits the next decoded token from buffered bytes and an incoming chunk.
 *
 * @param decoder streaming decoder carrying at most 3 pending bytes.
 * @param chunk remaining unread slice of the current input chunk, advanced as bytes are consumed.
 * @param is_eof true when no further chunks will follow, flushing incomplete prefixes as raw bytes.
 * @param out_token receives the emitted codepoint or raw byte token.
 * @return true when a token was emitted, or false when more input is needed or exhausted.
 */
[[nodiscard]] bool utf8_stream_next(
    Utf8StreamDecoder* decoder,
    ByteSlice* chunk,
    bool is_eof,
    TextToken* out_token
) {
    assert(decoder != nullptr);
    assert(chunk != nullptr);
    assert(out_token != nullptr);
    assert(decoder->pending_len <= 3);
    assert(chunk->ptr != nullptr || chunk->len == 0);
    if (decoder->pending_len == 0 && chunk->len == 0) {
        return false;
    }
    if (decoder->pending_len == 0 && chunk->len >= 4) {
        *out_token = decode_window(chunk->ptr, chunk->len);
        *chunk = slice_drop(*chunk, out_token->byte_len);
        return true;
    }
    u8 window[4] = { 0 };
    u8 old_pending = decoder->pending_len;
    copy_small_bytes(window, decoder->pending, old_pending);
    u64 take = min_u64(chunk->len, static_cast(u64, 4U - old_pending));
    copy_small_bytes(window + old_pending, chunk->ptr, u8_from_u64(take));
    u64 window_len = static_cast(u64, old_pending) + take;
    if (!is_eof && is_valid_prefix(window, window_len)) {
        copy_small_bytes(decoder->pending, window, u8_from_u64(window_len));
        decoder->pending_len = u8_from_u64(window_len);
        *chunk = slice_drop(*chunk, take);
        return false;
    }
    TextToken token = decode_window(window, window_len);
    if (token.byte_len <= old_pending) {
        u8 remaining = 0U;
        if (old_pending <= 3U) {
            remaining =
                u8_from_u32(static_cast(u32, old_pending) - static_cast(u32, token.byte_len));
        }
        for (u8 index = 0; index < remaining; index += 1) {
            decoder->pending[index] = decoder->pending[token.byte_len + index];
        }
        decoder->pending_len = remaining;
    } else {
        u64 from_chunk = static_cast(u64, token.byte_len - old_pending);
        decoder->pending_len = 0;
        *chunk = slice_drop(*chunk, from_chunk);
    }
    *out_token = token;
    return true;
}
