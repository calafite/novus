/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-29
 */
#pragma once

#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct {
    Buffer* buf;
    TextSource text;
} RegexFixture;

/**
 * initialize a buffer-backed regex test fixture optionally split into fixed-size chunks.
 *
 * @param fixture output fixture owning the created buffer
 * @param text initial UTF-8 or raw byte content to load
 * @param chunk maximum byte size per inserted piece, or zero for a single piece
 */
static inline void regex_fixture_init(RegexFixture* fixture, ByteSlice text, u64 chunk) {
    TEST_ASSERT(buffer_create_empty(test_allocator(), &fixture->buf) == STATUS_OK);
    if (chunk == 0 || chunk >= text.len) {
        if (text.len > 0) {
            UndoId id = UNDO_NULL;
            TEST_ASSERT(
                buffer_apply_edit(fixture->buf, (BufferApplySpec){ .text = text }, &id) == STATUS_OK
            );
        }
    } else {
        u64 count = (text.len + chunk - 1) / chunk;
        for (u64 index = count; index > 0; index -= 1) {
            u64 start = (index - 1) * chunk;
            u64 end = text.len;
            if (start + chunk < text.len) {
                end = start + chunk;
            }
            UndoId id = UNDO_NULL;
            TEST_ASSERT(
                buffer_apply_edit(
                    fixture->buf, (BufferApplySpec){ .text = slice_sub(text, start, end) }, &id
                )
                == STATUS_OK
            );
        }
    }
    TEST_ASSERT(buffer_total_bytes(fixture->buf) == text.len);
    fixture->text = buffer_text_source(fixture->buf);
}

/**
 * release the buffer owned by a regex test fixture.
 *
 * @param fixture fixture previously initialized with regex_fixture_init
 */
static inline void regex_fixture_destroy(RegexFixture* fixture) {
    buffer_destroy(fixture->buf);
}

/**
 * count the contiguous chunks exposed by the fixture text source.
 *
 * @param fixture initialized regex fixture to inspect
 * @return number of non-empty chunks traversed from offset zero to end
 */
static inline u64 regex_fixture_chunk_count(const RegexFixture* fixture) {
    u64 total = text_source_total_bytes(fixture->text);
    u64 offset = 0;
    u64 count = 0;
    while (offset < total) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(fixture->text, byte_offset(offset), &chunk_start);
        if (chunk.len == 0) {
            break;
        }
        offset = chunk_start.raw + chunk.len;
        count += 1;
    }
    return count;
}
