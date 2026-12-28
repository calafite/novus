/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-28
 */
#include "term/osc52.h"

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

static constexpr u8 BASE64_ALPHABET[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static constexpr u8 BASE64_INVALID_CHAR = 0xFFU;
[[maybe_unused]] static constexpr u8 BASE64_VALUE_LIMIT = 64U;

/**
 * map one ASCII base64 character to its 6-bit value, or return BASE64_INVALID_CHAR.
 *
 * @param byte input byte to classify
 * @return value in 0..63 for valid alphabet bytes, or BASE64_INVALID_CHAR otherwise
 */
[[nodiscard]] static u8 base64_decode_char(u8 byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return narrow_u8(static_cast(u32, byte - 'A'));
    }
    if (byte >= 'a' && byte <= 'z') {
        return narrow_u8(26U + static_cast(u32, byte - 'a'));
    }
    if (byte >= '0' && byte <= '9') {
        return narrow_u8(52U + static_cast(u32, byte - '0'));
    }
    if (byte == '+') {
        return 62U;
    }
    if (byte == '/') {
        return 63U;
    }
    return BASE64_INVALID_CHAR;
}

/**
 * report whether a byte is ASCII whitespace ignored during base64 decoding.
 *
 * @param byte input byte to inspect
 * @return true for space, tab, carriage return, or newline
 */
[[nodiscard]] static bool is_ascii_whitespace(u8 byte) {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}

/**
 * append base64-encoded bytes from source onto out without clearing existing contents.
 *
 * @param source input byte slice to encode
 * @param out non-null destination byte buffer
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on length overflow,
 * or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus base64_append(ByteSlice source, ByteBuffer* out) {
    if (source.len == 0) {
        return STATUS_OK;
    }
    if (source.len > ((UINT64_MAX - 2ULL) / 4ULL) * 3ULL) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 encoded_len = ((source.len + 2ULL) / 3ULL) * 4ULL;
    u64 start_len = byte_buffer_length(out);
    if (start_len > UINT64_MAX - encoded_len) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(byte_buffer_resize(out, start_len + encoded_len));

    u8* dest = byte_buffer_mutable_data(out) + start_len;
    u64 write_offset = 0;
    u64 index = 0;
    while (index + 3ULL <= source.len) {
        u32 triple = (static_cast(u32, source.ptr[index]) << 16)
                     | (static_cast(u32, source.ptr[index + 1ULL]) << 8)
                     | static_cast(u32, source.ptr[index + 2ULL]);
        dest[write_offset] = BASE64_ALPHABET[(triple >> 18) & 0x3FU];
        dest[write_offset + 1ULL] = BASE64_ALPHABET[(triple >> 12) & 0x3FU];
        dest[write_offset + 2ULL] = BASE64_ALPHABET[(triple >> 6) & 0x3FU];
        dest[write_offset + 3ULL] = BASE64_ALPHABET[triple & 0x3FU];
        write_offset += 4ULL;
        index += 3ULL;
    }

    u64 remaining = source.len - index;
    if (remaining == 1ULL) {
        u32 triple = static_cast(u32, source.ptr[index]) << 16;
        dest[write_offset] = BASE64_ALPHABET[(triple >> 18) & 0x3FU];
        dest[write_offset + 1ULL] = BASE64_ALPHABET[(triple >> 12) & 0x3FU];
        dest[write_offset + 2ULL] = '=';
        dest[write_offset + 3ULL] = '=';
    } else if (remaining == 2ULL) {
        u32 triple = (static_cast(u32, source.ptr[index]) << 16)
                     | (static_cast(u32, source.ptr[index + 1ULL]) << 8);
        dest[write_offset] = BASE64_ALPHABET[(triple >> 18) & 0x3FU];
        dest[write_offset + 1ULL] = BASE64_ALPHABET[(triple >> 12) & 0x3FU];
        dest[write_offset + 2ULL] = BASE64_ALPHABET[(triple >> 6) & 0x3FU];
        dest[write_offset + 3ULL] = '=';
    }
    return STATUS_OK;
}

/**
 * decode a complete four-character base64 quantum and append its bytes to out.
 *
 * @param quad four validated base64 or padding characters
 * @param out non-null destination byte buffer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad padding,
 * or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus base64_decode_quantum(const u8 quad[4], ByteBuffer* out) {
    u8 digit_zero = base64_decode_char(quad[0]);
    u8 digit_one = base64_decode_char(quad[1]);
    assert(digit_zero < BASE64_VALUE_LIMIT && digit_one < BASE64_VALUE_LIMIT);
    u32 combined = (static_cast(u32, digit_zero) << 18) | (static_cast(u32, digit_one) << 12);

    if (quad[2] == '=') {
        if (quad[3] != '=') {
            return STATUS_ERR_INVALID;
        }
        u8 decoded[1] = { narrow_u8((combined >> 16) & 0xFFU) };
        return byte_buffer_append(out, slice_from_parts(decoded, 1ULL));
    }

    u8 digit_two = base64_decode_char(quad[2]);
    assert(digit_two < BASE64_VALUE_LIMIT);
    combined |= static_cast(u32, digit_two) << 6;
    if (quad[3] == '=') {
        u8 decoded[2] = {
            narrow_u8((combined >> 16) & 0xFFU),
            narrow_u8((combined >> 8) & 0xFFU),
        };
        return byte_buffer_append(out, slice_from_parts(decoded, 2ULL));
    }

    u8 digit_three = base64_decode_char(quad[3]);
    assert(digit_three < BASE64_VALUE_LIMIT);
    combined |= static_cast(u32, digit_three);
    u8 decoded[3] = {
        narrow_u8((combined >> 16) & 0xFFU),
        narrow_u8((combined >> 8) & 0xFFU),
        narrow_u8(combined & 0xFFU),
    };
    return byte_buffer_append(out, slice_from_parts(decoded, 3ULL));
}

/**
 * encode raw bytes as standard base64 into a byte buffer, replacing its contents.
 *
 * @param source input byte slice to encode
 * @param out non-null destination buffer cleared before writing
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus base64_encode(ByteSlice source, ByteBuffer* out) {
    if (out == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (source.ptr == nullptr && source.len != 0) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out);
    return base64_append(source, out);
}

/**
 * decode standard base64 text with optional ASCII whitespace into a byte buffer.
 *
 * @param source input base64 byte slice to decode
 * @param out non-null destination buffer cleared before writing
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for malformed input,
 * or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus base64_decode(ByteSlice source, ByteBuffer* out) {
    if (out == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (source.ptr == nullptr && source.len != 0) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out);

    u8 quad[4] = { 0 };
    u8 quad_len = 0;
    bool seen_padding = false;
    for (u64 index = 0; index < source.len; index += 1ULL) {
        u8 ch = source.ptr[index];
        if (is_ascii_whitespace(ch)) {
            continue;
        }
        if (ch == '=') {
            if (quad_len < 2U) {
                byte_buffer_clear(out);
                return STATUS_ERR_INVALID;
            }
            seen_padding = true;
        } else if (seen_padding || base64_decode_char(ch) == BASE64_INVALID_CHAR) {
            byte_buffer_clear(out);
            return STATUS_ERR_INVALID;
        }
        quad[quad_len] = ch;
        quad_len += 1U;
        if (quad_len == 4U) {
            ExecStatus status = base64_decode_quantum(quad, out);
            if (status != STATUS_OK) {
                byte_buffer_clear(out);
                return status;
            }
            quad_len = 0;
        }
    }
    if (quad_len != 0) {
        byte_buffer_clear(out);
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}

/**
 * build an OSC 52 clipboard write escape sequence terminated by BEL.
 *
 * @param text raw clipboard payload bytes to encode
 * @param out_sequence non-null destination buffer receiving the escape sequence
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus osc52_build_copy(ByteSlice text, ByteBuffer* out_sequence) {
    if (out_sequence == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (text.ptr == nullptr && text.len != 0) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out_sequence);
    ExecStatus status = byte_buffer_append(out_sequence, SLICE_LIT("\x1b]52;c;"));
    TRY_CLEANUP(status);
    TRY_CLEANUP(base64_append(text, out_sequence));
    TRY_CLEANUP(byte_buffer_append(out_sequence, SLICE_LIT("\x07")));
    return STATUS_OK;

cleanup:
    byte_buffer_clear(out_sequence);
    return status;
}

/**
 * build an OSC 52 clipboard query escape sequence terminated by BEL.
 *
 * @param out_sequence non-null destination buffer receiving the query sequence
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null out_sequence,
 * or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus osc52_build_query(ByteBuffer* out_sequence) {
    if (out_sequence == nullptr) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out_sequence);
    return byte_buffer_append(out_sequence, SLICE_LIT("\x1b]52;c;?\x07"));
}
