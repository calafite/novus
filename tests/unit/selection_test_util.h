/*
 * author: Walter Linhares
 * created: 2026-10-11
 * modified: 2026-12-29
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

#include <stdio.h>

#define SELS(...) \
    (const Selection[]){ __VA_ARGS__ }, \
        (sizeof((const Selection[]){ __VA_ARGS__ }) / sizeof(Selection))

/**
 * construct a forward selection spanning start to end.
 *
 * @param start anchor byte offset
 * @param end head byte offset
 * @return forward selection value
 */
static inline Selection fwd(u64 start, u64 end) {
    return (Selection){ .anchor = start, .head = end };
}

/**
 * construct a backward selection spanning start to end.
 *
 * @param start head byte offset
 * @param end anchor byte offset
 * @return backward selection value
 */
static inline Selection bwd(u64 start, u64 end) {
    return (Selection){ .anchor = end, .head = start };
}

/**
 * construct a zero-width point selection at the given offset.
 *
 * @param offset byte offset for both anchor and head
 * @return empty selection positioned at offset
 */
static inline Selection pt(u64 offset) {
    return sel_point(offset);
}

/**
 * create a buffer populated with raw byte content.
 *
 * @param buf_out output pointer receiving the newly created buffer
 * @param text byte slice to insert when non-empty
 */
static inline void buf_from_bytes(Buffer** buf_out, ByteSlice text) {
    TEST_ASSERT(buffer_create_empty(test_allocator(), buf_out) == STATUS_OK);
    Buffer* buffer = *buf_out;
    if (text.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(buffer, (BufferApplySpec){ .text = text }, nullptr) == STATUS_OK
        );
    }
}

/**
 * create a buffer populated with a null-terminated C string.
 *
 * @param buf_out output pointer receiving the newly created buffer
 * @param text string content to insert
 */
static inline void buf_from(Buffer** buf_out, const char* text) {
    buf_from_bytes(buf_out, slice_from_cstr(text));
}

/**
 * assert that a buffer's bytes match the expected C string, reporting line on mismatch.
 *
 * @param line source line number reported on failure
 * @param buffer buffer whose contents are checked
 * @param expected expected null-terminated string content
 */
static inline void expect_text_at(u32 line, const Buffer* buffer, const char* expected) {
    ByteSlice want = slice_from_cstr(expected);
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &got) == STATUS_OK);
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(byte_buffer_resize(got, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(buffer, 0, total, byte_buffer_mutable_data(got)) == STATUS_OK);
    }
    bool ok = total == want.len && (want.len == 0 || slice_eq(byte_buffer_slice(got), want));
    if (!ok) {
        const u8* got_data = byte_buffer_data(got);
        fprintf(stderr, "text mismatch at line %u: got '", line);
        for (u64 index = 0; index < total; index += 1U) {
            bool plain = got_data[index] >= 0x20 && got_data[index] < 0x7F;
            if (plain) {
                fprintf(stderr, "%c", got_data[index]);
            } else {
                fprintf(stderr, "\\x%02x", got_data[index]);
            }
        }
        fprintf(stderr, "'\n");
        test_fail_at(__FILE__, line, "expect_text");
    }
    byte_buffer_destroy(got);
}

#define expect_text(buf, expected) expect_text_at(static_cast(u32, __LINE__), buf, expected)

/**
 * allocate a selection set and populate it with the given selections and primary index.
 *
 * @param out_set output pointer receiving the newly created selection set
 * @param sels array of selections to push in order
 * @param count number of entries in sels
 * @param primary primary selection index when count is non-zero
 */
static inline void set_fill(SelectionSet** out_set, const Selection* sels, u64 count, u64 primary) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(test_allocator(), &set) == STATUS_OK);
    for (u64 index = 0; index < count; index += 1U) {
        TEST_ASSERT(sel_set_push(set, sels[index]) == STATUS_OK);
    }
    if (count > 0) {
        sel_set_set_primary(set, primary);
    }
    *out_set = set;
}

/**
 * assert that a normalized selection set matches the expected ranges, reporting line on mismatch.
 *
 * @param line source line number reported on failure
 * @param set selection set to verify
 * @param expected array of expected selections
 * @param count number of entries in expected
 */
static inline void expect_set_at(
    u32 line,
    const SelectionSet* set,
    const Selection* expected,
    u64 count
) {
    bool ok = sel_set_count(set) == count && sel_set_is_normalized(set);
    for (u64 index = 0; ok && index < count; index += 1U) {
        const Selection got = sel_set_items(set)[index];
        ok = got.anchor == expected[index].anchor && got.head == expected[index].head;
    }
    if (!ok) {
        fprintf(
            stderr, "selection mismatch at line %u: got %llu sels:", line,
            static_cast(unsigned long long, sel_set_count(set))
        );
        for (u64 index = 0; index < sel_set_count(set); index += 1U) {
            fprintf(
                stderr, " (%llu,%llu)",
                static_cast(unsigned long long, sel_set_items(set)[index].anchor),
                static_cast(unsigned long long, sel_set_items(set)[index].head)
            );
        }
        fprintf(stderr, "\n");
        test_fail_at(__FILE__, line, "expect_set");
    }
}

#define expect_set(set, ...) expect_set_at(static_cast(u32, __LINE__), set, __VA_ARGS__)

/**
 * build a default motion context for the given buffer using unicode width and tabstop four.
 *
 * @param buffer target buffer for motion queries
 * @return initialized motion context
 */
static inline MotionCtx make_ctx(const Buffer* buffer) {
    return (MotionCtx){ .buf = buffer, .tabstop = 4, .width_mode = WIDTH_MODE_UNICODE };
}

/**
 * decode the selection set saved on the last undo step into the output set.
 *
 * @param buffer buffer owning the undo tree
 * @param steps byte buffer of undo step records
 * @param out destination selection set populated from the step snapshot
 * @return true when a step existed and its selection snapshot decoded cleanly
 */
static inline bool restored_set(const Buffer* buffer, const ByteBuffer* steps, SelectionSet* out) {
    u64 count = byte_buffer_length(steps) / static_cast(u64, sizeof(UndoStep));
    if (count == 0) {
        return false;
    }
    const UndoStep* step_items = reinterpret_cast(const UndoStep*, byte_buffer_data(steps));
    const UndoStep* last = &step_items[count - 1];
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buffer), last->node_id);
    ByteSlice blob = undo_node_post_selection(node);
    if (last->is_inverse) {
        blob = undo_node_pre_selection(node);
    }
    return sel_set_decode(out, blob) == STATUS_OK;
}
