/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * encode raw bytes as standard base64 into a byte buffer, replacing its contents.
 *
 * @param source input byte slice to encode
 * @param out non-null destination buffer cleared before writing
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus base64_encode(ByteSlice source, ByteBuffer* out);

/**
 * decode standard base64 text with optional ASCII whitespace into a byte buffer.
 *
 * clears out before decoding and leaves it empty on error.
 *
 * @param source input base64 byte slice to decode
 * @param out non-null destination buffer cleared before writing
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for malformed input,
 * or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus base64_decode(ByteSlice source, ByteBuffer* out);

/**
 * build an OSC 52 clipboard write escape sequence terminated by BEL.
 *
 * clears out_sequence before writing and leaves it empty on error.
 *
 * @param text raw clipboard payload bytes to encode
 * @param out_sequence non-null destination buffer receiving the escape sequence
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus osc52_build_copy(ByteSlice text, ByteBuffer* out_sequence);

/**
 * build an OSC 52 clipboard query escape sequence terminated by BEL.
 *
 * clears out_sequence before writing.
 *
 * @param out_sequence non-null destination buffer receiving the query sequence
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null out_sequence,
 * or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus osc52_build_query(ByteBuffer* out_sequence);
