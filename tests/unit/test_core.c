/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-31
 */
#include "contract_test_util.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/clock.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/scheduler.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "test_harness.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    u64 src_offset;
    u64 subtree_bytes;
    u64 subtree_lines;
    NodeId left;
    NodeId right;
    u32 piece_len;
    u32 piece_lines;
    u32 gen_stamp;
    u8 height;
    u8 source_kind;
} TestPieceNode;

static_assert(sizeof(TestPieceNode) == 48);
static_assert(sizeof(ExecStatus) == 1);
static_assert(sizeof(i8) == 1 && static_cast(i8, -1) < 0);
static_assert(sizeof(i16) == 2 && static_cast(i16, -1) < 0);
static_assert(sizeof(i32) == 4 && static_cast(i32, -1) < 0);
static_assert(sizeof(i64) == 8 && static_cast(i64, -1) < 0);
static_assert(sizeof(u8) == 1 && static_cast(u8, -1) > 0);
static_assert(sizeof(u16) == 2 && static_cast(u16, -1) > 0);
static_assert(sizeof(u32) == 4 && static_cast(u32, -1) > 0);
static_assert(sizeof(u64) == 8 && static_cast(u64, -1) > 0);
static_assert(sizeof(usize) == sizeof(void*) && static_cast(usize, -1) > 0);
static_assert(sizeof(isize) == sizeof(void*) && static_cast(isize, -1) < 0);
static_assert(sizeof(uptr) == sizeof(void*) && static_cast(uptr, -1) > 0);
static_assert(sizeof(iptr) == sizeof(void*) && static_cast(iptr, -1) < 0);
static_assert(sizeof(f32) == 4);
static_assert(sizeof(f64) == 8);

/**
 * verify primitive cast macros, NodeId helpers, narrowing helpers, and bit math utilities.
 */
static void test_types_and_helpers(void) {
    u64 wide_value = 42;
    u32 narrowed_value = static_cast(u32, wide_value);
    TEST_ASSERT(narrowed_value == 42U);

    u8 sample_bytes[4] = { 1, 2, 3, 4 };
    uptr address = reinterpret_cast(uptr, sample_bytes);
    TEST_ASSERT(reinterpret_cast(u8*, address) == sample_bytes);

    const u8* read_only = sample_bytes;
    u8* writable = const_cast(u8*, read_only);
    writable[0] = 9;
    TEST_ASSERT(sample_bytes[0] == 9);
    sample_bytes[0] = 1;

    TEST_ASSERT(NODE_NULL.raw == 0);
    TEST_ASSERT(node_id_is_null(NODE_NULL));

    NodeId id_one = { .raw = 1 };
    NodeId id_one_copy = { .raw = 1 };
    NodeId id_two = { .raw = 2 };
    TEST_ASSERT(!node_id_is_null(id_one));
    TEST_ASSERT(node_id_eq(id_one, id_one_copy));
    TEST_ASSERT(!node_id_eq(id_one, id_two));

    TEST_ASSERT(u8_from_u32(0) == 0);
    TEST_ASSERT(u8_from_u32(UINT8_MAX) == UINT8_MAX);
    TEST_ASSERT(u8_from_u64(UINT8_MAX) == UINT8_MAX);
    TEST_ASSERT(u16_from_u32(UINT16_MAX) == UINT16_MAX);
    TEST_ASSERT(u16_from_u64(UINT16_MAX) == UINT16_MAX);
    TEST_ASSERT(u32_from_u64(UINT32_MAX) == UINT32_MAX);
    TEST_ASSERT(i32_from_u64(INT32_MAX) == INT32_MAX);

    TEST_ASSERT(!is_pow2_u32(0));
    TEST_ASSERT(is_pow2_u32(1));
    TEST_ASSERT(is_pow2_u32(64));
    TEST_ASSERT(!is_pow2_u32(6));
    TEST_ASSERT(!is_pow2_u64(0));
    TEST_ASSERT(is_pow2_u64(1));
    TEST_ASSERT(is_pow2_u64(2));
    TEST_ASSERT(!is_pow2_u64(3));
    TEST_ASSERT(is_pow2_u64(4));
    TEST_ASSERT(!is_pow2_u64(6));
    TEST_ASSERT(is_pow2_u64(64));
    TEST_ASSERT(is_pow2_u64(static_cast(u64, 1) << 31));

    TEST_ASSERT(min_u32(3, 9) == 3);
    TEST_ASSERT(max_u32(3, 9) == 9);
    TEST_ASSERT(min_u64(100, 50) == 50);
    TEST_ASSERT(max_u64(100, 50) == 100);
}

/**
 * verify ByteSlice comparison, prefix/suffix, slicing, and byte-search operations.
 */
static void test_slice_operations(void) {
    ByteSlice empty = slice_empty();
    TEST_ASSERT(empty.ptr == nullptr);
    TEST_ASSERT(empty.len == 0);

    ByteSlice empty_cstr = slice_from_cstr("");
    TEST_ASSERT(slice_eq(empty, empty));
    TEST_ASSERT(slice_eq(empty, empty_cstr));
    TEST_ASSERT(slice_starts_with(empty, empty));
    TEST_ASSERT(slice_ends_with(empty, empty));

    ByteSlice sub_empty = slice_sub(empty, 0, 0);
    TEST_ASSERT(sub_empty.ptr == nullptr);
    TEST_ASSERT(sub_empty.len == 0);

    u64 idx = 99;
    TEST_ASSERT(!slice_find_byte(empty, 'a', &idx));
    TEST_ASSERT(idx == 99);

    ByteSlice hello = slice_from_cstr("hello-novus");
    TEST_ASSERT(hello.len == 11);
    TEST_ASSERT(slice_eq(hello, slice_from_cstr("hello-novus")));
    TEST_ASSERT(!slice_eq(hello, slice_from_cstr("hello-novux")));
    TEST_ASSERT(!slice_eq(hello, slice_from_cstr("hello")));

    TEST_ASSERT(slice_starts_with(hello, slice_from_cstr("hello")));
    TEST_ASSERT(slice_starts_with(hello, empty));
    TEST_ASSERT(!slice_starts_with(hello, slice_from_cstr("hello-novus-extra")));
    TEST_ASSERT(!slice_starts_with(hello, slice_from_cstr("hellx")));

    TEST_ASSERT(slice_ends_with(hello, slice_from_cstr("novus")));
    TEST_ASSERT(slice_ends_with(hello, empty));
    TEST_ASSERT(!slice_ends_with(hello, slice_from_cstr("hello-novus-extra")));
    TEST_ASSERT(!slice_ends_with(hello, slice_from_cstr("novux")));

    ByteSlice mid = slice_sub(hello, 6, 11);
    TEST_ASSERT(slice_eq(mid, slice_from_cstr("novus")));
    TEST_ASSERT(slice_eq(slice_drop(hello, 6), slice_from_cstr("novus")));
    TEST_ASSERT(slice_eq(slice_drop(hello, 50), empty));
    TEST_ASSERT(slice_eq(slice_take(hello, 5), slice_from_cstr("hello")));
    TEST_ASSERT(slice_eq(slice_take(hello, 50), hello));

    TEST_ASSERT(slice_find_byte(hello, '-', &idx));
    TEST_ASSERT(idx == 5);
    TEST_ASSERT(slice_find_byte(hello, 'l', &idx));
    TEST_ASSERT(idx == 2);
    TEST_ASSERT(!slice_find_byte(hello, 'z', &idx));

    u8 raw_buf[4] = { 'a', 0, 'b', 'c' };
    MutByteSlice mut_slice = { .ptr = raw_buf, .len = 4 };
    ByteSlice bin_slice = slice_from_mut(mut_slice);
    TEST_ASSERT(bin_slice.len == 4);
    TEST_ASSERT(slice_find_byte(bin_slice, 0, &idx));
    TEST_ASSERT(idx == 1);
    TEST_ASSERT(slice_find_byte(bin_slice, 'c', &idx));
    TEST_ASSERT(idx == 3);
}

/**
 * exercise arena growth across chunks, mark/rewind restoration, reuse, and reset.
 *
 * @param arena growable arena already populated with initial allocations
 * @param initial first allocation pointer whose bytes must remain intact after rewind
 */
static void check_arena_rewind(Arena* arena, const void* initial) {
    ArenaMark mark = arena_mark(arena);
    u64 used_at_mark = arena_bytes_used(arena);
    TEST_ASSERT(used_at_mark > 0);

    void* block64 = nullptr;
    TEST_ASSERT(arena_alloc(arena, 100, 64, &block64) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, block64) & 63U) == 0);
    core_memset(block64, 0xCC, 100);

    void* extra = nullptr;
    TEST_ASSERT(arena_alloc(arena, 80, 16, &extra) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, extra) & 15U) == 0);
    core_memset(extra, 0xDD, 80);
    TEST_ASSERT(arena_bytes_used(arena) > used_at_mark);

    arena_rewind(arena, mark);
    TEST_ASSERT(arena_bytes_used(arena) == used_at_mark);

    const u8* check_bytes = static_cast(const u8*, initial);
    for (u32 index = 0; index < 5; index += 1) {
        TEST_ASSERT(check_bytes[index] == 0xAA);
    }

    void* reused_big = nullptr;
    TEST_ASSERT(arena_alloc(arena, 96, 64, &reused_big) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, reused_big) & 63U) == 0);
    core_memset(reused_big, 0xEE, 96);

    arena_reset(arena);
    TEST_ASSERT(arena_bytes_used(arena) == 0);

    void* after_reset = nullptr;
    TEST_ASSERT(arena_alloc(arena, 48, 8, &after_reset) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, after_reset) & 7U) == 0);
    core_memset(after_reset, 0x55, 48);
}

/**
 * verify growable arena validation, alignment, zeroing, mark/rewind, and reset.
 */
static void test_arena_growable(void) {
    Arena* arena = reinterpret_cast(Arena*, static_cast(uptr, 1));
    TEST_ASSERT(arena_create(0, &arena) == STATUS_ERR_INVALID);
    TEST_ASSERT(arena == nullptr);
    TEST_ASSERT(arena_create(64, nullptr) == STATUS_ERR_INVALID);
    arena_destroy(nullptr);
    TEST_ASSERT(arena_create(64, &arena) == STATUS_OK);
    TEST_ASSERT(arena != nullptr);
    TEST_ASSERT(arena_bytes_used(arena) == 0);

    void* zero_ptr = reinterpret_cast(void*, static_cast(uptr, 1));
    TEST_ASSERT(arena_alloc(arena, 0, 16, &zero_ptr) == STATUS_OK);
    TEST_ASSERT(zero_ptr == nullptr);

    void* block1 = nullptr;
    TEST_ASSERT(arena_alloc(arena, 5, 1, &block1) == STATUS_OK);
    TEST_ASSERT(block1 != nullptr);
    core_memset(block1, 0xAA, 5);

    void* block8 = nullptr;
    TEST_ASSERT(arena_alloc(arena, 12, 8, &block8) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, block8) & 7U) == 0);
    core_memset(block8, 0xBB, 12);

    void* block16 = nullptr;
    TEST_ASSERT(arena_alloc_zero(arena, 16, 16, &block16) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, block16) & 15U) == 0);
    const u8* bytes16 = static_cast(const u8*, block16);
    for (u32 index = 0; index < 16; index += 1) {
        TEST_ASSERT(bytes16[index] == 0);
    }

    check_arena_rewind(arena, block1);
    arena_destroy(arena);
}

/**
 * verify fixed-buffer arena slice copying, c-string pushing, embedded-NUL rejection, and rewind.
 *
 * @param arena fixed-buffer arena under test
 * @param backing backing byte buffer used for sentinel slice checks
 */
static void check_arena_fixed_cstr(Arena* arena, u8* backing) {
    ArenaMark mark = arena_mark(arena);
    ByteSlice copied = slice_empty();
    TEST_ASSERT(arena_copy_slice(arena, slice_from_cstr("hi"), &copied) == STATUS_OK);
    TEST_ASSERT(slice_eq(copied, slice_from_cstr("hi")));

    ByteSlice empty_copied = { .ptr = backing, .len = 1 };
    TEST_ASSERT(arena_copy_slice(arena, slice_empty(), &empty_copied) == STATUS_OK);
    TEST_ASSERT(empty_copied.ptr == nullptr);
    TEST_ASSERT(empty_copied.len == 0);

    const char* cstr = nullptr;
    TEST_ASSERT(arena_push_cstr(arena, slice_from_cstr("abc"), &cstr) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_cstr(cstr), slice_from_cstr("abc")));

    const char* empty_cstr = nullptr;
    TEST_ASSERT(arena_push_cstr(arena, slice_empty(), &empty_cstr) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_cstr(empty_cstr), slice_from_cstr("")));

    u8 bad_bytes[3] = { 'x', 0, 'y' };
    u64 used_before = arena_bytes_used(arena);
    const char* sentinel = reinterpret_cast(const char*, static_cast(uptr, 1));
    const char* bad_cstr = sentinel;
    TEST_ASSERT(
        arena_push_cstr(arena, slice_from_parts(bad_bytes, 3), &bad_cstr) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(bad_cstr == sentinel);
    TEST_ASSERT(arena_bytes_used(arena) == used_before);

    void* out = nullptr;
    arena_rewind(arena, mark);
    TEST_ASSERT(arena_alloc(arena, 16, 1, &out) == STATUS_OK);
}

/**
 * verify fixed-buffer arena validation, unaligned backing handling, OOM, and c-string helpers.
 */
static void test_arena_fixed_cstr(void) {
    Arena* invalid_arena = reinterpret_cast(Arena*, static_cast(uptr, 1));
    TEST_ASSERT(
        arena_create_fixed((MutByteSlice){ .ptr = nullptr, .len = 0 }, &invalid_arena)
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(invalid_arena == nullptr);

    invalid_arena = reinterpret_cast(Arena*, static_cast(uptr, 1));
    TEST_ASSERT(
        arena_create_fixed((MutByteSlice){ .ptr = nullptr, .len = 128 }, &invalid_arena)
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(invalid_arena == nullptr);

    u8 tiny[16] = { 0 };
    invalid_arena = reinterpret_cast(Arena*, static_cast(uptr, 1));
    TEST_ASSERT(
        arena_create_fixed((MutByteSlice){ .ptr = tiny, .len = sizeof(tiny) }, &invalid_arena)
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(invalid_arena == nullptr);

    TEST_ASSERT(
        arena_create_fixed((MutByteSlice){ .ptr = tiny, .len = sizeof(tiny) }, nullptr)
        == STATUS_ERR_INVALID
    );

    alignas(64) u8 raw[144] = { 0 };
    Arena* buf_arena = nullptr;
    TEST_ASSERT(
        arena_create_fixed((MutByteSlice){ .ptr = raw + 3, .len = sizeof(raw) - 3 }, &buf_arena)
        == STATUS_OK
    );
    TEST_ASSERT(buf_arena != nullptr);

    void* zero_out = reinterpret_cast(void*, static_cast(uptr, 1));
    TEST_ASSERT(arena_alloc(buf_arena, 0, 8, &zero_out) == STATUS_OK);
    TEST_ASSERT(zero_out == nullptr);

    void* aligned = nullptr;
    TEST_ASSERT(arena_alloc(buf_arena, 16, 16, &aligned) == STATUS_OK);
    TEST_ASSERT((reinterpret_cast(uptr, aligned) & 15U) == 0);
    TEST_ASSERT(static_cast(u8*, aligned) >= raw + 3);
    core_memset(aligned, 0x11, 16);

    void* out = nullptr;
    TEST_ASSERT(arena_alloc(buf_arena, 128, 1, &out) == STATUS_ERR_OOM);
    check_arena_fixed_cstr(buf_arena, raw);
    arena_reset(buf_arena);
    TEST_ASSERT(arena_bytes_used(buf_arena) == 0);
    arena_destroy(buf_arena);
}

/**
 * exercise SlabPool free-list LIFO reuse, zero-initialization on reuse, and reset.
 *
 * @param pool live slab pool populated with count elements
 * @param count number of elements allocated prior to calling this helper
 */
static void check_slab_reuse(SlabPool* pool, u32 count) {
    slab_free(pool, 5);
    slab_free(pool, 12);
    slab_free(pool, 27);
    TEST_ASSERT(slab_live_count(pool) == count - 3);
    TEST_ASSERT(!slab_is_live(pool, 5));
    TEST_ASSERT(!slab_is_live(pool, 12));
    TEST_ASSERT(!slab_is_live(pool, 27));
    TEST_ASSERT(slab_is_live(pool, 6));

    u32 slot1 = 0;
    u32 slot2 = 0;
    u32 slot3 = 0;
    TEST_ASSERT(slab_alloc(pool, &slot1) == STATUS_OK);
    TEST_ASSERT(slab_alloc(pool, &slot2) == STATUS_OK);
    TEST_ASSERT(slab_alloc(pool, &slot3) == STATUS_OK);
    TEST_ASSERT(slot1 == 27);
    TEST_ASSERT(slot2 == 12);
    TEST_ASSERT(slot3 == 5);
    TEST_ASSERT(slab_live_count(pool) == count);
    TEST_ASSERT(slab_is_live(pool, 27));
    TEST_ASSERT(slab_is_live(pool, 12));
    TEST_ASSERT(slab_is_live(pool, 5));

    const TestPieceNode* zeroed = static_cast(const TestPieceNode*, slab_get_const(pool, slot1));
    TEST_ASSERT(zeroed->src_offset == 0);
    TEST_ASSERT(zeroed->piece_len == 0);
    TEST_ASSERT(zeroed->gen_stamp == 0);

    slab_reset(pool);
    TEST_ASSERT(slab_live_count(pool) == 0);
    TEST_ASSERT(!slab_is_live(pool, 1));
    TEST_ASSERT(!slab_is_live(pool, 27));

    u32 first_after_reset = 0;
    TEST_ASSERT(slab_alloc(pool, &first_after_reset) == STATUS_OK);
    TEST_ASSERT(first_after_reset == 1);
    TEST_ASSERT(slab_live_count(pool) == 1);
}

/**
 * verify that reserved slots, freed ones included, are handed out without growing the pool again.
 */
static void test_slab_reserve(void) {
    TEST_ASSERT(slab_reserve(nullptr, 1) == STATUS_ERR_INVALID);
    SlabPool* pool = nullptr;
    SlabSpec spec = { .elem_size = 8, .elem_align = 8 };
    TEST_ASSERT(slab_create(test_allocator(), spec, &pool) == STATUS_OK);
    for (u32 round = 0; round < 3U; round += 1U) {
        TEST_ASSERT(slab_reserve(pool, 50) == STATUS_OK);
        u32 capacity = slab_capacity(pool);
        u32 first = 0;
        for (u32 index = 0; index < 50U; index += 1U) {
            u32 slot = 0;
            TEST_ASSERT(slab_alloc(pool, &slot) == STATUS_OK);
            if (index == 0) {
                first = slot;
            }
        }
        TEST_ASSERT(slab_capacity(pool) == capacity);
        slab_free(pool, first);
    }
    u32 capacity = slab_capacity(pool);
    u32 room = capacity - 1U - slab_live_count(pool);
    TEST_ASSERT(slab_reserve(pool, room) == STATUS_OK);
    TEST_ASSERT(slab_capacity(pool) == capacity);
    TEST_ASSERT(slab_reserve(pool, room + 1U) == STATUS_OK);
    TEST_ASSERT(slab_capacity(pool) > capacity);
    slab_destroy(pool);
}

/**
 * verify SlabPool creation validation, growth, alignment, free-list reuse, and reset.
 */
static void test_slab_pool(void) {
    Allocator heap = test_allocator();
    SlabPool* invalid_pool = reinterpret_cast(SlabPool*, static_cast(uptr, 1));
    SlabSpec base = { .elem_size = 8, .elem_align = 8, .initial_cap = 4 };
    TEST_ASSERT(slab_create((Allocator){ 0 }, base, &invalid_pool) == STATUS_ERR_INVALID);
    TEST_ASSERT(invalid_pool == nullptr);
    SlabSpec zero_size = { .elem_size = 0, .elem_align = 8, .initial_cap = 4 };
    TEST_ASSERT(slab_create(heap, zero_size, &invalid_pool) == STATUS_ERR_INVALID);
    SlabSpec odd_align = { .elem_size = 8, .elem_align = 3, .initial_cap = 4 };
    TEST_ASSERT(slab_create(heap, odd_align, &invalid_pool) == STATUS_ERR_INVALID);
    SlabSpec over_align = {
        .elem_size = 8,
        .elem_align = static_cast(u32, alignof(max_align_t)) * 2U,
        .initial_cap = 4,
    };
    TEST_ASSERT(slab_create(heap, over_align, &invalid_pool) == STATUS_ERR_INVALID);
    TEST_ASSERT(slab_create(heap, base, nullptr) == STATUS_ERR_INVALID);
    slab_destroy(nullptr);
    slab_reset(nullptr);
    TEST_ASSERT(!slab_is_live(nullptr, 1));
    TEST_ASSERT(slab_capacity(nullptr) == 0);
    TEST_ASSERT(slab_live_count(nullptr) == 0);

    SlabPool* pool = nullptr;
    SlabSpec node_spec = {
        .elem_size = static_cast(u32, sizeof(TestPieceNode)),
        .elem_align = static_cast(u32, alignof(TestPieceNode)),
        .initial_cap = 4,
    };
    TEST_ASSERT(slab_create(heap, node_spec, &pool) == STATUS_OK);
    TEST_ASSERT(pool != nullptr);
    TEST_ASSERT(slab_capacity(pool) == 4);
    TEST_ASSERT(slab_live_count(pool) == 0);
    TEST_ASSERT(!slab_is_live(pool, 0));
    TEST_ASSERT(!slab_is_live(pool, 1));
    TEST_ASSERT(slab_alloc(nullptr, nullptr) == STATUS_ERR_INVALID);

    constexpr u32 count = 40;
    u32 ids[count] = { 0 };
    for (u32 index = 0; index < count; index += 1) {
        TEST_ASSERT(slab_alloc(pool, &ids[index]) == STATUS_OK);
        TEST_ASSERT(ids[index] == index + 1);
        TEST_ASSERT(slab_is_live(pool, ids[index]));
        TestPieceNode* node = static_cast(TestPieceNode*, slab_get(pool, ids[index]));
        TEST_ASSERT((reinterpret_cast(uptr, node) % alignof(TestPieceNode)) == 0);
        TEST_ASSERT(node->src_offset == 0);
        TEST_ASSERT(node->piece_len == 0);
        node->src_offset = 1000 + static_cast(u64, index);
        node->piece_len = index * 7 + 1;
        node->gen_stamp = index;
    }
    TEST_ASSERT(slab_live_count(pool) == count);
    TEST_ASSERT(slab_capacity(pool) >= 64);

    for (u32 index = 0; index < count; index += 1) {
        const TestPieceNode* node =
            static_cast(const TestPieceNode*, slab_get_const(pool, ids[index]));
        TEST_ASSERT(node->src_offset == 1000 + static_cast(u64, index));
        TEST_ASSERT(node->piece_len == index * 7 + 1);
        TEST_ASSERT(node->gen_stamp == index);
    }

    check_slab_reuse(pool, count);
    slab_destroy(pool);
}

/**
 * verify ByteBuffer validation, append, resize zero-fill, mutation, clear, and reservation.
 */
static void test_byte_buffer(void) {
    Allocator heap = test_allocator();
    ByteBuffer* invalid_buffer = reinterpret_cast(ByteBuffer*, static_cast(uptr, 1));
    TEST_ASSERT(byte_buffer_create((Allocator){ 0 }, 16, &invalid_buffer) == STATUS_ERR_INVALID);
    TEST_ASSERT(invalid_buffer == nullptr);
    TEST_ASSERT(byte_buffer_create(heap, 16, nullptr) == STATUS_ERR_INVALID);
    byte_buffer_destroy(nullptr);
    byte_buffer_clear(nullptr);
    TEST_ASSERT(byte_buffer_reserve(nullptr, 16) == STATUS_ERR_INVALID);
    TEST_ASSERT(byte_buffer_resize(nullptr, 16) == STATUS_ERR_INVALID);
    TEST_ASSERT(byte_buffer_append(nullptr, slice_from_cstr("x")) == STATUS_ERR_INVALID);
    TEST_ASSERT(byte_buffer_data(nullptr) == nullptr);
    TEST_ASSERT(byte_buffer_mutable_data(nullptr) == nullptr);
    TEST_ASSERT(byte_buffer_length(nullptr) == 0);
    TEST_ASSERT(byte_buffer_capacity(nullptr) == 0);
    TEST_ASSERT(slice_eq(byte_buffer_slice(nullptr), slice_empty()));

    ByteBuffer* buffer = nullptr;
    TEST_ASSERT(byte_buffer_create(heap, 0, &buffer) == STATUS_OK);
    TEST_ASSERT(buffer != nullptr);
    TEST_ASSERT(byte_buffer_length(buffer) == 0);
    TEST_ASSERT(byte_buffer_capacity(buffer) == 0);
    TEST_ASSERT(byte_buffer_append(buffer, slice_empty()) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(buffer, (ByteSlice){ .ptr = nullptr, .len = 4 }) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(byte_buffer_append(buffer, slice_from_cstr("abc")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(buffer, slice_from_cstr("defg")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_length(buffer) == 7);
    TEST_ASSERT(byte_buffer_capacity(buffer) >= 7);
    TEST_ASSERT(slice_eq(byte_buffer_slice(buffer), slice_from_cstr("abcdefg")));
    TEST_ASSERT(byte_buffer_resize(buffer, 12) == STATUS_OK);
    const u8* bytes = byte_buffer_data(buffer);
    for (u32 index = 7; index < 12; index += 1) {
        TEST_ASSERT(bytes[index] == 0);
    }
    u8* mutable_bytes = byte_buffer_mutable_data(buffer);
    mutable_bytes[0] = 'A';
    TEST_ASSERT(byte_buffer_slice(buffer).ptr[0] == 'A');
    u64 saved_capacity = byte_buffer_capacity(buffer);
    byte_buffer_clear(buffer);
    TEST_ASSERT(byte_buffer_length(buffer) == 0);
    TEST_ASSERT(byte_buffer_capacity(buffer) == saved_capacity);
    TEST_ASSERT(slice_eq(byte_buffer_slice(buffer), slice_empty()));
    byte_buffer_destroy(buffer);

    ByteBuffer* reserved = nullptr;
    TEST_ASSERT(byte_buffer_create(heap, 128, &reserved) == STATUS_OK);
    TEST_ASSERT(byte_buffer_capacity(reserved) >= 128);
    byte_buffer_destroy(reserved);
}

/**
 * verify MappedBuffer creation, mmap threshold loading, promotion, empty files, and null safety.
 */
static void test_mapped_buf(void) {
    Allocator heap = test_allocator();
    mapped_buffer_destroy(nullptr);
    TEST_ASSERT(!mapped_buffer_is_mapped(nullptr));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(nullptr), slice_empty()));
    TEST_ASSERT(mapped_buffer_promote(nullptr) == STATUS_ERR_INVALID);

    MappedBuffer* invalid_mb = reinterpret_cast(MappedBuffer*, static_cast(uptr, 1));
    TEST_ASSERT(mapped_buffer_create((Allocator){ 0 }, &invalid_mb) == STATUS_ERR_INVALID);
    TEST_ASSERT(invalid_mb == nullptr);
    TEST_ASSERT(mapped_buffer_load(heap, -1, 16, 4096, &invalid_mb) == STATUS_ERR_INVALID);
    TEST_ASSERT(
        mapped_buffer_from_slice(heap, (ByteSlice){ .ptr = nullptr, .len = 4 }, &invalid_mb)
        == STATUS_ERR_INVALID
    );

    MappedBuffer* empty_mb = nullptr;
    TEST_ASSERT(mapped_buffer_create(heap, &empty_mb) == STATUS_OK);
    TEST_ASSERT(!mapped_buffer_is_mapped(empty_mb));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(empty_mb), slice_empty()));
    mapped_buffer_destroy(empty_mb);

    MappedBuffer* slice_mb = nullptr;
    TEST_ASSERT(mapped_buffer_from_slice(heap, slice_from_cstr("hello"), &slice_mb) == STATUS_OK);
    TEST_ASSERT(!mapped_buffer_is_mapped(slice_mb));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(slice_mb), slice_from_cstr("hello")));
    mapped_buffer_destroy(slice_mb);

    FILE* file = tmpfile();
    TEST_ASSERT(file != nullptr);
    u8 data[8192] = { 0 };
    for (u32 index = 0; index < 8192; index += 1) {
        data[index] = static_cast(u8, (index * 13U + 7U) & 0xFFU);
    }
    TEST_ASSERT(fwrite(data, 1, 8192, file) == 8192);
    TEST_ASSERT(fflush(file) == 0);
    i32 fd = static_cast(i32, fileno(file));

    MappedBuffer* mapped = nullptr;
    TEST_ASSERT(mapped_buffer_load(heap, fd, 8192, 4096, &mapped) == STATUS_OK);
    TEST_ASSERT(mapped_buffer_is_mapped(mapped));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(mapped), slice_from_parts(data, 8192)));

    TEST_ASSERT(mapped_buffer_promote(mapped) == STATUS_OK);
    TEST_ASSERT(!mapped_buffer_is_mapped(mapped));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(mapped), slice_from_parts(data, 8192)));
    mapped_buffer_destroy(mapped);

    TEST_ASSERT(mapped_buffer_load(heap, fd, 64, 4096, &mapped) == STATUS_OK);
    TEST_ASSERT(!mapped_buffer_is_mapped(mapped));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(mapped), slice_from_parts(data, 64)));
    mapped_buffer_destroy(mapped);

    TEST_ASSERT(mapped_buffer_load(heap, fd, 0, 4096, &mapped) == STATUS_OK);
    TEST_ASSERT(!mapped_buffer_is_mapped(mapped));
    TEST_ASSERT(slice_eq(mapped_buffer_slice(mapped), slice_empty()));
    mapped_buffer_destroy(mapped);
    fclose(file);
}

typedef struct {
    u64 remaining;
    u64 total;
    u32 destroyed;
} CoreCounterTask;

/**
 * decrement a counter task by one tick and return completion status.
 *
 * @param context pointer to CoreCounterTask state
 * @return completion status (TASK_STEP_DONE when remaining reaches zero, otherwise
 * TASK_STEP_PENDING)
 */
static TaskStepStatus core_counter_step(void* context) {
    CoreCounterTask* task = static_cast(CoreCounterTask*, context);
    task->remaining -= 1ULL;
    task->total += 1ULL;
    if (task->remaining == 0) {
        return TASK_STEP_DONE;
    }
    return TASK_STEP_PENDING;
}

/**
 * record that a counter task was destroyed by the scheduler.
 *
 * @param context pointer to CoreCounterTask state
 */
static void core_counter_destroy(void* context) {
    CoreCounterTask* task = static_cast(CoreCounterTask*, context);
    task->destroyed += 1U;
}

static const TaskVtable CORE_COUNTER_VTABLE = {
    .step = core_counter_step,
    .destroy = core_counter_destroy,
};

/**
 * verify TaskScheduler creation, vtable dispatch, teardown callbacks, and null safety.
 */
static void test_task_scheduler_core(void) {
    Allocator heap = test_allocator();
    TaskScheduler* invalid_scheduler = reinterpret_cast(TaskScheduler*, static_cast(uptr, 1));
    TEST_ASSERT(scheduler_create((Allocator){ 0 }, &invalid_scheduler) == STATUS_ERR_INVALID);
    TEST_ASSERT(invalid_scheduler == nullptr);
    TEST_ASSERT(scheduler_create(heap, nullptr) == STATUS_ERR_INVALID);
    scheduler_destroy(nullptr);
    scheduler_cancel_all(nullptr);
    TEST_ASSERT(!scheduler_has_active(nullptr));
    TEST_ASSERT(scheduler_run_tick(nullptr, 0) == 0);

    TaskScheduler* scheduler = nullptr;
    TEST_ASSERT(scheduler_create(heap, &scheduler) == STATUS_OK);
    TEST_ASSERT(scheduler != nullptr);
    TEST_ASSERT(!scheduler_has_active(scheduler));

    TaskVtable empty_vtable = { .step = nullptr, .destroy = nullptr };
    TEST_ASSERT(scheduler_submit(scheduler, nullptr, nullptr, nullptr) == STATUS_ERR_INVALID);
    TEST_ASSERT(scheduler_submit(scheduler, &empty_vtable, nullptr, nullptr) == STATUS_ERR_INVALID);

    CoreCounterTask task_a = { .remaining = 3ULL };
    CoreCounterTask task_b = { .remaining = 5ULL };
    u64 id_a = 0;
    u64 id_b = 0;
    TEST_ASSERT(scheduler_submit(scheduler, &CORE_COUNTER_VTABLE, &task_a, &id_a) == STATUS_OK);
    TEST_ASSERT(scheduler_submit(scheduler, &CORE_COUNTER_VTABLE, &task_b, &id_b) == STATUS_OK);
    TEST_ASSERT(id_a != 0 && id_b != 0 && id_a != id_b);
    TEST_ASSERT(scheduler_has_active(scheduler));

    u64 steps = scheduler_run_tick(scheduler, DEFAULT_STEP_BUDGET_NS);
    TEST_ASSERT(steps == 8ULL);
    TEST_ASSERT(task_a.total == 3ULL && task_a.destroyed == 1U);
    TEST_ASSERT(task_b.total == 5ULL && task_b.destroyed == 1U);
    TEST_ASSERT(!scheduler_has_active(scheduler));

    CoreCounterTask task_c = { .remaining = 10ULL };
    TEST_ASSERT(scheduler_submit(scheduler, &CORE_COUNTER_VTABLE, &task_c, nullptr) == STATUS_OK);
    TEST_ASSERT(scheduler_has_active(scheduler));
    scheduler_destroy(scheduler);
    TEST_ASSERT(task_c.destroyed == 1U);
}

/**
 * verify strong domain value newtypes, ranges, and typed result structs.
 */
static void test_domain_newtypes(void) {
    ByteOffset start = byte_offset(12);
    ByteOffset end = byte_offset(48);
    ByteLength length = byte_length(36);
    LineIndex line = line_index(3);
    ColumnIndex column = column_index(7);
    GenStamp stamp = gen_stamp(99);

    TEST_ASSERT(byte_offset_eq(start, byte_offset(12)));
    TEST_ASSERT(!byte_offset_eq(start, end));
    TEST_ASSERT(byte_length_eq(length, byte_length(36)));
    TEST_ASSERT(!byte_length_eq(length, byte_length(0)));
    TEST_ASSERT(line_index_eq(line, line_index(3)));
    TEST_ASSERT(!line_index_eq(line, line_index(4)));
    TEST_ASSERT(column_index_eq(column, column_index(7)));
    TEST_ASSERT(!column_index_eq(column, column_index(8)));
    TEST_ASSERT(gen_stamp_eq(stamp, gen_stamp(99)));
    TEST_ASSERT(!gen_stamp_eq(stamp, gen_stamp(100)));

    ByteRange range = byte_range(start, end);
    TEST_ASSERT(byte_range_eq(range, byte_range(byte_offset(12), byte_offset(48))));
    TEST_ASSERT(!byte_range_eq(range, byte_range(start, byte_offset(49))));

    LineRange line_span = line_range(start, end);
    TEST_ASSERT(line_range_eq(line_span, line_range(byte_offset(12), byte_offset(48))));
    TEST_ASSERT(!line_range_eq(line_span, line_range(byte_offset(11), end)));

    ByteOffsetResult offset_result = { .status = STATUS_OK, .offset = start };
    ByteRangeResult range_result = { .status = STATUS_OK, .start = start, .end = end };
    LineRangeResult line_range_result = { .status = STATUS_OK, .start = start, .end = end };
    LineLookupResult lookup_result = { .status = STATUS_OK, .line = line, .line_start = start };

    TEST_ASSERT(offset_result.status == STATUS_OK && byte_offset_eq(offset_result.offset, start));
    TEST_ASSERT(
        range_result.status == STATUS_OK && byte_offset_eq(range_result.start, start)
        && byte_offset_eq(range_result.end, end)
    );
    TEST_ASSERT(
        line_range_result.status == STATUS_OK && byte_offset_eq(line_range_result.start, start)
        && byte_offset_eq(line_range_result.end, end)
    );
    TEST_ASSERT(
        lookup_result.status == STATUS_OK && line_index_eq(lookup_result.line, line)
        && byte_offset_eq(lookup_result.line_start, start)
    );
}

/**
 * exercise heap allocator grow, shrink, zero-size free, and realloc-from-null paths.
 *
 * @param heap heap allocator under test
 * @param memory initial 24-byte allocation holding 1..24
 * @param sentinel sentinel pointer value checked after freeing via realloc
 */
static void check_heap_realloc(Allocator heap, void* memory, void* sentinel) {
    void* grown = nullptr;
    ReallocSpec grow_spec = { .memory = memory, .old_size = 24, .new_size = 64, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(heap, grow_spec, &grown) == STATUS_OK);
    TEST_ASSERT(grown != nullptr);
    u8* bytes = static_cast(u8*, grown);
    for (u32 index = 0; index < 24; index += 1) {
        TEST_ASSERT(bytes[index] == static_cast(u8, index + 1));
    }

    void* shrunk = nullptr;
    ReallocSpec shrink_spec = { .memory = grown, .old_size = 64, .new_size = 12, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(heap, shrink_spec, &shrunk) == STATUS_OK);
    TEST_ASSERT(shrunk != nullptr);
    bytes = static_cast(u8*, shrunk);
    for (u32 index = 0; index < 12; index += 1) {
        TEST_ASSERT(bytes[index] == static_cast(u8, index + 1));
    }

    void* freed_slot = sentinel;
    ReallocSpec free_spec = { .memory = shrunk, .old_size = 12, .new_size = 0, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(heap, free_spec, &freed_slot) == STATUS_OK);
    TEST_ASSERT(freed_slot == nullptr);

    void* from_null = nullptr;
    ReallocSpec null_spec = { .memory = nullptr, .old_size = 0, .new_size = 32, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(heap, null_spec, &from_null) == STATUS_OK);
    TEST_ASSERT(from_null != nullptr);
    allocator_free(heap, from_null, 32);
    allocator_free(heap, nullptr, 0);
}

/**
 * verify heap-backed allocator validation, allocation, zeroing, realloc, and free paths.
 */
static void test_allocator_heap(void) {
    Allocator invalid = { 0 };
    TEST_ASSERT(!allocator_is_valid(invalid));
    void* sentinel = reinterpret_cast(void*, static_cast(uptr, 1));
    void* memory = sentinel;
    TEST_ASSERT(allocator_alloc(invalid, 16, 8, &memory) == STATUS_ERR_INVALID);
    TEST_ASSERT(memory == sentinel);
    TEST_ASSERT(allocator_alloc_zero(invalid, 16, 8, &memory) == STATUS_ERR_INVALID);
    TEST_ASSERT(memory == sentinel);
    ReallocSpec bad_spec = { .memory = nullptr, .old_size = 0, .new_size = 16, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(invalid, bad_spec, &memory) == STATUS_ERR_INVALID);
    TEST_ASSERT(memory == sentinel);
    allocator_free(invalid, nullptr, 0);

    Allocator heap = test_allocator();
    TEST_ASSERT(allocator_is_valid(heap));

    TEST_ASSERT(allocator_alloc(heap, 16, 0, &memory) == STATUS_ERR_INVALID);
    TEST_ASSERT(memory == sentinel);
    TEST_ASSERT(allocator_alloc(heap, 16, 3, &memory) == STATUS_ERR_INVALID);
    TEST_ASSERT(memory == sentinel);
    TEST_ASSERT(
        allocator_alloc(heap, 16, static_cast(u64, alignof(max_align_t)) * 2, &memory)
        == STATUS_ERR_OOM
    );
    TEST_ASSERT(memory == sentinel);

    TEST_ASSERT(allocator_alloc(heap, 0, 8, &memory) == STATUS_OK);
    TEST_ASSERT(memory == nullptr);

    TEST_ASSERT(allocator_alloc_zero(heap, 0, 8, &memory) == STATUS_OK);
    TEST_ASSERT(memory == nullptr);

    TEST_ASSERT(allocator_alloc_zero(heap, 24, 8, &memory) == STATUS_OK);
    TEST_ASSERT(memory != nullptr);
    TEST_ASSERT((reinterpret_cast(uptr, memory) & 7U) == 0);
    u8* bytes = static_cast(u8*, memory);
    for (u32 index = 0; index < 24; index += 1) {
        TEST_ASSERT(bytes[index] == 0);
        bytes[index] = static_cast(u8, index + 1);
    }

    check_heap_realloc(heap, memory, sentinel);
}

/**
 * verify arena-backed allocator alignment, copy-on-realloc, no-op free, and OOM handling.
 */
static void test_allocator_arena(void) {
    TEST_ASSERT(!allocator_is_valid(allocator_from_arena(nullptr)));

    alignas(64) u8 backing[320] = { 0 };
    Arena* arena = nullptr;
    TEST_ASSERT(
        arena_create_fixed((MutByteSlice){ .ptr = backing, .len = sizeof(backing) }, &arena)
        == STATUS_OK
    );

    Allocator alloc = allocator_from_arena(arena);
    TEST_ASSERT(allocator_is_valid(alloc));

    void* memory = nullptr;
    TEST_ASSERT(allocator_alloc_zero(alloc, 16, 64, &memory) == STATUS_OK);
    TEST_ASSERT(memory != nullptr);
    TEST_ASSERT((reinterpret_cast(uptr, memory) & 63U) == 0);
    u8* bytes = static_cast(u8*, memory);
    for (u32 index = 0; index < 16; index += 1) {
        TEST_ASSERT(bytes[index] == 0);
        bytes[index] = static_cast(u8, 0xA0U + index);
    }

    u64 used_before_free = arena_bytes_used(arena);
    allocator_free(alloc, memory, 16);
    TEST_ASSERT(arena_bytes_used(arena) == used_before_free);

    void* grown = nullptr;
    ReallocSpec grow_spec = { .memory = memory, .old_size = 16, .new_size = 32, .alignment = 16 };
    TEST_ASSERT(allocator_realloc(alloc, grow_spec, &grown) == STATUS_OK);
    TEST_ASSERT(grown != nullptr && grown != memory);
    TEST_ASSERT((reinterpret_cast(uptr, grown) & 15U) == 0);
    bytes = static_cast(u8*, grown);
    for (u32 index = 0; index < 16; index += 1) {
        TEST_ASSERT(bytes[index] == static_cast(u8, 0xA0U + index));
    }

    void* shrunk = nullptr;
    ReallocSpec shrink_spec = { .memory = grown, .old_size = 32, .new_size = 8, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(alloc, shrink_spec, &shrunk) == STATUS_OK);
    TEST_ASSERT(shrunk != nullptr);
    bytes = static_cast(u8*, shrunk);
    for (u32 index = 0; index < 8; index += 1) {
        TEST_ASSERT(bytes[index] == static_cast(u8, 0xA0U + index));
    }

    void* sentinel = reinterpret_cast(void*, static_cast(uptr, 1));
    void* oom_out = sentinel;
    ReallocSpec oom_spec = { .memory = shrunk, .old_size = 8, .new_size = 1024, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(alloc, oom_spec, &oom_out) == STATUS_ERR_OOM);
    TEST_ASSERT(oom_out == sentinel);

    void* cleared = sentinel;
    ReallocSpec clear_spec = { .memory = shrunk, .old_size = 8, .new_size = 0, .alignment = 8 };
    TEST_ASSERT(allocator_realloc(alloc, clear_spec, &cleared) == STATUS_OK);
    TEST_ASSERT(cleared == nullptr);

    arena_reset(arena);
    TEST_ASSERT(arena_bytes_used(arena) == 0);
    arena_destroy(arena);
}

/**
 * helper exercising TRY early-return propagation.
 *
 * @param input status value to propagate
 * @return input when non-OK, otherwise STATUS_OK
 */
static ExecStatus try_return_helper(ExecStatus input) {
    TRY(input);
    return STATUS_OK;
}

/**
 * helper exercising TRY_CLEANUP propagation into local status and cleanup label.
 *
 * @param input status value to propagate
 * @param out_cleaned output set to true whenever cleanup runs
 * @return propagated status
 */
static ExecStatus try_cleanup_helper(ExecStatus input, bool* out_cleaned) {
    ExecStatus status = STATUS_OK;
    *out_cleaned = false;
    TRY_CLEANUP(input);
    return STATUS_OK;

cleanup:
    *out_cleaned = true;
    return status;
}

/**
 * verify _Generic narrowing, TRY macros, value algebra, and range helpers.
 */
static void test_value_algebra(void) {
    u8 narrow_from_u8 = 7U;
    u16 narrow_from_u16 = 200U;
    u32 narrow_from_u32 = 300U;
    u64 narrow_from_u64 = 400U;
    i32 signed_i32 = -12;
    i64 signed_i64 = -45;
    TEST_ASSERT(narrow_u8(narrow_from_u8) == 7U);
    TEST_ASSERT(narrow_u8(narrow_from_u16) == 200U);
    TEST_ASSERT(narrow_u8(static_cast(u32, 255U)) == 255U);
    TEST_ASSERT(narrow_u8(static_cast(u64, 128U)) == 128U);
    TEST_ASSERT(narrow_u16(narrow_from_u16) == 200U);
    TEST_ASSERT(narrow_u16(narrow_from_u32) == 300U);
    TEST_ASSERT(narrow_u16(narrow_from_u64) == 400U);
    TEST_ASSERT(narrow_u32(narrow_from_u32) == 300U);
    TEST_ASSERT(narrow_u32(narrow_from_u64) == 400U);
    TEST_ASSERT(narrow_i32(signed_i32) == -12);
    TEST_ASSERT(narrow_i32(signed_i64) == -45);
    TEST_ASSERT(narrow_i32(narrow_from_u32) == 300);
    TEST_ASSERT(narrow_i32(narrow_from_u64) == 400);

    TEST_ASSERT(try_return_helper(STATUS_OK) == STATUS_OK);
    TEST_ASSERT(try_return_helper(STATUS_ERR_OOM) == STATUS_ERR_OOM);
    bool cleaned = false;
    TEST_ASSERT(try_cleanup_helper(STATUS_OK, &cleaned) == STATUS_OK && !cleaned);
    TEST_ASSERT(try_cleanup_helper(STATUS_ERR_IO, &cleaned) == STATUS_ERR_IO && cleaned);

    ByteOffset ten = byte_offset(10U);
    ByteOffset twenty = byte_offset(20U);
    TEST_ASSERT(offset_add(ten, byte_length(5U)).raw == 15U);
    TEST_ASSERT(offset_sub(ten, byte_length(4U)).raw == 6U);
    TEST_ASSERT(offset_sub(ten, byte_length(25U)).raw == 0U);
    TEST_ASSERT(offset_diff(twenty, ten).raw == 10U);
    TEST_ASSERT(offset_diff(ten, twenty).raw == 0U);
    TEST_ASSERT(offset_lt(ten, twenty) && !offset_lt(twenty, ten));
    TEST_ASSERT(offset_le(ten, ten) && offset_le(ten, twenty) && !offset_le(twenty, ten));
    TEST_ASSERT(offset_min(ten, twenty).raw == 10U);
    TEST_ASSERT(offset_max(ten, twenty).raw == 20U);

    ByteRange first = range_new(byte_offset(5U), byte_offset(15U));
    ByteRange second = range_new(byte_offset(10U), byte_offset(25U));
    ByteRange disjoint = range_new(byte_offset(15U), byte_offset(20U));
    ByteRange empty = range_new(byte_offset(10U), byte_offset(10U));
    TEST_ASSERT(!range_is_empty(first) && range_is_empty(empty));
    TEST_ASSERT(range_length(first).raw == 10U && range_length(empty).raw == 0U);
    TEST_ASSERT(range_contains(first, byte_offset(5U)));
    TEST_ASSERT(range_contains(first, byte_offset(14U)));
    TEST_ASSERT(!range_contains(first, byte_offset(15U)));
    TEST_ASSERT(!range_contains(empty, byte_offset(10U)));
    TEST_ASSERT(range_overlaps(first, second));
    TEST_ASSERT(!range_overlaps(first, disjoint));
    TEST_ASSERT(!range_overlaps(first, empty));
    ByteRange clamped = range_clamp(second, byte_offset(18U));
    TEST_ASSERT(clamped.start.raw == 10U && clamped.end.raw == 18U);
    ByteRange overlap = range_intersect(first, second);
    TEST_ASSERT(overlap.start.raw == 10U && overlap.end.raw == 15U);
    TEST_ASSERT(range_is_empty(range_intersect(first, disjoint)));

    LineIndex line_zero = line_index(0U);
    LineIndex line_one = line_next(line_zero);
    TEST_ASSERT(line_eq(line_one, line_index(1U)));
    TEST_ASSERT(line_eq(line_prev(line_one), line_zero));
    TEST_ASSERT(line_eq(line_prev(line_zero), line_zero));
    TEST_ASSERT(line_lt(line_zero, line_one) && !line_lt(line_one, line_zero));
}

/**
 * verify SLICE_LIT, slice predicates, ASCII trimming, and typed arena allocation macros.
 */
static void test_slice_arena_typed(void) {
    ByteSlice literal = SLICE_LIT("hello");
    TEST_ASSERT(literal.len == 5U);
    TEST_ASSERT(slice_eq(literal, slice_from_cstr("hello")));
    TEST_ASSERT(slice_is_empty(SLICE_LIT("")));
    TEST_ASSERT(!slice_is_empty(literal));
    TEST_ASSERT(slice_contains_byte(literal, 'e'));
    TEST_ASSERT(!slice_contains_byte(literal, 'z'));
    TEST_ASSERT(slice_eq(slice_trim_ascii(SLICE_LIT(" \t\r\nnovus \n\r\t")), SLICE_LIT("novus")));
    TEST_ASSERT(slice_is_empty(slice_trim_ascii(SLICE_LIT(" \t\r\n"))));
    TEST_ASSERT(slice_is_empty(slice_trim_ascii(slice_empty())));

    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(512U, &arena) == STATUS_OK);
    ContractSampleItem* item = nullptr;
    TEST_ASSERT(arena_new(arena, ContractSampleItem, &item) == STATUS_OK);
    TEST_ASSERT(item != nullptr && item->first == 0U && item->second == 0U && item->third == 0U);
    ContractSampleItem* items = nullptr;
    TEST_ASSERT(arena_array(arena, ContractSampleItem, 3U, &items) == STATUS_OK);
    TEST_ASSERT(items != nullptr && items[2].first == 0U);
    ContractSampleItem* sentinel = reinterpret_cast(ContractSampleItem*, static_cast(uptr, 1));
    items = sentinel;
    TEST_ASSERT(arena_array(arena, ContractSampleItem, UINT64_MAX, &items) == STATUS_ERR_OVERFLOW);
    TEST_ASSERT(items == sentinel);
    TEST_ASSERT(arena_array(arena, ContractSampleItem, 0U, &items) == STATUS_OK);
    TEST_ASSERT(items == nullptr);
    arena_destroy(arena);
}

/**
 * run the shared Allocator Liskov contract suite against heap and arena allocators.
 */
static void test_allocator_contracts(void) {
    verify_allocator_contract(test_allocator());

    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(4096U, &arena) == STATUS_OK);
    verify_allocator_contract(allocator_from_arena(arena));
    arena_destroy(arena);
}

/**
 * verify FaultAllocator contract compliance, exact fail points, realloc preservation, and leaks.
 */
static void test_fault_allocator(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Allocator iface = fault_allocator_iface(&fault);
    verify_allocator_contract(iface);
    TEST_ASSERT(fault_allocator_is_clean(&fault));

    fault_allocator_reset_stats(&fault);
    TEST_ASSERT(fault.total_allocs == 0 && fault.total_failures == 0);
    fault_allocator_arm(&fault, 1U);
    void* first = nullptr;
    TEST_ASSERT(allocator_alloc(iface, 16U, 8U, &first) == STATUS_OK);
    TEST_ASSERT(first != nullptr && fault.live_allocs == 1U && fault.live_bytes == 16U);
    TEST_ASSERT(fault.total_allocs == 1U && fault.total_failures == 0);

    u8* bytes = static_cast(u8*, first);
    for (u64 index = 0; index < 16U; index += 1U) {
        bytes[index] = narrow_u8(index + 0x20U);
    }

    void* sentinel = reinterpret_cast(void*, static_cast(uptr, 1));
    void* blocked = sentinel;
    TEST_ASSERT(allocator_alloc(iface, 32U, 8U, &blocked) == STATUS_ERR_OOM);
    TEST_ASSERT(blocked == sentinel && fault.total_failures == 1U);

    void* grown = sentinel;
    ReallocSpec grow_spec = { .memory = first, .old_size = 16U, .new_size = 64U, .alignment = 8U };
    TEST_ASSERT(allocator_realloc(iface, grow_spec, &grown) == STATUS_ERR_OOM);
    TEST_ASSERT(grown == sentinel && fault.live_allocs == 1U && fault.live_bytes == 16U);
    for (u64 index = 0; index < 16U; index += 1U) {
        TEST_ASSERT(bytes[index] == narrow_u8(index + 0x20U));
    }

    void* same = nullptr;
    ReallocSpec same_spec = { .memory = first, .old_size = 16U, .new_size = 16U, .alignment = 8U };
    TEST_ASSERT(allocator_realloc(iface, same_spec, &same) == STATUS_OK);
    void* shrunk = nullptr;
    ReallocSpec shrink_spec = { .memory = same, .old_size = 16U, .new_size = 8U, .alignment = 8U };
    TEST_ASSERT(allocator_realloc(iface, shrink_spec, &shrunk) == STATUS_OK);
    TEST_ASSERT(fault.live_allocs == 1U && fault.live_bytes == 8U);
    TEST_ASSERT(!fault_allocator_is_clean(&fault));

    fault_allocator_reset_stats(&fault);
    TEST_ASSERT(fault.total_allocs == 0 && fault.total_failures == 0);
    TEST_ASSERT(!fault_allocator_is_clean(&fault));

    allocator_free(iface, shrunk, 8U);
    TEST_ASSERT(fault_allocator_is_clean(&fault));

    fault_allocator_disarm(&fault);
    void* recovered = nullptr;
    TEST_ASSERT(allocator_alloc(iface, 24U, 8U, &recovered) == STATUS_OK);
    allocator_free(iface, recovered, 24U);
    TEST_ASSERT(fault_allocator_is_clean(&fault));

    Arena* backing_arena = nullptr;
    TEST_ASSERT(arena_create(1024U, &backing_arena) == STATUS_OK);
    Allocator arena_alloc = allocator_from_arena(backing_arena);
    FaultAllocator wrapped;
    fault_allocator_init(&wrapped, &arena_alloc);
    verify_allocator_contract(fault_allocator_iface(&wrapped));
    arena_destroy(backing_arena);
}

/**
 * exercise ByteBuffer creation, growth, resize, and teardown under allocator.
 *
 * @param allocator allocator under test
 * @return execution status; STATUS_OK on success or error status on failure
 */
static ExecStatus run_byte_buffer_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    ByteBuffer* buffer = nullptr;
    TRY_CLEANUP(byte_buffer_create(allocator, 16U, &buffer));
    for (u64 index = 0; index < 8U; index += 1U) {
        TRY_CLEANUP(byte_buffer_append(buffer, SLICE_LIT("0123456789abcdef")));
    }
    TRY_CLEANUP(byte_buffer_resize(buffer, 260U));
    byte_buffer_clear(buffer);

cleanup:
    byte_buffer_destroy(buffer);
    return status;
}

/**
 * sweep OOM fail points across ByteBuffer operations.
 */
static void test_oom_byte_buffer(void) {
    u64 fail_point = 0;
    while (fail_point < 512U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_byte_buffer_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep byte_buffer: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * exercise SlabPool creation, growth, free-list reuse, reset, and teardown under allocator.
 *
 * @param allocator allocator under test
 * @return execution status; STATUS_OK on success or error status on failure
 */
static ExecStatus run_slab_pool_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    SlabPool* pool = nullptr;
    SlabSpec spec = {
        .elem_size = static_cast(u32, sizeof(TestPieceNode)),
        .elem_align = static_cast(u32, alignof(TestPieceNode)),
        .initial_cap = 4U,
    };
    TRY_CLEANUP(slab_create(allocator, spec, &pool));
    u32 ids[40] = { 0 };
    for (u32 index = 0; index < 40U; index += 1U) {
        TRY_CLEANUP(slab_alloc(pool, &ids[index]));
    }
    slab_free(pool, ids[5]);
    slab_free(pool, ids[19]);
    u32 reused = 0;
    TRY_CLEANUP(slab_alloc(pool, &reused));
    slab_reset(pool);

cleanup:
    slab_destroy(pool);
    return status;
}

/**
 * sweep OOM fail points across SlabPool operations.
 */
static void test_oom_slab_pool(void) {
    u64 fail_point = 0;
    while (fail_point < 512U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_slab_pool_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep slab_pool: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * exercise PageList append, tail/commit, flatten, clear, and teardown under allocator.
 *
 * @param allocator allocator under test
 * @return execution status; STATUS_OK on success or error status on failure
 */
static ExecStatus run_page_list_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    PageList* list = nullptr;
    ByteBuffer* flat = nullptr;
    TRY_CLEANUP(page_list_create(allocator, &list));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &flat));
    for (u64 index = 0; index < 60U; index += 1U) {
        TRY_CLEANUP(page_list_append(list, SLICE_LIT("0123456789abcdef")));
    }
    MutByteSlice room = { 0 };
    TRY_CLEANUP(page_list_tail(list, &room));
    room.ptr[0] = 'Z';
    page_list_commit(list, 1U);
    TRY_CLEANUP(page_list_flatten(list, flat));
    page_list_clear(list);

cleanup:
    byte_buffer_destroy(flat);
    page_list_destroy(list);
    return status;
}

/**
 * sweep OOM fail points across PageList operations.
 */
static void test_oom_page_list(void) {
    u64 fail_point = 0;
    while (fail_point < 512U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_page_list_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep page_list: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * verify the processor clock runs and advances with work.
 */
static void test_clock_cpu(void) {
    const u64 start = clock_cpu_ns();
    TEST_ASSERT(start > 0U);
    u64 now = start;
    for (u32 index = 0U; index < 10000000U && now == start; index += 1U) {
        now = clock_cpu_ns();
    }
    TEST_ASSERT(now > start);
}

/**
 * verify local time formatting expands directives into a cleared buffer.
 */
static void test_clock_format(void) {
    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &out) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, SLICE_LIT("stale")) == STATUS_OK);
    TEST_ASSERT(clock_format_local(SLICE_LIT("a%%b"), out) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(out), SLICE_LIT("a%b")));
    TEST_ASSERT(clock_format_local(SLICE_LIT("%Y-%m-%d"), out) == STATUS_OK);
    TEST_ASSERT(byte_buffer_length(out) == 10U);
    TEST_ASSERT(clock_format_local(slice_empty(), out) == STATUS_OK);
    TEST_ASSERT(byte_buffer_length(out) == 0U);
    byte_buffer_destroy(out);
}

/**
 * verify time formats with a NUL or unbounded output are rejected.
 */
static void test_clock_rejects(void) {
    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &out) == STATUS_OK);
    const u8 nul[3] = { 'a', 0U, 'b' };
    TEST_ASSERT(clock_format_local(slice_from_parts(nul, 3U), out) == STATUS_ERR_INVALID);
    u8 wide[CLOCK_FORMAT_MAX + 1U];
    memset(wide, 'x', sizeof(wide));
    TEST_ASSERT(
        clock_format_local(slice_from_parts(wide, sizeof(wide)), out) == STATUS_ERR_OVERFLOW
    );
    TEST_ASSERT(clock_format_local(SLICE_LIT("%300d"), out) == STATUS_ERR_OVERFLOW);
    byte_buffer_destroy(out);
}

/**
 * verify reading a fifo with no writer fails at once instead of blocking.
 */
static void test_read_fifo(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* path = nullptr;
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &data) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, path) == STATUS_OK);
    u64 dir_len = byte_buffer_length(path);
    TEST_ASSERT(byte_buffer_append(path, SLICE_LIT("/pipe")) == STATUS_OK);
    const char* cpath = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &cpath) == STATUS_OK);
    TEST_ASSERT(mkfifo(cpath, 0600U) == 0);
    alarm(5U);
    ExecStatus status = fs_read_prefix(scratch, byte_buffer_slice(path), 16U, data);
    alarm(0U);
    TEST_ASSERT(status == STATUS_ERR_INVALID);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(path, dir_len) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(path)) == STATUS_OK);
    byte_buffer_destroy(data);
    byte_buffer_destroy(path);
    arena_destroy(scratch);
}

/**
 * reject a pipe opened as an editable source without waiting for a writer.
 */
static void test_open_fifo(void) {
    Arena* scratch = nullptr;
    ByteBuffer* path = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, path) == STATUS_OK);
    u64 length = byte_buffer_length(path);
    TEST_ASSERT(byte_buffer_append(path, SLICE_LIT("/pipe")) == STATUS_OK);
    const char* name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &name) == STATUS_OK);
    TEST_ASSERT(mkfifo(name, 0600) == 0);
    i32 descriptor = -1;
    alarm(2);
    ExecStatus status = fs_open_read(scratch, byte_buffer_slice(path), &descriptor);
    alarm(0);
    TEST_ASSERT(status == STATUS_ERR_INVALID);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(path, length) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(path)) == STATUS_OK);
    byte_buffer_destroy(path);
    arena_destroy(scratch);
}

/**
 * verify a bounded directory listing rejects one entry past its limit.
 */
static void test_list_bounded(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* path = nullptr;
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &names) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &entries) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, path) == STATUS_OK);
    u64 dir_len = byte_buffer_length(path);
    TEST_ASSERT(byte_buffer_append(path, SLICE_LIT("/a")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(path), 0600U) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(path, dir_len) == STATUS_OK);
    ByteSlice dir = byte_buffer_slice(path);
    TEST_ASSERT(fs_list_bounded(scratch, dir, 1U, names, entries) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(names), SLICE_LIT("a")));
    TEST_ASSERT(fs_list_bounded(scratch, dir, 0U, names, entries) == STATUS_ERR_OVERFLOW);
    TEST_ASSERT(byte_buffer_length(names) == 0U);
    TEST_ASSERT(byte_buffer_length(entries) == 0U);
    TEST_ASSERT(byte_buffer_append(path, SLICE_LIT("/a")) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(path, dir_len) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(path)) == STATUS_OK);
    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    byte_buffer_destroy(path);
    arena_destroy(scratch);
}

/**
 * run all core library unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "types_and_helpers", test_types_and_helpers },
        { "domain_newtypes", test_domain_newtypes },
        { "slice_operations", test_slice_operations },
        { "allocator_heap", test_allocator_heap },
        { "allocator_arena", test_allocator_arena },
        { "allocator_contracts", test_allocator_contracts },
        { "fault_allocator", test_fault_allocator },
        { "oom_byte_buffer", test_oom_byte_buffer },
        { "oom_slab_pool", test_oom_slab_pool },
        { "oom_page_list", test_oom_page_list },
        { "value_algebra_and_try", test_value_algebra },
        { "slice_lit_and_arena_typed", test_slice_arena_typed },
        { "arena_growable_and_marks", test_arena_growable },
        { "arena_fixed_buffer_and_cstr", test_arena_fixed_cstr },
        { "slab_pool", test_slab_pool },
        { "slab_reserve", test_slab_reserve },
        { "byte_buffer", test_byte_buffer },
        { "mapped_buf", test_mapped_buf },
        { "task_scheduler_core", test_task_scheduler_core },
        { "clock_format_local", test_clock_format },
        { "clock_cpu", test_clock_cpu },
        { "clock_format_rejects", test_clock_rejects },
        { "read_fifo_does_not_block", test_read_fifo },
        { "open_fifo_does_not_block", test_open_fifo },
        { "list_dir_entry_limit", test_list_bounded },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
