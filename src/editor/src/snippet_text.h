/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#pragma once

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u64 SNIP_EXPANSION_MAX = 1024ULL * 1024ULL;
constexpr u64 SNIP_TOTAL_MAX = 16ULL * 1024ULL * 1024ULL;

typedef struct {
    ByteSlice text;
    u64 cursor;
    ByteSlice indent;
    ByteSlice newline;
} SnipTextSpec;

/**
 * normalize newlines, indent non-blank continuation lines, and map a cursor.
 *
 * accepts LF or CRLF input and emits the requested LF or CRLF newline. output
 * is cleared first and remains a valid partial buffer if allocation fails.
 *
 * @param spec source text, marker offset, indentation, and buffer newline.
 * @param out destination byte buffer.
 * @param out_cursor mapped byte offset in output.
 * @return success, invalid input, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus snip_text_build(SnipTextSpec spec, ByteBuffer* out, u64* out_cursor);
