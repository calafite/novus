/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#include "snippet_text.h"

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * report whether a line contains only horizontal whitespace.
 *
 * @param line line content without its newline.
 * @return true when the line is blank.
 */
[[nodiscard]] static bool line_blank(ByteSlice line) {
    for (u64 index = 0U; index < line.len; index += 1U) {
        if (line.ptr[index] != ' ' && line.ptr[index] != '\t') {
            return false;
        }
    }
    return true;
}

/**
 * validate line ending and source slice bounds before output mutation.
 *
 * @param spec source text, cursor, indentation and output newline.
 * @param out output buffer.
 * @param out_cursor mapped cursor destination.
 * @return true when all preconditions and size ceilings are satisfied.
 */
[[nodiscard]] static bool input_valid(
    const SnipTextSpec* spec,
    const ByteBuffer* out,
    const u64* out_cursor
) {
    if (out == nullptr || out_cursor == nullptr) {
        return false;
    }
    if (spec->cursor > spec->text.len) {
        return false;
    }
    if (spec->text.len > 0U && spec->text.ptr == nullptr) {
        return false;
    }
    if (spec->indent.len > 0U && spec->indent.ptr == nullptr) {
        return false;
    }
    if (spec->newline.ptr == nullptr) {
        return false;
    }
    if (spec->newline.len == 0U || spec->newline.len > 2U) {
        return false;
    }
    bool is_lf = spec->newline.len == 1U && spec->newline.ptr[0] == '\n';
    bool is_crlf =
        spec->newline.len == 2U && spec->newline.ptr[0] == '\r' && spec->newline.ptr[1] == '\n';
    if (!is_lf && !is_crlf) {
        return false;
    }
    return spec->text.len <= SNIP_EXPANSION_MAX && spec->indent.len <= SNIP_EXPANSION_MAX;
}

/**
 * append a checked source slice without crossing the expansion ceiling.
 *
 * @param out destination buffer.
 * @param bytes source bytes.
 * @return success, overflow, or allocation failure.
 */
[[nodiscard]] static ExecStatus append_checked(ByteBuffer* out, ByteSlice bytes) {
    u64 current = byte_buffer_length(out);
    if (bytes.len > SNIP_EXPANSION_MAX - current) {
        return STATUS_ERR_OVERFLOW;
    }
    return byte_buffer_append(out, bytes);
}

/**
 * build normalized and indented snippet text while mapping its cursor offset.
 *
 * @param spec source text, cursor, indentation and output newline.
 * @param out destination byte buffer.
 * @param out_cursor mapped cursor destination.
 * @return success, invalid input, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus snip_text_build(SnipTextSpec spec, ByteBuffer* out, u64* out_cursor) {
    if (!input_valid(&spec, out, out_cursor)) {
        return STATUS_ERR_INVALID;
    }
    byte_buffer_clear(out);
    bool first_line = true;
    u64 start = 0U;
    u64 mapped = UINT64_MAX;
    while (start <= spec.text.len) {
        u64 end = start;
        while (end < spec.text.len && spec.text.ptr[end] != '\n') {
            end += 1U;
        }
        u64 content_end = end;
        bool has_crlf = end < spec.text.len;
        bool has_cr = content_end > start && spec.text.ptr[content_end - 1U] == '\r';
        if (has_crlf && has_cr) {
            content_end -= 1U;
        }
        ByteSlice line = slice_sub(spec.text, start, content_end);
        if (!first_line && !line_blank(line)) {
            TRY(append_checked(out, spec.indent));
            if (spec.cursor == start && mapped == UINT64_MAX) {
                mapped = byte_buffer_length(out);
            }
        }
        bool cursor_on_line = spec.cursor >= start && spec.cursor <= end;
        if (cursor_on_line && mapped == UINT64_MAX) {
            u64 local = spec.cursor - start;
            if (local > line.len) {
                local = line.len;
            }
            mapped = byte_buffer_length(out) + local;
        }
        TRY(append_checked(out, line));
        if (end == spec.text.len) {
            break;
        }
        TRY(append_checked(out, spec.newline));
        start = end + 1U;
        first_line = false;
    }
    if (mapped == UINT64_MAX) {
        mapped = byte_buffer_length(out);
    }
    *out_cursor = mapped;
    return STATUS_OK;
}
