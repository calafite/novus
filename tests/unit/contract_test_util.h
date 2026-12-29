/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-29
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/highlight_provider.h"
#include "test_harness.h"

#include <stdint.h>

typedef struct {
    u64 first;
    u32 second;
    u8 third;
} ContractSampleItem;

/**
 * verify zero-size, invalid-alignment, and null-free allocator contract rules.
 *
 * @param allocator valid allocator under test
 */
static inline void verify_allocator_guards(Allocator allocator) {
    TEST_ASSERT(allocator_is_valid(allocator));
    allocator_free(allocator, nullptr, 0);

    void* sentinel = reinterpret_cast(void*, static_cast(uptr, 1));
    void* slot = sentinel;
    TEST_ASSERT(allocator_alloc(allocator, 0, 8, &slot) == STATUS_OK);
    TEST_ASSERT(slot == nullptr);

    slot = sentinel;
    TEST_ASSERT(allocator_alloc_zero(allocator, 0, 8, &slot) == STATUS_OK);
    TEST_ASSERT(slot == nullptr);

    slot = sentinel;
    TEST_ASSERT(allocator_alloc(allocator, 16, 0, &slot) == STATUS_ERR_INVALID);
    TEST_ASSERT(slot == sentinel);
    TEST_ASSERT(allocator_alloc(allocator, 16, 3, &slot) == STATUS_ERR_INVALID);
    TEST_ASSERT(slot == sentinel);
    TEST_ASSERT(allocator_alloc(allocator, 16, 6, &slot) == STATUS_ERR_INVALID);
    TEST_ASSERT(slot == sentinel);
    TEST_ASSERT(allocator_alloc_array(allocator, UINT64_MAX, 2, 8, &slot) == STATUS_ERR_OVERFLOW);
    TEST_ASSERT(slot == sentinel);
    TEST_ASSERT(allocator_alloc_array(allocator, 4, 0, 8, &slot) == STATUS_ERR_INVALID);
    TEST_ASSERT(slot == sentinel);
    TEST_ASSERT(allocator_alloc_array(allocator, 0, 8, 8, &slot) == STATUS_OK);
    TEST_ASSERT(slot == nullptr);
}

/**
 * verify allocation, zero-initialization, grow, shrink, and free semantics for an allocator.
 *
 * @param allocator valid allocator under test
 */
static inline void verify_allocator_lifecycle(Allocator allocator) {
    void* raw = nullptr;
    TEST_ASSERT(allocator_alloc(allocator, 24, 8, &raw) == STATUS_OK);
    TEST_ASSERT(raw != nullptr);
    TEST_ASSERT((reinterpret_cast(uptr, raw) & 7U) == 0);
    allocator_free(allocator, raw, 24);

    void* zeroed = nullptr;
    TEST_ASSERT(allocator_alloc_zero(allocator, 16, 8, &zeroed) == STATUS_OK);
    TEST_ASSERT(zeroed != nullptr);
    u8* bytes = static_cast(u8*, zeroed);
    for (u64 index = 0; index < 16U; index += 1U) {
        TEST_ASSERT(bytes[index] == 0);
        bytes[index] = narrow_u8(index + 1U);
    }

    void* grown = nullptr;
    ReallocSpec grow_spec = { .memory = zeroed, .old_size = 16, .new_size = 48, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(allocator, grow_spec, &grown) == STATUS_OK);
    TEST_ASSERT(grown != nullptr);
    bytes = static_cast(u8*, grown);
    for (u64 index = 0; index < 16U; index += 1U) {
        TEST_ASSERT(bytes[index] == narrow_u8(index + 1U));
    }

    void* shrunk = nullptr;
    ReallocSpec shrink_spec = { .memory = grown, .old_size = 48, .new_size = 8, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(allocator, shrink_spec, &shrunk) == STATUS_OK);
    TEST_ASSERT(shrunk != nullptr);
    bytes = static_cast(u8*, shrunk);
    for (u64 index = 0; index < 8U; index += 1U) {
        TEST_ASSERT(bytes[index] == narrow_u8(index + 1U));
    }

    void* cleared = shrunk;
    ReallocSpec clear_spec = { .memory = shrunk, .old_size = 8, .new_size = 0, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(allocator, clear_spec, &cleared) == STATUS_OK);
    TEST_ASSERT(cleared == nullptr);

    void* from_null = nullptr;
    ReallocSpec null_spec = { .memory = nullptr, .old_size = 0, .new_size = 20, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(allocator, null_spec, &from_null) == STATUS_OK);
    TEST_ASSERT(from_null != nullptr);
    allocator_free(allocator, from_null, 20);
}

/**
 * verify typed allocator_new, allocator_array, and allocator_delete helpers.
 *
 * @param allocator valid allocator under test
 */
static inline void verify_allocator_typed(Allocator allocator) {
    ContractSampleItem* single = nullptr;
    TEST_ASSERT(allocator_new(allocator, ContractSampleItem, &single) == STATUS_OK);
    TEST_ASSERT(single != nullptr);
    TEST_ASSERT(single->first == 0 && single->second == 0 && single->third == 0);
    single->first = 42U;
    allocator_delete(allocator, ContractSampleItem, single);

    ContractSampleItem* items = nullptr;
    TEST_ASSERT(allocator_array(allocator, ContractSampleItem, 4U, &items) == STATUS_OK);
    TEST_ASSERT(items != nullptr);
    for (u64 index = 0; index < 4U; index += 1U) {
        items[index].first = index * 10U;
    }
    allocator_free(allocator, items, 4U * static_cast(u64, sizeof(ContractSampleItem)));

    ContractSampleItem* sentinel = reinterpret_cast(ContractSampleItem*, static_cast(uptr, 1));
    items = sentinel;
    TEST_ASSERT(
        allocator_array(allocator, ContractSampleItem, UINT64_MAX, &items) == STATUS_ERR_OVERFLOW
    );
    TEST_ASSERT(items == sentinel);
}

/**
 * run the full Liskov contract suite against any Allocator implementation.
 *
 * @param allocator valid allocator under test
 */
static inline void verify_allocator_contract(Allocator allocator) {
    verify_allocator_guards(allocator);
    verify_allocator_lifecycle(allocator);
    verify_allocator_typed(allocator);
}

/**
 * verify line count, line boundaries, and byte-to-line lookup against expected bytes.
 *
 * @param source valid text source under test
 * @param expected ground-truth byte contents
 */
static inline void verify_source_lines(TextSource source, ByteSlice expected) {
    TEST_ASSERT(text_source_total_bytes(source) == expected.len);
    u64 expected_lines = 1U;
    for (u64 index = 0; index < expected.len; index += 1U) {
        if (expected.ptr[index] == '\n') {
            expected_lines += 1U;
        }
    }
    TEST_ASSERT(text_source_line_count(source) == expected_lines);
    TEST_ASSERT(
        text_source_line_start(source, line_index(expected_lines)).status == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        text_source_line_range(source, line_index(expected_lines)).status == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        text_source_line_at(source, byte_offset(expected.len + 1U)).status == STATUS_ERR_INVALID
    );

    u64 cursor = 0;
    for (u64 line = 0; line < expected_lines; line += 1U) {
        ByteOffsetResult start_res = text_source_line_start(source, line_index(line));
        LineRangeResult range_res = text_source_line_range(source, line_index(line));
        TEST_ASSERT(start_res.status == STATUS_OK && range_res.status == STATUS_OK);
        TEST_ASSERT(start_res.offset.raw == cursor && range_res.start.raw == cursor);
        u64 end = cursor;
        while (end < expected.len && expected.ptr[end] != '\n') {
            end += 1U;
        }
        TEST_ASSERT(range_res.end.raw == end);
        u64 limit = end;
        if (end < expected.len) {
            limit = end + 1U;
        }
        for (u64 offset = cursor; offset <= limit; offset += 1U) {
            if (offset == end + 1U && end < expected.len) {
                continue;
            }
            LineLookupResult lookup = text_source_line_at(source, byte_offset(offset));
            TEST_ASSERT(lookup.status == STATUS_OK);
            TEST_ASSERT(lookup.line.raw == line && lookup.line_start.raw == cursor);
        }
        if (end < expected.len) {
            cursor = end + 1U;
        } else {
            cursor = expected.len;
        }
    }
}

/**
 * verify contiguous byte reads and bounds checking on a text source.
 *
 * @param source valid text source under test
 * @param expected ground-truth byte contents
 */
static inline void verify_source_reads(TextSource source, ByteSlice expected) {
    TEST_ASSERT(text_source_read_bytes(source, byte_offset(0), 0, nullptr) == STATUS_OK);
    TEST_ASSERT(
        text_source_read_bytes(source, byte_offset(expected.len + 1U), 0, nullptr)
        == STATUS_ERR_INVALID
    );
    if (expected.len == 0) {
        u8 single = 0;
        TEST_ASSERT(
            text_source_read_bytes(source, byte_offset(0), 1U, &single) == STATUS_ERR_INVALID
        );
        return;
    }
    u8* buffer = nullptr;
    TEST_ASSERT(allocator_array(test_allocator(), u8, expected.len, &buffer) == STATUS_OK);
    TEST_ASSERT(text_source_read_bytes(source, byte_offset(0), expected.len, buffer) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(buffer, expected.len), expected));
    TEST_ASSERT(
        text_source_read_bytes(source, byte_offset(expected.len), 1U, buffer) == STATUS_ERR_INVALID
    );
    allocator_free(test_allocator(), buffer, expected.len);
}

/**
 * verify forward chunk_at and backward chunk_before full reassembly against expected bytes.
 *
 * @param source valid text source under test
 * @param expected ground-truth byte contents
 */
static inline void verify_source_chunks(TextSource source, ByteSlice expected) {
    ByteOffset eof_start = byte_offset(0);
    TEST_ASSERT(
        slice_is_empty(text_source_chunk_at(source, byte_offset(expected.len), &eof_start))
    );
    TEST_ASSERT(eof_start.raw == expected.len);
    ByteOffset zero_start = byte_offset(99);
    TEST_ASSERT(slice_is_empty(text_source_chunk_before(source, byte_offset(0), &zero_start)));
    TEST_ASSERT(zero_start.raw == 0);
    if (expected.len == 0) {
        return;
    }

    u8* rebuilt = nullptr;
    TEST_ASSERT(allocator_array(test_allocator(), u8, expected.len, &rebuilt) == STATUS_OK);
    u64 forward_pos = 0;
    while (forward_pos < expected.len) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(source, byte_offset(forward_pos), &chunk_start);
        TEST_ASSERT(!slice_is_empty(chunk));
        TEST_ASSERT(chunk_start.raw <= forward_pos);
        u64 skip = forward_pos - chunk_start.raw;
        TEST_ASSERT(skip < chunk.len);
        u64 copy_len = chunk.len - skip;
        TEST_ASSERT(forward_pos + copy_len <= expected.len);
        memcpy(rebuilt + forward_pos, chunk.ptr + skip, static_cast(usize, copy_len));
        forward_pos += copy_len;
    }
    TEST_ASSERT(slice_eq(slice_from_parts(rebuilt, expected.len), expected));

    u64 backward_pos = expected.len;
    while (backward_pos > 0) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_before(source, byte_offset(backward_pos), &chunk_start);
        TEST_ASSERT(!slice_is_empty(chunk));
        TEST_ASSERT(chunk_start.raw + chunk.len == backward_pos);
        memcpy(rebuilt + chunk_start.raw, chunk.ptr, static_cast(usize, chunk.len));
        backward_pos = chunk_start.raw;
    }
    TEST_ASSERT(slice_eq(slice_from_parts(rebuilt, expected.len), expected));
    allocator_free(test_allocator(), rebuilt, expected.len);
}

/**
 * verify UTF-8 codepoint floor and ceil snapping invariants across all offsets.
 *
 * @param source valid text source under test
 * @param expected ground-truth byte contents
 */
static inline void verify_source_utf8_snap(TextSource source, ByteSlice expected) {
    TEST_ASSERT(text_source_snap_floor(source, byte_offset(0)).raw == 0);
    TEST_ASSERT(text_source_snap_ceil(source, byte_offset(0)).raw == 0);
    TEST_ASSERT(
        text_source_snap_floor(source, byte_offset(expected.len + 10U)).raw == expected.len
    );
    TEST_ASSERT(text_source_snap_ceil(source, byte_offset(expected.len + 10U)).raw == expected.len);

    for (u64 offset = 0; offset <= expected.len; offset += 1U) {
        ByteOffset floor_pos = text_source_snap_floor(source, byte_offset(offset));
        ByteOffset ceil_pos = text_source_snap_ceil(source, byte_offset(offset));
        TEST_ASSERT(floor_pos.raw <= offset && offset <= ceil_pos.raw);
        TEST_ASSERT(ceil_pos.raw <= expected.len);
        TEST_ASSERT(text_source_snap_floor(source, floor_pos).raw == floor_pos.raw);
        TEST_ASSERT(text_source_snap_ceil(source, ceil_pos).raw == ceil_pos.raw);
        if (floor_pos.raw < expected.len) {
            TEST_ASSERT((expected.ptr[floor_pos.raw] & 0xC0U) != 0x80U);
        }
        if (ceil_pos.raw < expected.len) {
            TEST_ASSERT((expected.ptr[ceil_pos.raw] & 0xC0U) != 0x80U);
        }
    }
}

/**
 * run the full Liskov contract suite against any TextSource implementation.
 *
 * @param source valid text source under test
 * @param expected ground-truth byte contents expected from source
 */
static inline void verify_text_source_contract(TextSource source, ByteSlice expected) {
    TEST_ASSERT(text_source_is_valid(source));
    verify_source_lines(source, expected);
    verify_source_reads(source, expected);
    verify_source_chunks(source, expected);
    verify_source_utf8_snap(source, expected);
}

/**
 * run the Liskov contract suite against any HighlightProvider implementation.
 *
 * @param provider valid highlight provider handle under test
 * @param buffer non-null buffer supplying source bytes for the provider
 */
static inline void verify_highlight_contract(HighlightProvider provider, const Buffer* buffer) {
    TEST_ASSERT(highlight_provider_is_valid(provider));
    TEST_ASSERT(buffer != nullptr);
    u64 total = buffer_total_bytes(buffer);

    highlight_provider_reset(provider);
    highlight_provider_want(provider, total);
    SyntaxBudget step = { .max_lines = 4U, .deadline_ns = 0 };
    u64 iterations = 0;
    while (highlight_provider_has_work(provider)) {
        TEST_ASSERT(highlight_provider_advance(provider, buffer, step) == STATUS_OK);
        iterations += 1U;
        TEST_ASSERT(iterations < 10000U);
    }

    ByteRange full = { .start = byte_offset(0), .end = byte_offset(total + 1U) };
    HighlightCollectResult collected = highlight_provider_collect(provider, buffer, full);
    TEST_ASSERT(collected.status == STATUS_OK);
    u64 prev_end = 0;
    for (u64 index = 0; index < collected.count; index += 1U) {
        const SyntaxSpan* span = &collected.spans[index];
        TEST_ASSERT(span->start >= prev_end);
        TEST_ASSERT(span->start < span->end);
        TEST_ASSERT(span->end <= total);
        prev_end = span->end;
    }

    highlight_provider_reset(provider);
    highlight_provider_want_all(provider);
    iterations = 0;
    while (!highlight_provider_is_clean(provider)) {
        TEST_ASSERT(highlight_provider_advance(provider, buffer, step) == STATUS_OK);
        iterations += 1U;
        TEST_ASSERT(iterations < 10000U);
    }
    TEST_ASSERT(!highlight_provider_has_work(provider));
}
