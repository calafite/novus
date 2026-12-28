/*
 * author: Walter Linhares
 * created: 2026-10-11
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>

#define SELS(...) \
    (const Selection[]){ __VA_ARGS__ }, \
        (sizeof((const Selection[]){ __VA_ARGS__ }) / sizeof(Selection))

static inline Selection fwd(uint64_t start, uint64_t end) {
    return (Selection){ .anchor = start, .head = end };
}

static inline Selection bwd(uint64_t start, uint64_t end) {
    return (Selection){ .anchor = end, .head = start };
}

static inline Selection pt(uint64_t pos) {
    return sel_point(pos);
}

static inline void buf_from_bytes(Buffer** buf_out, ByteSlice text) {
    TEST_ASSERT(buffer_create_empty(allocator_heap(), buf_out) == STATUS_OK);
    Buffer* buf = *buf_out;
    if (text.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(buf, (BufferApplySpec){ .text = text }, nullptr) == STATUS_OK
        );
    }
}

static inline void buf_from(Buffer** buf_out, const char* text) {
    buf_from_bytes(buf_out, slice_from_cstr(text));
}

static inline void expect_text_at(uint32_t line, const Buffer* buf, const char* expected) {
    ByteSlice want = slice_from_cstr(expected);
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &got) == STATUS_OK);
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(byte_buffer_resize(got, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(buf, 0, total, byte_buffer_mutable_data(got)) == STATUS_OK);
    }
    bool ok = total == want.len && (want.len == 0 || slice_eq(byte_buffer_slice(got), want));
    if (!ok) {
        const u8* got_data = byte_buffer_data(got);
        fprintf(stderr, "text mismatch at line %u: got '", line);
        for (uint64_t i = 0; i < total; i += 1) {
            bool plain = got_data[i] >= 0x20 && got_data[i] < 0x7F;
            fprintf(stderr, plain ? "%c" : "\\x%02x", got_data[i]);
        }
        fprintf(stderr, "'\n");
        test_fail_at(__FILE__, line, "expect_text");
    }
    byte_buffer_destroy(got);
}

#define expect_text(buf, expected) expect_text_at((uint32_t)__LINE__, buf, expected)

static inline void set_fill(
    SelectionSet** out_set,
    const Selection* sels,
    uint64_t count,
    uint64_t primary
) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (uint64_t i = 0; i < count; i += 1) {
        TEST_ASSERT(sel_set_push(set, sels[i]) == STATUS_OK);
    }
    if (count > 0) {
        sel_set_set_primary(set, primary);
    }
    *out_set = set;
}

static inline void expect_set_at(
    uint32_t line,
    const SelectionSet* set,
    const Selection* expected,
    uint64_t count
) {
    bool ok = sel_set_count(set) == count && sel_set_is_normalized(set);
    for (uint64_t i = 0; ok && i < count; i += 1) {
        const Selection got = sel_set_items(set)[i];
        ok = got.anchor == expected[i].anchor && got.head == expected[i].head;
    }
    if (!ok) {
        fprintf(
            stderr, "selection mismatch at line %u: got %llu sels:", line,
            (unsigned long long)sel_set_count(set)
        );
        for (uint64_t i = 0; i < sel_set_count(set); i += 1) {
            fprintf(
                stderr, " (%llu,%llu)", (unsigned long long)sel_set_items(set)[i].anchor,
                (unsigned long long)sel_set_items(set)[i].head
            );
        }
        fprintf(stderr, "\n");
        test_fail_at(__FILE__, line, "expect_set");
    }
}

#define expect_set(set, ...) expect_set_at((uint32_t)__LINE__, set, __VA_ARGS__)

static inline MotionCtx make_ctx(const Buffer* buf) {
    return (MotionCtx){ .buf = buf, .tabstop = 4, .width_mode = WIDTH_MODE_UNICODE };
}

static inline bool restored_set(const Buffer* buf, const ByteBuffer* steps, SelectionSet* out) {
    uint64_t count = byte_buffer_length(steps) / (uint64_t)sizeof(UndoStep);
    if (count == 0) {
        return false;
    }
    const UndoStep* last = &((const UndoStep*)byte_buffer_data(steps))[count - 1];
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), last->node_id);
    ByteSlice blob =
        last->is_inverse ? undo_node_pre_selection(node) : undo_node_post_selection(node);
    return sel_set_decode(out, blob) == STATUS_OK;
}
