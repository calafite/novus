/*
 * author: Walter Linhares
 * created: 2026-09-14
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "buffer/observer.h"
#include "buffer/text_source.h"
#include "buffer_test_internal.h"
#include "contract_test_util.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <stdint.h>

static void assert_buffer_eq(const Buffer* buf, ByteSlice expected) {
    buffer_verify_invariants(buf);
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(total == expected.len);
    if (total == 0) {
        return;
    }
    HeapBuf tmp = { 0 };
    heap_buf_init(&tmp);
    TEST_ASSERT(heap_buf_resize(&tmp, total) == STATUS_OK);
    TEST_ASSERT(buffer_read(buf, 0, total, tmp.data) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(tmp.data, total), expected));
    heap_buf_destroy(&tmp);
}

static ExecStatus join_path(HeapBuf* out, ByteSlice dir, ByteSlice name) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, dir.ptr, dir.len);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t slash = '/';
    st = heap_buf_append(out, &slash, 1);
    if (st != STATUS_OK) {
        return st;
    }
    return heap_buf_append(out, name.ptr, name.len);
}

static void test_open_edit_noop_and_branching(void) {
    buffer_destroy(nullptr);

    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(buf));

    TEST_ASSERT(buffer_begin_edit(buf, slice_from_cstr("s0")) == STATUS_OK);
    TEST_ASSERT(buffer_is_dirty(buf));
    TEST_ASSERT(
        buffer_edit_replace(buf, (BufferReplaceSpec){ .text = slice_from_cstr("abc") }).status
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_edit_replace(buf, (BufferReplaceSpec){ .delete_length = 3 }).status == STATUS_OK
    );
    UndoId noop_id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(buf, slice_from_cstr("s0"), &noop_id) == STATUS_OK);
    TEST_ASSERT(undo_id_eq(noop_id, undo_tree_root(buffer_undo_tree(buf))));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buf)) == 0);
    TEST_ASSERT(!buffer_is_dirty(buf));
    assert_buffer_eq(buf, slice_empty());

    UndoId u1 = UNDO_NULL;
    UndoId u2 = UNDO_NULL;
    UndoId u3 = UNDO_NULL;
    UndoId u_branch = UNDO_NULL;
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .text = slice_from_cstr("hello world") }, &u1)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf,
            (BufferApplySpec){
                .offset = 6,
                .delete_length = 5,
                .text = slice_from_cstr("novus"),
            },
            &u2
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .offset = 11, .text = slice_from_cstr("!") }, &u3)
        == STATUS_OK
    );
    assert_buffer_eq(buf, slice_from_cstr("hello novus!"));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buf)) == 3);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    assert_buffer_eq(buf, slice_from_cstr("hello world"));

    TEST_ASSERT(
        buffer_apply_edit(
            buf,
            (BufferApplySpec){
                .delete_length = 5,
                .text = slice_from_cstr("hi"),
            },
            &u_branch
        )
        == STATUS_OK
    );
    assert_buffer_eq(buf, slice_from_cstr("hi world"));
    TEST_ASSERT(undo_tree_child_count(buffer_undo_tree(buf), u1) == 2);

    uint64_t marker = 7;
    TEST_ASSERT(buffer_checkout_undo(buf, u3, steps) == STATUS_OK);
    assert_buffer_eq(buf, slice_from_cstr("hello novus!"));
    const UndoStep* step_items = (const UndoStep*)byte_buffer_data(steps);
    uint64_t step_count = byte_buffer_length(steps) / (uint64_t)sizeof(UndoStep);
    TEST_ASSERT(step_count == 3);
    uint64_t mapped =
        undo_steps_map_pos(buffer_undo_tree(buf), step_items, step_count, marker, ASSOC_BEFORE);
    TEST_ASSERT(mapped == 6);

    TEST_ASSERT(buffer_checkout_undo(buf, u1, steps) == STATUS_OK);
    TEST_ASSERT(buffer_select_undo_branch(buf, 0) == STATUS_OK);
    TEST_ASSERT(buffer_redo(buf, steps) == STATUS_OK);
    assert_buffer_eq(buf, slice_from_cstr("hello novus"));

    byte_buffer_destroy(steps);
    buffer_destroy(buf);
}

static void test_undo_limit_and_compaction(void) {
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);

    for (uint32_t i = 0; i < 30; i += 1) {
        uint8_t ch = (uint8_t)('a' + (i % 26U));
        TEST_ASSERT(
            buffer_apply_edit(
                buf,
                (BufferApplySpec){
                    .offset = buffer_total_bytes(buf),
                    .text = slice_from_parts(&ch, 1),
                },
                nullptr
            )
            == STATUS_OK
        );
    }
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buf)) == 30);

    TEST_ASSERT(buffer_set_undo_limit(buf, 5) == STATUS_OK);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buf)) == 5);
    TEST_ASSERT(buffer_compact_pieces(buf) == STATUS_OK);
    BufferTreeStats stats = buffer_tree_stats(buf);
    TEST_ASSERT(stats.live_nodes <= stats.node_capacity);
    TEST_ASSERT(stats.live_nodes >= 1U);
    assert_buffer_eq(buf, slice_from_cstr("abcdefghijklmnopqrstuvwxyzabcd"));

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    uint32_t undos = 0;
    while (buffer_undo(buf, steps) == STATUS_OK) {
        undos += 1;
    }
    TEST_ASSERT(undos == 5);
    assert_buffer_eq(buf, slice_from_cstr("abcdefghijklmnopqrstuvwxy"));

    TEST_ASSERT(buffer_set_undo_limit(buf, 2) == STATUS_OK);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buf)) == 2);
    assert_buffer_eq(buf, slice_from_cstr("abcdefghijklmnopqrstuvwxy"));

    byte_buffer_destroy(steps);
    buffer_destroy(buf);
}

static void test_smart_atomic_save_suite(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);

    HeapBuf dir = { 0 };
    HeapBuf p_main = { 0 };
    HeapBuf p_sym = { 0 };
    HeapBuf p_big = { 0 };
    HeapBuf p_peer = { 0 };
    HeapBuf p_ro_file = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&p_main);
    heap_buf_init(&p_sym);
    heap_buf_init(&p_big);
    heap_buf_init(&p_peer);
    heap_buf_init(&p_ro_file);

    ByteBuffer* tmp_dir = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &tmp_dir) == STATUS_OK);
    TEST_ASSERT(fs_create_temp_dir(scratch, tmp_dir) == STATUS_OK);
    ByteSlice tmp_sl = byte_buffer_slice(tmp_dir);
    TEST_ASSERT(heap_buf_append(&dir, tmp_sl.ptr, tmp_sl.len) == STATUS_OK);
    byte_buffer_destroy(tmp_dir);
    ByteSlice dir_s = slice_from_parts(dir.data, dir.len);
    TEST_ASSERT(join_path(&p_main, dir_s, slice_from_cstr("real.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(&p_sym, dir_s, slice_from_cstr("sym.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(&p_big, dir_s, slice_from_cstr("big.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(&p_peer, dir_s, slice_from_cstr("peer.txt")) == STATUS_OK);

    ByteSlice main_s = slice_from_parts(p_main.data, p_main.len);
    ByteSlice sym_s = slice_from_parts(p_sym.data, p_sym.len);
    ByteSlice big_s = slice_from_parts(p_big.data, p_big.len);
    ByteSlice peer_s = slice_from_parts(p_peer.data, p_peer.len);

    Buffer* buf = nullptr;
    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, main_s, DEFAULT_MMAP_THRESHOLD, &buf)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .text = slice_from_cstr("initial content\n") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(buf));
    buffer_destroy(buf);
    buf = nullptr;

    TEST_ASSERT(fs_create_symlink(scratch, slice_from_cstr("real.txt"), sym_s) == STATUS_OK);
    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, sym_s, DEFAULT_MMAP_THRESHOLD, &buf)
        == STATUS_OK
    );
    assert_buffer_eq(buf, slice_from_cstr("initial content\n"));
    TEST_ASSERT(
        buffer_apply_edit(
            buf,
            (BufferApplySpec){
                .offset = 8,
                .delete_length = 7,
                .text = slice_from_cstr("SYMLINK"),
            },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_OK);
    bool is_link = false;
    TEST_ASSERT(fs_is_symlink(scratch, sym_s, &is_link) == STATUS_OK);
    TEST_ASSERT(is_link);
    buffer_destroy(buf);
    buf = nullptr;

    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, main_s, DEFAULT_MMAP_THRESHOLD, &buf)
        == STATUS_OK
    );
    assert_buffer_eq(buf, slice_from_cstr("initial SYMLINK\n"));

    int32_t ext_fd = -1;
    TEST_ASSERT(fs_open_write_inplace(scratch, main_s, 0644U, &ext_fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(ext_fd, slice_from_cstr("externally modified file!")) == STATUS_OK);
    TEST_ASSERT(fs_sync_fd(ext_fd) == STATUS_OK);
    fs_close(ext_fd);

    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .text = slice_from_cstr("A") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), true) == STATUS_OK);
    buffer_destroy(buf);
    buf = nullptr;

    constexpr uint64_t BIG_LEN = 20480ULL;
    HeapBuf big_data = { 0 };
    heap_buf_init(&big_data);
    TEST_ASSERT(heap_buf_resize(&big_data, BIG_LEN) == STATUS_OK);
    for (uint64_t i = 0; i < BIG_LEN; i += 1) {
        big_data.data[i] = (uint8_t)('a' + (i % 26ULL));
    }
    int32_t big_fd = -1;
    TEST_ASSERT(fs_open_write_inplace(scratch, big_s, 0644U, &big_fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(big_fd, slice_from_parts(big_data.data, BIG_LEN)) == STATUS_OK);
    fs_close(big_fd);

    TEST_ASSERT(fs_create_hardlink(scratch, big_s, peer_s) == STATUS_OK);
    FileStat peer_before = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, peer_s, &peer_before) == STATUS_OK);
    TEST_ASSERT(peer_before.nlink == 2);

    TEST_ASSERT(buffer_open_file(allocator_heap(), scratch, big_s, 4096ULL, &buf) == STATUS_OK);
    TEST_ASSERT(buffer_is_mapped(buf));
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .delete_length = 5, .text = slice_from_cstr("HEAD1") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf,
            (BufferApplySpec){
                .offset = 100,
                .delete_length = 4,
                .text = slice_from_cstr("TAIL2"),
            },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!buffer_is_mapped(buf));

    FileStat peer_after = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, peer_s, &peer_after) == STATUS_OK);
    TEST_ASSERT(peer_after.ino == peer_before.ino);
    TEST_ASSERT(peer_after.size == BIG_LEN + 1ULL);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    assert_buffer_eq(buf, slice_from_parts(big_data.data, BIG_LEN));
    byte_buffer_destroy(steps);
    buffer_destroy(buf);
    buf = nullptr;

    Buffer* peer_reloaded = nullptr;
    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, peer_s, DEFAULT_MMAP_THRESHOLD, &peer_reloaded)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_total_bytes(peer_reloaded) == BIG_LEN + 1ULL);
    uint8_t head_chk[5] = { 0 };
    TEST_ASSERT(buffer_read(peer_reloaded, 0, 5, head_chk) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(head_chk, 5), slice_from_cstr("HEAD1")));
    buffer_destroy(peer_reloaded);

    if (!fs_is_euid_root()) {
        int32_t ro_fd = -1;
        TEST_ASSERT(join_path(&p_ro_file, dir_s, slice_from_cstr("rofile.txt")) == STATUS_OK);
        ByteSlice ro_file_s = slice_from_parts(p_ro_file.data, p_ro_file.len);
        TEST_ASSERT(fs_open_write_inplace(scratch, ro_file_s, 0644U, &ro_fd) == STATUS_OK);
        TEST_ASSERT(fs_write_all(ro_fd, slice_from_cstr("old")) == STATUS_OK);
        fs_close(ro_fd);

        TEST_ASSERT(
            buffer_open_file(allocator_heap(), scratch, ro_file_s, DEFAULT_MMAP_THRESHOLD, &buf)
            == STATUS_OK
        );
        TEST_ASSERT(
            buffer_apply_edit(
                buf,
                (BufferApplySpec){
                    .delete_length = 3,
                    .text = slice_from_cstr("new-inplace"),
                },
                nullptr
            )
            == STATUS_OK
        );
        TEST_ASSERT(fs_chmod_path(scratch, dir_s, 0500U) == STATUS_OK);
        TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_OK);
        TEST_ASSERT(fs_chmod_path(scratch, dir_s, 0700U) == STATUS_OK);
        buffer_destroy(buf);
        buf = nullptr;

        TEST_ASSERT(
            buffer_open_file(allocator_heap(), scratch, ro_file_s, DEFAULT_MMAP_THRESHOLD, &buf)
            == STATUS_OK
        );
        assert_buffer_eq(buf, slice_from_cstr("new-inplace"));
        buffer_destroy(buf);
        TEST_ASSERT(fs_unlink(scratch, ro_file_s) == STATUS_OK);
    }

    TEST_ASSERT(fs_unlink(scratch, sym_s) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, main_s) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, big_s) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, peer_s) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, dir_s) == STATUS_OK);

    heap_buf_destroy(&big_data);
    heap_buf_destroy(&p_ro_file);
    heap_buf_destroy(&p_peer);
    heap_buf_destroy(&p_big);
    heap_buf_destroy(&p_sym);
    heap_buf_destroy(&p_main);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
}

typedef struct {
    u64 change_calls;
    u64 last_change_count;
    u64 undo_calls;
    u64 last_step_count;
    u64 saved_calls;
} ObserverSpy;

static void spy_on_changes(void* context, const ChangeSet* changes) {
    ObserverSpy* spy = static_cast(ObserverSpy*, context);
    spy->change_calls += 1;
    spy->last_change_count = change_set_count(changes);
}

static void spy_on_undo_steps(void* context, const UndoStep* steps, u64 count) {
    (void)steps;
    ObserverSpy* spy = static_cast(ObserverSpy*, context);
    spy->undo_calls += 1;
    spy->last_step_count = count;
}

static void spy_on_saved(void* context) {
    ObserverSpy* spy = static_cast(ObserverSpy*, context);
    spy->saved_calls += 1;
}

static void test_text_source_slice(void) {
    ByteSlice empty = slice_empty();
    TextSource empty_src = text_source_from_slice(&empty);
    TEST_ASSERT(text_source_is_valid(empty_src));
    TEST_ASSERT(text_source_total_bytes(empty_src) == 0);
    TEST_ASSERT(text_source_line_count(empty_src) == 1);

    ByteOffsetResult line0 = text_source_line_start(empty_src, line_index(0));
    TEST_ASSERT(line0.status == STATUS_OK && line0.offset.raw == 0);
    TEST_ASSERT(text_source_line_start(empty_src, line_index(1)).status == STATUS_ERR_INVALID);

    LineRangeResult range0 = text_source_line_range(empty_src, line_index(0));
    TEST_ASSERT(range0.status == STATUS_OK && range0.start.raw == 0 && range0.end.raw == 0);

    LineLookupResult lookup0 = text_source_byte_to_line(empty_src, byte_offset(0));
    TEST_ASSERT(
        lookup0.status == STATUS_OK && lookup0.line.raw == 0 && lookup0.line_start.raw == 0
    );
    TEST_ASSERT(text_source_byte_to_line(empty_src, byte_offset(1)).status == STATUS_ERR_INVALID);

    ByteOffset chunk_start = byte_offset(99);
    TEST_ASSERT(text_source_chunk_at(empty_src, byte_offset(0), &chunk_start).len == 0);
    TEST_ASSERT(chunk_start.raw == 0);
    chunk_start = byte_offset(99);
    TEST_ASSERT(text_source_chunk_before(empty_src, byte_offset(0), &chunk_start).len == 0);
    TEST_ASSERT(chunk_start.raw == 0);
    u8 one = 0;
    TEST_ASSERT(text_source_read_bytes(empty_src, byte_offset(0), 0, nullptr) == STATUS_OK);
    TEST_ASSERT(text_source_read_bytes(empty_src, byte_offset(0), 1, &one) == STATUS_ERR_INVALID);
    TEST_ASSERT(text_source_snap_floor(empty_src, byte_offset(5)).raw == 0);
    TEST_ASSERT(text_source_snap_ceil(empty_src, byte_offset(5)).raw == 0);

    // "ab\n" (3) + "é\n" (3: C3 A9 0A) + "😀" (4: F0 9F 98 80) + "\n" (1) + "end" (3) = 14 bytes.
    static const u8 SAMPLE[] = {
        'a', 'b', '\n', 0xC3, 0xA9, '\n', 0xF0, 0x9F, 0x98, 0x80, '\n', 'e', 'n', 'd',
    };
    ByteSlice text = slice_from_parts(SAMPLE, static_cast(u64, sizeof(SAMPLE)));
    TextSource src = text_source_from_slice(&text);
    TEST_ASSERT(text_source_total_bytes(src) == 14);
    TEST_ASSERT(text_source_line_count(src) == 4);

    TEST_ASSERT(text_source_line_start(src, line_index(0)).offset.raw == 0);
    TEST_ASSERT(text_source_line_start(src, line_index(1)).offset.raw == 3);
    TEST_ASSERT(text_source_line_start(src, line_index(2)).offset.raw == 6);
    TEST_ASSERT(text_source_line_start(src, line_index(3)).offset.raw == 11);
    TEST_ASSERT(text_source_line_start(src, line_index(4)).status == STATUS_ERR_INVALID);

    LineRangeResult r0 = text_source_line_range(src, line_index(0));
    LineRangeResult r1 = text_source_line_range(src, line_index(1));
    LineRangeResult r2 = text_source_line_range(src, line_index(2));
    LineRangeResult r3 = text_source_line_range(src, line_index(3));
    TEST_ASSERT(r0.status == STATUS_OK && r0.start.raw == 0 && r0.end.raw == 2);
    TEST_ASSERT(r1.status == STATUS_OK && r1.start.raw == 3 && r1.end.raw == 5);
    TEST_ASSERT(r2.status == STATUS_OK && r2.start.raw == 6 && r2.end.raw == 10);
    TEST_ASSERT(r3.status == STATUS_OK && r3.start.raw == 11 && r3.end.raw == 14);
    TEST_ASSERT(text_source_line_range(src, line_index(4)).status == STATUS_ERR_INVALID);

    LineLookupResult l_a = text_source_byte_to_line(src, byte_offset(0));
    LineLookupResult l_nl = text_source_byte_to_line(src, byte_offset(2));
    LineLookupResult l_e = text_source_byte_to_line(src, byte_offset(3));
    LineLookupResult l_eof = text_source_byte_to_line(src, byte_offset(14));
    TEST_ASSERT(l_a.status == STATUS_OK && l_a.line.raw == 0 && l_a.line_start.raw == 0);
    TEST_ASSERT(l_nl.status == STATUS_OK && l_nl.line.raw == 0 && l_nl.line_start.raw == 0);
    TEST_ASSERT(l_e.status == STATUS_OK && l_e.line.raw == 1 && l_e.line_start.raw == 3);
    TEST_ASSERT(l_eof.status == STATUS_OK && l_eof.line.raw == 3 && l_eof.line_start.raw == 11);

    u8 copy[6] = { 0 };
    TEST_ASSERT(text_source_read_bytes(src, byte_offset(3), 6, copy) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(copy, 6), slice_sub(text, 3, 9)));
    TEST_ASSERT(text_source_read_bytes(src, byte_offset(10), 5, copy) == STATUS_ERR_INVALID);

    ByteSlice at = text_source_chunk_at(src, byte_offset(7), &chunk_start);
    TEST_ASSERT(chunk_start.raw <= 7 && chunk_start.raw == 0 && at.len == 14);
    TEST_ASSERT(slice_eq(at, text));
    TEST_ASSERT(text_source_chunk_at(src, byte_offset(14), &chunk_start).len == 0);
    TEST_ASSERT(chunk_start.raw == 14);

    ByteSlice before = text_source_chunk_before(src, byte_offset(6), &chunk_start);
    TEST_ASSERT(chunk_start.raw < 6 && chunk_start.raw == 0 && before.len == 6);
    TEST_ASSERT(slice_eq(before, slice_sub(text, 0, 6)));
    TEST_ASSERT(text_source_chunk_before(src, byte_offset(0), &chunk_start).len == 0);

    TEST_ASSERT(text_source_snap_floor(src, byte_offset(4)).raw == 3);
    TEST_ASSERT(text_source_snap_ceil(src, byte_offset(4)).raw == 5);
    TEST_ASSERT(text_source_snap_floor(src, byte_offset(7)).raw == 6);
    TEST_ASSERT(text_source_snap_ceil(src, byte_offset(7)).raw == 10);
    TEST_ASSERT(text_source_snap_floor(src, byte_offset(9)).raw == 6);
    TEST_ASSERT(text_source_snap_ceil(src, byte_offset(9)).raw == 10);
    TEST_ASSERT(text_source_snap_floor(src, byte_offset(11)).raw == 11);
    TEST_ASSERT(text_source_snap_ceil(src, byte_offset(11)).raw == 11);
}

static void test_text_source_buffer_parity(void) {
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);
    TextSource src = buffer_text_source(buf);
    TEST_ASSERT(text_source_is_valid(src));
    TEST_ASSERT(text_source_total_bytes(src) == 0);
    TEST_ASSERT(text_source_line_count(src) == 1);

    static const u8 PART1[] = { 'h', 'e', 'l', 'l', 'o', '\n', 0xC3, 0xA9 };
    static const u8 PART2[] = { '\n', 0xF0, 0x9F, 0x98, 0x80, '!', '\n', 'z' };
    TEST_ASSERT(
        buffer_apply_edit(
            buf,
            (BufferApplySpec){ .text = slice_from_parts(PART1, static_cast(u64, sizeof(PART1))) },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf,
            (BufferApplySpec){
                .offset = 8,
                .text = slice_from_parts(PART2, static_cast(u64, sizeof(PART2))),
            },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .offset = 5, .text = slice_from_cstr("!!") }, nullptr
        )
        == STATUS_OK
    );

    u64 total = buffer_total_bytes(buf);
    TEST_ASSERT(text_source_total_bytes(src) == total);
    u64 lines = buffer_line_count(buf);
    TEST_ASSERT(text_source_line_count(src) == lines);

    for (u64 line = 0; line <= lines; line += 1) {
        u64 expected_start = 0;
        ExecStatus st_start = buffer_line_start(buf, line, &expected_start);
        ByteOffsetResult got_start = text_source_line_start(src, line_index(line));
        TEST_ASSERT(got_start.status == st_start);
        ByteOffsetResult typed_start = buffer_line_start_at(buf, line_index(line));
        TEST_ASSERT(typed_start.status == st_start);
        if (st_start == STATUS_OK) {
            TEST_ASSERT(got_start.offset.raw == expected_start);
            TEST_ASSERT(typed_start.offset.raw == expected_start);
        }

        u64 exp_r_start = 0;
        u64 exp_r_end = 0;
        ExecStatus st_range = buffer_line_range(buf, line, &exp_r_start, &exp_r_end);
        LineRangeResult got_range = text_source_line_range(src, line_index(line));
        TEST_ASSERT(got_range.status == st_range);
        LineRangeResult typed_range = buffer_line_range_at(buf, line_index(line));
        TEST_ASSERT(typed_range.status == st_range);
        if (st_range == STATUS_OK) {
            TEST_ASSERT(got_range.start.raw == exp_r_start);
            TEST_ASSERT(got_range.end.raw == exp_r_end);
            TEST_ASSERT(typed_range.start.raw == exp_r_start);
            TEST_ASSERT(typed_range.end.raw == exp_r_end);
        }
    }

    HeapBuf full = { 0 };
    heap_buf_init(&full);
    TEST_ASSERT(heap_buf_resize(&full, total) == STATUS_OK);
    TEST_ASSERT(text_source_read_bytes(src, byte_offset(0), total, full.data) == STATUS_OK);
    assert_buffer_eq(buf, slice_from_parts(full.data, total));

    for (u64 pos = 0; pos <= total + 1; pos += 1) {
        u64 exp_line = 0;
        u64 exp_lstart = 0;
        ExecStatus st_lookup = buffer_byte_to_line(buf, pos, &exp_line, &exp_lstart);
        LineLookupResult got_lookup = text_source_byte_to_line(src, byte_offset(pos));
        TEST_ASSERT(got_lookup.status == st_lookup);
        LineLookupResult typed_lookup = buffer_lookup_line(buf, byte_offset(pos));
        TEST_ASSERT(typed_lookup.status == st_lookup);
        if (st_lookup == STATUS_OK) {
            TEST_ASSERT(got_lookup.line.raw == exp_line);
            TEST_ASSERT(got_lookup.line_start.raw == exp_lstart);
            TEST_ASSERT(typed_lookup.line.raw == exp_line);
            TEST_ASSERT(typed_lookup.line_start.raw == exp_lstart);
        }

        TEST_ASSERT(
            text_source_snap_floor(src, byte_offset(pos)).raw
            == buffer_snap_codepoint_floor(buf, pos)
        );
        TEST_ASSERT(
            text_source_snap_ceil(src, byte_offset(pos)).raw == buffer_snap_codepoint_ceil(buf, pos)
        );
    }

    u64 walk = 0;
    while (walk < total) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(src, byte_offset(walk), &chunk_start);
        TEST_ASSERT(chunk.len > 0);
        TEST_ASSERT(chunk_start.raw <= walk);
        TEST_ASSERT(chunk_start.raw + chunk.len > walk);
        u64 rel = walk - chunk_start.raw;
        TEST_ASSERT(slice_eq(
            slice_sub(chunk, rel, chunk.len),
            slice_sub(slice_from_parts(full.data, total), walk, chunk_start.raw + chunk.len)
        ));
        walk = chunk_start.raw + chunk.len;
    }
    ByteOffset eof_start = byte_offset(0);
    TEST_ASSERT(text_source_chunk_at(src, byte_offset(total), &eof_start).len == 0);
    TEST_ASSERT(eof_start.raw == total);

    u64 back = total;
    while (back > 0) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_before(src, byte_offset(back), &chunk_start);
        TEST_ASSERT(chunk.len > 0);
        TEST_ASSERT(chunk_start.raw < back);
        TEST_ASSERT(chunk_start.raw + chunk.len == back);
        TEST_ASSERT(
            slice_eq(chunk, slice_sub(slice_from_parts(full.data, total), chunk_start.raw, back))
        );
        back = chunk_start.raw;
    }
    TEST_ASSERT(text_source_chunk_before(src, byte_offset(0), &eof_start).len == 0);

    heap_buf_destroy(&full);
    buffer_destroy(buf);
}

static void test_buffer_observer_dispatch(void) {
    BufferObserver empty_obs = { 0 };
    TEST_ASSERT(!buffer_observer_is_valid(empty_obs));

    static const BufferObserverVtable vtable = {
        .on_changes = spy_on_changes,
        .on_undo_steps = spy_on_undo_steps,
        .on_saved = spy_on_saved,
    };

    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);
    TEST_ASSERT(buffer_attach_observer(nullptr, empty_obs) == STATUS_ERR_INVALID);
    TEST_ASSERT(buffer_attach_observer(buf, empty_obs) == STATUS_ERR_INVALID);

    ObserverSpy spy = { 0 };
    BufferObserver observer = { .vtable = &vtable, .context = &spy };
    TEST_ASSERT(buffer_attach_observer(buf, observer) == STATUS_OK);
    TEST_ASSERT(buffer_attach_observer(buf, observer) == STATUS_ERR_CONFLICT);

    UndoId u1 = UNDO_NULL;
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .text = slice_from_cstr("alpha") }, &u1)
        == STATUS_OK
    );
    TEST_ASSERT(spy.change_calls == 1);
    TEST_ASSERT(spy.last_change_count == 1);

    TEST_ASSERT(buffer_begin_edit(buf, slice_empty()) == STATUS_OK);
    TEST_ASSERT(
        buffer_edit_replace(
            buf, (BufferReplaceSpec){ .offset = 5, .text = slice_from_cstr(" beta") }
        )
            .status
        == STATUS_OK
    );
    UndoId u2 = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(buf, slice_empty(), &u2) == STATUS_OK);
    TEST_ASSERT(spy.change_calls == 2);
    TEST_ASSERT(spy.last_change_count == 1);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    TEST_ASSERT(spy.undo_calls == 1);
    TEST_ASSERT(spy.last_step_count == 1);

    TEST_ASSERT(buffer_redo(buf, steps) == STATUS_OK);
    TEST_ASSERT(spy.undo_calls == 2);
    TEST_ASSERT(spy.last_step_count == 1);

    TEST_ASSERT(
        buffer_checkout_undo(buf, undo_tree_root(buffer_undo_tree(buf)), steps) == STATUS_OK
    );
    TEST_ASSERT(spy.undo_calls == 3);
    TEST_ASSERT(spy.last_step_count == 2);

    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    HeapBuf dir = { 0 };
    HeapBuf file_path = { 0 };
    heap_buf_init(&dir);
    heap_buf_init(&file_path);
    ByteBuffer* tmp_dir = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &tmp_dir) == STATUS_OK);
    TEST_ASSERT(fs_create_temp_dir(scratch, tmp_dir) == STATUS_OK);
    ByteSlice tmp_sl = byte_buffer_slice(tmp_dir);
    TEST_ASSERT(heap_buf_append(&dir, tmp_sl.ptr, tmp_sl.len) == STATUS_OK);
    byte_buffer_destroy(tmp_dir);
    TEST_ASSERT(
        join_path(&file_path, slice_from_parts(dir.data, dir.len), slice_from_cstr("obs.txt"))
        == STATUS_OK
    );
    ByteSlice path_s = slice_from_parts(file_path.data, file_path.len);
    TEST_ASSERT(buffer_save(buf, scratch, path_s, true) == STATUS_OK);
    TEST_ASSERT(spy.saved_calls == 1);

    buffer_detach_observer(buf, observer);
    TEST_ASSERT(
        buffer_apply_edit(buf, (BufferApplySpec){ .text = slice_from_cstr("x") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_undo(buf, steps) == STATUS_OK);
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), true) == STATUS_OK);
    TEST_ASSERT(spy.change_calls == 2);
    TEST_ASSERT(spy.undo_calls == 3);
    TEST_ASSERT(spy.saved_calls == 1);

    buffer_detach_observer(nullptr, observer);
    buffer_detach_observer(buf, observer);

    TEST_ASSERT(fs_unlink(scratch, path_s) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, slice_from_parts(dir.data, dir.len)) == STATUS_OK);
    heap_buf_destroy(&file_path);
    heap_buf_destroy(&dir);
    arena_destroy(scratch);
    byte_buffer_destroy(steps);
    buffer_destroy(buf);
}

/**
 * run the shared TextSource Liskov contract suite on slice and buffer implementations.
 */
static void test_text_source_contracts(void) {
    ByteSlice empty_text = SLICE_LIT("");
    verify_text_source_contract(text_source_from_slice(&empty_text), empty_text);

    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buffer) == STATUS_OK);
    verify_text_source_contract(buffer_text_source(buffer), empty_text);

    ByteSlice sample = SLICE_LIT("alpha\nb\xC3\xA9ta \xF0\x9F\x9A\x80\n\ngamma");
    verify_text_source_contract(text_source_from_slice(&sample), sample);

    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("alpha\n") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .offset = buffer_total_bytes(buffer),
                .text = SLICE_LIT("b\xC3\xA9ta \xF0\x9F\x9A\x80\n\ngamma"),
            },
            nullptr
        )
        == STATUS_OK
    );
    verify_text_source_contract(buffer_text_source(buffer), sample);
    buffer_destroy(buffer);
}

/**
 * verify explicit BufferEdit commit, abort, rollback, and inactive handle safety.
 */
static void test_buffer_edit_handle(void) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buffer) == STATUS_OK);

    BufferEdit edit = { 0 };
    TEST_ASSERT(buffer_edit_begin(nullptr, slice_empty(), &edit) == STATUS_ERR_INVALID);
    TEST_ASSERT(!edit.active && edit.buffer == nullptr);
    TEST_ASSERT(
        buffer_edit_replace_in(&edit, (BufferReplaceSpec){ 0 }).status == STATUS_ERR_INVALID
    );
    TEST_ASSERT(buffer_edit_commit(&edit, slice_empty(), nullptr) == STATUS_ERR_INVALID);
    buffer_edit_abort(nullptr);
    buffer_edit_abort(&edit);

    TEST_ASSERT(buffer_edit_begin(buffer, slice_empty(), &edit) == STATUS_OK);
    TEST_ASSERT(edit.active && edit.buffer == buffer && buffer_open_gen(buffer) == edit.generation);
    BufferReplaceResult first = buffer_edit_replace_in(
        &edit, (BufferReplaceSpec){
                   .offset = 0U,
                   .delete_length = 0U,
                   .text = SLICE_LIT("hello world"),
               }
    );
    TEST_ASSERT(
        first.status == STATUS_OK && first.actual_offset == 0U && first.actual_delete == 0U
    );
    UndoId base_id = UNDO_NULL;
    TEST_ASSERT(buffer_edit_commit(&edit, slice_empty(), &base_id) == STATUS_OK);
    TEST_ASSERT(!edit.active && edit.buffer == nullptr && buffer_open_gen(buffer) == 0U);
    buffer_mark_saved(buffer);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    assert_buffer_eq(buffer, SLICE_LIT("hello world"));

    TEST_ASSERT(buffer_edit_begin(buffer, slice_empty(), &edit) == STATUS_OK);
    BufferReplaceResult pending = buffer_edit_replace_in(
        &edit, (BufferReplaceSpec){
                   .offset = 6U,
                   .delete_length = 5U,
                   .text = SLICE_LIT("discarded"),
               }
    );
    TEST_ASSERT(pending.status == STATUS_OK);
    assert_buffer_eq(buffer, SLICE_LIT("hello discarded"));
    TEST_ASSERT(buffer_is_dirty(buffer));

    buffer_edit_abort(&edit);
    buffer_edit_abort(&edit);
    TEST_ASSERT(!edit.active && edit.buffer == nullptr && buffer_open_gen(buffer) == 0U);
    TEST_ASSERT(undo_id_eq(buffer_saved_undo_id(buffer), base_id));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 1U);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    assert_buffer_eq(buffer, SLICE_LIT("hello world"));

    buffer_destroy(buffer);
}

int main(void) {
    const TestCase cases[] = {
        { "open_edit_noop_and_branching", test_open_edit_noop_and_branching },
        { "undo_limit_and_compaction", test_undo_limit_and_compaction },
        { "smart_atomic_save_suite", test_smart_atomic_save_suite },
        { "text_source_slice", test_text_source_slice },
        { "text_source_buffer_parity", test_text_source_buffer_parity },
        { "text_source_contracts", test_text_source_contracts },
        { "buffer_edit_handle", test_buffer_edit_handle },
        { "buffer_observer_dispatch", test_buffer_observer_dispatch },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
