#include "core/arena.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint64_t src_offset;
    uint64_t subtree_bytes;
    uint64_t subtree_lines;
    NodeId left;
    NodeId right;
    uint32_t piece_len;
    uint32_t piece_lines;
    uint32_t gen_stamp;
    uint8_t height;
    uint8_t source_kind;
} TestPieceNode;

static_assert(sizeof(TestPieceNode) == 48);
static_assert(sizeof(ExecStatus) == 1);

static void test_types_and_helpers(void) {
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
    TEST_ASSERT(is_pow2_u64((uint64_t)1 << 31));

    TEST_ASSERT(min_u32(3, 9) == 3);
    TEST_ASSERT(max_u32(3, 9) == 9);
    TEST_ASSERT(min_u64(100, 50) == 50);
    TEST_ASSERT(max_u64(100, 50) == 100);
}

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

    uint64_t idx = 99;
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

    uint8_t raw_buf[4] = { 'a', 0, 'b', 'c' };
    MutByteSlice mut_slice = { .ptr = raw_buf, .len = 4 };
    ByteSlice bin_slice = slice_from_mut(mut_slice);
    TEST_ASSERT(bin_slice.len == 4);
    TEST_ASSERT(slice_find_byte(bin_slice, 0, &idx));
    TEST_ASSERT(idx == 1);
    TEST_ASSERT(slice_find_byte(bin_slice, 'c', &idx));
    TEST_ASSERT(idx == 3);
}

static void test_arena_growable_and_marks(void) {
    Arena arena = { 0 };
    TEST_ASSERT(arena_init(&arena, 0) == STATUS_ERR_INVALID);
    TEST_ASSERT(arena_init(&arena, 64) == STATUS_OK);
    TEST_ASSERT(arena_bytes_used(&arena) == 0);

    void* zero_ptr = (void*)0x1;
    TEST_ASSERT(arena_alloc(&arena, 0, 16, &zero_ptr) == STATUS_OK);
    TEST_ASSERT(zero_ptr == nullptr);

    void* p1 = nullptr;
    TEST_ASSERT(arena_alloc(&arena, 5, 1, &p1) == STATUS_OK);
    TEST_ASSERT(p1 != nullptr);
    core_memset(p1, 0xAA, 5);

    void* p8 = nullptr;
    TEST_ASSERT(arena_alloc(&arena, 12, 8, &p8) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)p8 & 7U) == 0);
    core_memset(p8, 0xBB, 12);

    void* p16 = nullptr;
    TEST_ASSERT(arena_alloc_zero(&arena, 16, 16, &p16) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)p16 & 15U) == 0);
    const uint8_t* p16_bytes = (const uint8_t*)p16;
    for (uint32_t i = 0; i < 16; i += 1) {
        TEST_ASSERT(p16_bytes[i] == 0);
    }

    ArenaMark mark = arena_mark(&arena);
    uint64_t used_at_mark = arena_bytes_used(&arena);
    TEST_ASSERT(used_at_mark > 0);

    void* p64 = nullptr;
    TEST_ASSERT(arena_alloc(&arena, 100, 64, &p64) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)p64 & 63U) == 0);
    core_memset(p64, 0xCC, 100);

    void* p_extra = nullptr;
    TEST_ASSERT(arena_alloc(&arena, 80, 16, &p_extra) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)p_extra & 15U) == 0);
    core_memset(p_extra, 0xDD, 80);
    TEST_ASSERT(arena_bytes_used(&arena) > used_at_mark);

    arena_rewind(&arena, mark);
    TEST_ASSERT(arena_bytes_used(&arena) == used_at_mark);

    const uint8_t* p1_check = (const uint8_t*)p1;
    for (uint32_t i = 0; i < 5; i += 1) {
        TEST_ASSERT(p1_check[i] == 0xAA);
    }

    void* reused_big = nullptr;
    TEST_ASSERT(arena_alloc(&arena, 96, 64, &reused_big) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)reused_big & 63U) == 0);
    core_memset(reused_big, 0xEE, 96);

    arena_reset(&arena);
    TEST_ASSERT(arena_bytes_used(&arena) == 0);

    void* after_reset = nullptr;
    TEST_ASSERT(arena_alloc(&arena, 48, 8, &after_reset) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)after_reset & 7U) == 0);
    core_memset(after_reset, 0x55, 48);

    arena_destroy(&arena);
    TEST_ASSERT(arena.head == nullptr);
    TEST_ASSERT(arena.current == nullptr);
    TEST_ASSERT(arena_bytes_used(&arena) == 0);
}

static void test_arena_fixed_buffer_and_cstr(void) {
    Arena empty_arena = { 0 };
    arena_init_buffer(&empty_arena, (MutByteSlice){ .ptr = nullptr, .len = 0 });
    void* out = nullptr;
    TEST_ASSERT(arena_alloc(&empty_arena, 0, 8, &out) == STATUS_OK);
    TEST_ASSERT(out == nullptr);
    TEST_ASSERT(arena_alloc(&empty_arena, 1, 1, &out) == STATUS_ERR_OOM);
    arena_destroy(&empty_arena);

    alignas(64) uint8_t raw[64] = { 0 };
    Arena buf_arena = { 0 };
    arena_init_buffer(&buf_arena, (MutByteSlice){ .ptr = raw + 3, .len = 61 });

    void* aligned = nullptr;
    TEST_ASSERT(arena_alloc(&buf_arena, 16, 16, &aligned) == STATUS_OK);
    TEST_ASSERT(((uintptr_t)aligned & 15U) == 0);
    TEST_ASSERT((uint8_t*)aligned >= raw + 3);
    core_memset(aligned, 0x11, 16);

    TEST_ASSERT(arena_alloc(&buf_arena, 48, 1, &out) == STATUS_ERR_OOM);

    ArenaMark m = arena_mark(&buf_arena);
    ByteSlice copied = slice_empty();
    TEST_ASSERT(arena_copy_slice(&buf_arena, slice_from_cstr("hi"), &copied) == STATUS_OK);
    TEST_ASSERT(slice_eq(copied, slice_from_cstr("hi")));

    ByteSlice empty_copied = { .ptr = raw, .len = 1 };
    TEST_ASSERT(arena_copy_slice(&buf_arena, slice_empty(), &empty_copied) == STATUS_OK);
    TEST_ASSERT(empty_copied.ptr == nullptr);
    TEST_ASSERT(empty_copied.len == 0);

    const char* cstr = nullptr;
    TEST_ASSERT(arena_push_cstr(&buf_arena, slice_from_cstr("abc"), &cstr) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_cstr(cstr), slice_from_cstr("abc")));

    const char* empty_cstr = nullptr;
    TEST_ASSERT(arena_push_cstr(&buf_arena, slice_empty(), &empty_cstr) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_cstr(empty_cstr), slice_from_cstr("")));

    uint8_t bad_bytes[3] = { 'x', 0, 'y' };
    uint64_t used_before = arena_bytes_used(&buf_arena);
    const char* bad_cstr = (const char*)0x1;
    TEST_ASSERT(
        arena_push_cstr(&buf_arena, slice_from_parts(bad_bytes, 3), &bad_cstr)
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(bad_cstr == (const char*)0x1);
    TEST_ASSERT(arena_bytes_used(&buf_arena) == used_before);

    arena_rewind(&buf_arena, m);
    TEST_ASSERT(arena_alloc(&buf_arena, 16, 1, &out) == STATUS_OK);

    arena_reset(&buf_arena);
    TEST_ASSERT(arena_bytes_used(&buf_arena) == 0);
    arena_destroy(&buf_arena);
}

static void test_slab_pool(void) {
    SlabPool pool = { 0 };
    TEST_ASSERT(
        slab_init(&pool, (uint32_t)sizeof(TestPieceNode), (uint32_t)alignof(TestPieceNode), 4)
        == STATUS_OK
    );
    TEST_ASSERT(pool.stride == 48);
    TEST_ASSERT(pool.bump_end == 1);
    TEST_ASSERT(pool.live_count == 0);
    TEST_ASSERT(!slab_is_live(&pool, 0));
    TEST_ASSERT(!slab_is_live(&pool, 1));

    constexpr uint32_t COUNT = 40;
    uint32_t ids[COUNT] = { 0 };
    for (uint32_t i = 0; i < COUNT; i += 1) {
        TEST_ASSERT(slab_alloc(&pool, &ids[i]) == STATUS_OK);
        TEST_ASSERT(ids[i] == i + 1);
        TEST_ASSERT(slab_is_live(&pool, ids[i]));
        TestPieceNode* node = (TestPieceNode*)slab_get(&pool, ids[i]);
        TEST_ASSERT(((uintptr_t)node % alignof(TestPieceNode)) == 0);
        TEST_ASSERT(node->src_offset == 0);
        TEST_ASSERT(node->piece_len == 0);
        node->src_offset = 1000 + (uint64_t)i;
        node->piece_len = i * 7 + 1;
        node->gen_stamp = i;
    }
    TEST_ASSERT(pool.live_count == COUNT);
    TEST_ASSERT(pool.cap >= 64);

    for (uint32_t i = 0; i < COUNT; i += 1) {
        const TestPieceNode* node = (const TestPieceNode*)slab_get_const(&pool, ids[i]);
        TEST_ASSERT(node->src_offset == 1000 + (uint64_t)i);
        TEST_ASSERT(node->piece_len == i * 7 + 1);
        TEST_ASSERT(node->gen_stamp == i);
    }

    slab_free(&pool, 5);
    slab_free(&pool, 12);
    slab_free(&pool, 27);
    TEST_ASSERT(pool.live_count == COUNT - 3);
    TEST_ASSERT(!slab_is_live(&pool, 5));
    TEST_ASSERT(!slab_is_live(&pool, 12));
    TEST_ASSERT(!slab_is_live(&pool, 27));
    TEST_ASSERT(slab_is_live(&pool, 6));

    uint32_t r1 = 0;
    uint32_t r2 = 0;
    uint32_t r3 = 0;
    TEST_ASSERT(slab_alloc(&pool, &r1) == STATUS_OK);
    TEST_ASSERT(slab_alloc(&pool, &r2) == STATUS_OK);
    TEST_ASSERT(slab_alloc(&pool, &r3) == STATUS_OK);
    TEST_ASSERT(r1 == 27);
    TEST_ASSERT(r2 == 12);
    TEST_ASSERT(r3 == 5);
    TEST_ASSERT(pool.live_count == COUNT);
    TEST_ASSERT(slab_is_live(&pool, 27));
    TEST_ASSERT(slab_is_live(&pool, 12));
    TEST_ASSERT(slab_is_live(&pool, 5));

    const TestPieceNode* zeroed = (const TestPieceNode*)slab_get_const(&pool, r1);
    TEST_ASSERT(zeroed->src_offset == 0);
    TEST_ASSERT(zeroed->piece_len == 0);
    TEST_ASSERT(zeroed->gen_stamp == 0);

    slab_reset(&pool);
    TEST_ASSERT(pool.live_count == 0);
    TEST_ASSERT(pool.bump_end == 1);
    TEST_ASSERT(pool.free_head == 0);
    TEST_ASSERT(!slab_is_live(&pool, 1));
    TEST_ASSERT(!slab_is_live(&pool, 27));

    uint32_t first_after_reset = 0;
    TEST_ASSERT(slab_alloc(&pool, &first_after_reset) == STATUS_OK);
    TEST_ASSERT(first_after_reset == 1);
    TEST_ASSERT(pool.live_count == 1);

    slab_destroy(&pool);
    TEST_ASSERT(pool.slots == nullptr);
    TEST_ASSERT(pool.slot_live == nullptr);
    TEST_ASSERT(pool.cap == 0);
    TEST_ASSERT(pool.live_count == 0);
}

static void test_heap_and_mapped_buf(void) {
    HeapBuf hb = { 0 };
    heap_buf_init(&hb);
    TEST_ASSERT(heap_buf_append(&hb, "abc", 3) == STATUS_OK);
    TEST_ASSERT(heap_buf_append(&hb, "defg", 4) == STATUS_OK);
    TEST_ASSERT(hb.len == 7);
    TEST_ASSERT(slice_eq(slice_from_parts(hb.data, hb.len), slice_from_cstr("abcdefg")));
    TEST_ASSERT(heap_buf_resize(&hb, 12) == STATUS_OK);
    for (uint32_t i = 7; i < 12; i += 1) {
        TEST_ASSERT(hb.data[i] == 0);
    }
    heap_buf_destroy(&hb);
    TEST_ASSERT(hb.data == nullptr && hb.len == 0 && hb.cap == 0);

    FILE* fp = tmpfile();
    TEST_ASSERT(fp != nullptr);
    uint8_t data[8192] = { 0 };
    for (uint32_t i = 0; i < 8192; i += 1) {
        data[i] = (uint8_t)((i * 13U + 7U) & 0xFFU);
    }
    TEST_ASSERT(fwrite(data, 1, 8192, fp) == 8192);
    TEST_ASSERT(fflush(fp) == 0);
    int32_t fd = (int32_t)fileno(fp);

    MappedBuf mb = { 0 };
    TEST_ASSERT(mapped_buf_load_fd(&mb, fd, 8192, 4096) == STATUS_OK);
    TEST_ASSERT(mb.is_mapped);
    TEST_ASSERT(mb.len == 8192);
    TEST_ASSERT(slice_eq(slice_from_parts(mb.data, mb.len), slice_from_parts(data, 8192)));

    TEST_ASSERT(mapped_buf_promote_to_heap(&mb) == STATUS_OK);
    TEST_ASSERT(!mb.is_mapped);
    TEST_ASSERT(mb.len == 8192);
    TEST_ASSERT(slice_eq(slice_from_parts(mb.data, mb.len), slice_from_parts(data, 8192)));
    mapped_buf_destroy(&mb);

    TEST_ASSERT(mapped_buf_load_fd(&mb, fd, 64, 4096) == STATUS_OK);
    TEST_ASSERT(!mb.is_mapped);
    TEST_ASSERT(mb.len == 64);
    TEST_ASSERT(slice_eq(slice_from_parts(mb.data, mb.len), slice_from_parts(data, 64)));
    mapped_buf_destroy(&mb);

    TEST_ASSERT(mapped_buf_load_fd(&mb, fd, 0, 4096) == STATUS_OK);
    TEST_ASSERT(mb.data == nullptr && mb.len == 0 && !mb.is_mapped);
    mapped_buf_destroy(&mb);
    fclose(fp);
}

int main(void) {
    const TestCase cases[] = {
        { "types_and_helpers", test_types_and_helpers },
        { "slice_operations", test_slice_operations },
        { "arena_growable_and_marks", test_arena_growable_and_marks },
        { "arena_fixed_buffer_and_cstr", test_arena_fixed_buffer_and_cstr },
        { "slab_pool", test_slab_pool },
        { "heap_and_mapped_buf", test_heap_and_mapped_buf },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
