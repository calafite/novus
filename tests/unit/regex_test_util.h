/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-27
 */
#pragma once

#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex.h"

#include <stdint.h>

typedef struct {
    Buffer* buf;
    RegexText text;
} RegexFixture;

static inline void regex_fixture_init(RegexFixture* fx, ByteSlice text, uint64_t chunk) {
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &fx->buf) == STATUS_OK);
    if (chunk == 0 || chunk >= text.len) {
        if (text.len > 0) {
            UndoId id = UNDO_NULL;
            TEST_ASSERT(
                buffer_apply_edit(fx->buf, 0, 0, text, slice_empty(), slice_empty(), &id)
                == STATUS_OK
            );
        }
    } else {
        uint64_t count = (text.len + chunk - 1) / chunk;
        for (uint64_t k = count; k > 0; k -= 1) {
            uint64_t start = (k - 1) * chunk;
            uint64_t end = start + chunk < text.len ? start + chunk : text.len;
            UndoId id = UNDO_NULL;
            TEST_ASSERT(
                buffer_apply_edit(
                    fx->buf, 0, 0, slice_sub(text, start, end), slice_empty(), slice_empty(), &id
                )
                == STATUS_OK
            );
        }
    }
    TEST_ASSERT(buffer_total_bytes(fx->buf) == text.len);
    fx->text = (RegexText){ .tree = buffer_pieces(fx->buf), .root = buffer_active_root(fx->buf) };
}

static inline void regex_fixture_destroy(RegexFixture* fx) {
    buffer_destroy(fx->buf);
}

static inline uint64_t regex_fixture_chunk_count(const RegexFixture* fx) {
    PieceCursor cur;
    piece_cursor_seek(&cur, fx->text.tree, fx->text.root, 0);
    ByteSlice chunk = slice_empty();
    uint64_t n = 0;
    while (piece_cursor_next_chunk(&cur, &chunk)) {
        n += 1;
    }
    return n;
}
