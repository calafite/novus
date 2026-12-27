/*
 * author: Walter Linhares
 * created: 2026-09-14
 * modified: 2026-12-27
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <stdint.h>

static void assert_buffer_eq(const Buffer* buf, ByteSlice expected) {
    piece_tree_verify_invariants(&buf->pieces, buf->active_root);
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
    Buffer buf = { 0 };
    TEST_ASSERT(buffer_init_empty(&buf) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(&buf));

    TEST_ASSERT(buffer_begin_edit(&buf, slice_from_cstr("s0")) == STATUS_OK);
    TEST_ASSERT(buffer_is_dirty(&buf));
    TEST_ASSERT(
        buffer_edit_replace(&buf, 0, 0, slice_from_cstr("abc"), nullptr, nullptr) == STATUS_OK
    );
    TEST_ASSERT(buffer_edit_replace(&buf, 0, 3, slice_empty(), nullptr, nullptr) == STATUS_OK);
    UndoId noop_id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(&buf, slice_from_cstr("s0"), &noop_id) == STATUS_OK);
    TEST_ASSERT(undo_id_eq(noop_id, buf.undo.root));
    TEST_ASSERT(buf.undo.group_count == 0);
    TEST_ASSERT(!buffer_is_dirty(&buf));
    assert_buffer_eq(&buf, slice_empty());

    UndoId u1 = UNDO_NULL;
    UndoId u2 = UNDO_NULL;
    UndoId u3 = UNDO_NULL;
    UndoId u_branch = UNDO_NULL;
    TEST_ASSERT(
        buffer_apply_edit(
            &buf, 0, 0, slice_from_cstr("hello world"), slice_empty(), slice_empty(), &u1
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(&buf, 6, 5, slice_from_cstr("novus"), slice_empty(), slice_empty(), &u2)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(&buf, 11, 0, slice_from_cstr("!"), slice_empty(), slice_empty(), &u3)
        == STATUS_OK
    );
    assert_buffer_eq(&buf, slice_from_cstr("hello novus!"));
    TEST_ASSERT(buf.undo.group_count == 3);

    HeapBuf steps = { 0 };
    heap_buf_init(&steps);
    TEST_ASSERT(buffer_undo(&buf, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(&buf, &steps) == STATUS_OK);
    assert_buffer_eq(&buf, slice_from_cstr("hello world"));

    TEST_ASSERT(
        buffer_apply_edit(
            &buf, 0, 5, slice_from_cstr("hi"), slice_empty(), slice_empty(), &u_branch
        )
        == STATUS_OK
    );
    assert_buffer_eq(&buf, slice_from_cstr("hi world"));
    TEST_ASSERT(undo_tree_child_count(&buf.undo, u1) == 2);

    uint64_t marker = 7;
    TEST_ASSERT(buffer_checkout_undo(&buf, u3, &steps) == STATUS_OK);
    assert_buffer_eq(&buf, slice_from_cstr("hello novus!"));
    const UndoStep* step_items = (const UndoStep*)steps.data;
    uint64_t step_count = steps.len / (uint64_t)sizeof(UndoStep);
    TEST_ASSERT(step_count == 3);
    uint64_t mapped = undo_steps_map_pos(&buf.undo, step_items, step_count, marker, ASSOC_BEFORE);
    TEST_ASSERT(mapped == 6);

    TEST_ASSERT(buffer_checkout_undo(&buf, u1, &steps) == STATUS_OK);
    TEST_ASSERT(undo_tree_select_branch(&buf.undo, 0) == STATUS_OK);
    TEST_ASSERT(buffer_redo(&buf, &steps) == STATUS_OK);
    assert_buffer_eq(&buf, slice_from_cstr("hello novus"));

    heap_buf_destroy(&steps);
    buffer_destroy(&buf);
}

static void test_undo_limit_and_compaction(void) {
    Buffer buf = { 0 };
    TEST_ASSERT(buffer_init_empty(&buf) == STATUS_OK);

    for (uint32_t i = 0; i < 30; i += 1) {
        uint8_t ch = (uint8_t)('a' + (i % 26U));
        TEST_ASSERT(
            buffer_apply_edit(
                &buf, buffer_total_bytes(&buf), 0, slice_from_parts(&ch, 1), slice_empty(),
                slice_empty(), nullptr
            )
            == STATUS_OK
        );
    }
    TEST_ASSERT(buf.undo.group_count == 30);

    TEST_ASSERT(buffer_set_undo_limit(&buf, 5) == STATUS_OK);
    TEST_ASSERT(buf.undo.group_count == 5);
    TEST_ASSERT(buffer_compact_pieces(&buf) == STATUS_OK);
    TEST_ASSERT(slab_live_count(buf.pieces.nodes) <= slab_capacity(buf.pieces.nodes));
    TEST_ASSERT(slab_live_count(buf.pieces.nodes) >= 1U);
    assert_buffer_eq(&buf, slice_from_cstr("abcdefghijklmnopqrstuvwxyzabcd"));

    HeapBuf steps = { 0 };
    heap_buf_init(&steps);
    uint32_t undos = 0;
    while (buffer_undo(&buf, &steps) == STATUS_OK) {
        undos += 1;
    }
    TEST_ASSERT(undos == 5);
    assert_buffer_eq(&buf, slice_from_cstr("abcdefghijklmnopqrstuvwxy"));

    TEST_ASSERT(buffer_set_undo_limit(&buf, 2) == STATUS_OK);
    TEST_ASSERT(buf.undo.group_count == 2);
    assert_buffer_eq(&buf, slice_from_cstr("abcdefghijklmnopqrstuvwxy"));

    heap_buf_destroy(&steps);
    buffer_destroy(&buf);
}

static void test_smart_atomic_save_suite(void) {
    Arena scratch = { 0 };
    TEST_ASSERT(arena_init(&scratch, 4096) == STATUS_OK);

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

    TEST_ASSERT(fs_create_temp_dir(&scratch, &dir) == STATUS_OK);
    ByteSlice dir_s = slice_from_parts(dir.data, dir.len);
    TEST_ASSERT(join_path(&p_main, dir_s, slice_from_cstr("real.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(&p_sym, dir_s, slice_from_cstr("sym.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(&p_big, dir_s, slice_from_cstr("big.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(&p_peer, dir_s, slice_from_cstr("peer.txt")) == STATUS_OK);

    ByteSlice main_s = slice_from_parts(p_main.data, p_main.len);
    ByteSlice sym_s = slice_from_parts(p_sym.data, p_sym.len);
    ByteSlice big_s = slice_from_parts(p_big.data, p_big.len);
    ByteSlice peer_s = slice_from_parts(p_peer.data, p_peer.len);

    Buffer buf = { 0 };
    TEST_ASSERT(buffer_open_file(&buf, &scratch, main_s, DEFAULT_MMAP_THRESHOLD) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(
            &buf, 0, 0, slice_from_cstr("initial content\n"), slice_empty(), slice_empty(), nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(&buf, &scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(&buf));
    buffer_destroy(&buf);

    TEST_ASSERT(fs_create_symlink(&scratch, slice_from_cstr("real.txt"), sym_s) == STATUS_OK);
    TEST_ASSERT(buffer_open_file(&buf, &scratch, sym_s, DEFAULT_MMAP_THRESHOLD) == STATUS_OK);
    assert_buffer_eq(&buf, slice_from_cstr("initial content\n"));
    TEST_ASSERT(
        buffer_apply_edit(
            &buf, 8, 7, slice_from_cstr("SYMLINK"), slice_empty(), slice_empty(), nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(&buf, &scratch, slice_empty(), false) == STATUS_OK);
    bool is_link = false;
    TEST_ASSERT(fs_is_symlink(&scratch, sym_s, &is_link) == STATUS_OK);
    TEST_ASSERT(is_link);
    buffer_destroy(&buf);

    TEST_ASSERT(buffer_open_file(&buf, &scratch, main_s, DEFAULT_MMAP_THRESHOLD) == STATUS_OK);
    assert_buffer_eq(&buf, slice_from_cstr("initial SYMLINK\n"));

    int32_t ext_fd = -1;
    TEST_ASSERT(fs_open_write_inplace(&scratch, main_s, 0644U, &ext_fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(ext_fd, slice_from_cstr("externally modified file!")) == STATUS_OK);
    TEST_ASSERT(fs_sync_fd(ext_fd) == STATUS_OK);
    fs_close(ext_fd);

    TEST_ASSERT(
        buffer_apply_edit(&buf, 0, 0, slice_from_cstr("A"), slice_empty(), slice_empty(), nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(&buf, &scratch, slice_empty(), false) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(buffer_save(&buf, &scratch, slice_empty(), true) == STATUS_OK);
    buffer_destroy(&buf);

    constexpr uint64_t BIG_LEN = 20480ULL;
    HeapBuf big_data = { 0 };
    heap_buf_init(&big_data);
    TEST_ASSERT(heap_buf_resize(&big_data, BIG_LEN) == STATUS_OK);
    for (uint64_t i = 0; i < BIG_LEN; i += 1) {
        big_data.data[i] = (uint8_t)('a' + (i % 26ULL));
    }
    int32_t big_fd = -1;
    TEST_ASSERT(fs_open_write_inplace(&scratch, big_s, 0644U, &big_fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(big_fd, slice_from_parts(big_data.data, BIG_LEN)) == STATUS_OK);
    fs_close(big_fd);

    TEST_ASSERT(fs_create_hardlink(&scratch, big_s, peer_s) == STATUS_OK);
    FileStat peer_before = { 0 };
    TEST_ASSERT(fs_stat_path(&scratch, peer_s, &peer_before) == STATUS_OK);
    TEST_ASSERT(peer_before.nlink == 2);

    TEST_ASSERT(buffer_open_file(&buf, &scratch, big_s, 4096ULL) == STATUS_OK);
    TEST_ASSERT(mapped_buffer_is_mapped(buf.orig.backing));
    TEST_ASSERT(
        buffer_apply_edit(
            &buf, 0, 5, slice_from_cstr("HEAD1"), slice_empty(), slice_empty(), nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            &buf, 100, 4, slice_from_cstr("TAIL2"), slice_empty(), slice_empty(), nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(&buf, &scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!mapped_buffer_is_mapped(buf.orig.backing));

    FileStat peer_after = { 0 };
    TEST_ASSERT(fs_stat_path(&scratch, peer_s, &peer_after) == STATUS_OK);
    TEST_ASSERT(peer_after.ino == peer_before.ino);
    TEST_ASSERT(peer_after.size == BIG_LEN + 1ULL);

    HeapBuf steps = { 0 };
    heap_buf_init(&steps);
    TEST_ASSERT(buffer_undo(&buf, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(&buf, &steps) == STATUS_OK);
    assert_buffer_eq(&buf, slice_from_parts(big_data.data, BIG_LEN));
    heap_buf_destroy(&steps);
    buffer_destroy(&buf);

    Buffer peer_reloaded = { 0 };
    TEST_ASSERT(
        buffer_open_file(&peer_reloaded, &scratch, peer_s, DEFAULT_MMAP_THRESHOLD) == STATUS_OK
    );
    TEST_ASSERT(buffer_total_bytes(&peer_reloaded) == BIG_LEN + 1ULL);
    uint8_t head_chk[5] = { 0 };
    TEST_ASSERT(buffer_read(&peer_reloaded, 0, 5, head_chk) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(head_chk, 5), slice_from_cstr("HEAD1")));
    buffer_destroy(&peer_reloaded);

    if (!fs_is_euid_root()) {
        int32_t ro_fd = -1;
        TEST_ASSERT(join_path(&p_ro_file, dir_s, slice_from_cstr("rofile.txt")) == STATUS_OK);
        ByteSlice ro_file_s = slice_from_parts(p_ro_file.data, p_ro_file.len);
        TEST_ASSERT(fs_open_write_inplace(&scratch, ro_file_s, 0644U, &ro_fd) == STATUS_OK);
        TEST_ASSERT(fs_write_all(ro_fd, slice_from_cstr("old")) == STATUS_OK);
        fs_close(ro_fd);

        TEST_ASSERT(
            buffer_open_file(&buf, &scratch, ro_file_s, DEFAULT_MMAP_THRESHOLD) == STATUS_OK
        );
        TEST_ASSERT(
            buffer_apply_edit(
                &buf, 0, 3, slice_from_cstr("new-inplace"), slice_empty(), slice_empty(), nullptr
            )
            == STATUS_OK
        );
        TEST_ASSERT(fs_chmod_path(&scratch, dir_s, 0500U) == STATUS_OK);
        TEST_ASSERT(buffer_save(&buf, &scratch, slice_empty(), false) == STATUS_OK);
        TEST_ASSERT(fs_chmod_path(&scratch, dir_s, 0700U) == STATUS_OK);
        buffer_destroy(&buf);

        TEST_ASSERT(
            buffer_open_file(&buf, &scratch, ro_file_s, DEFAULT_MMAP_THRESHOLD) == STATUS_OK
        );
        assert_buffer_eq(&buf, slice_from_cstr("new-inplace"));
        buffer_destroy(&buf);
        TEST_ASSERT(fs_unlink(&scratch, ro_file_s) == STATUS_OK);
    }

    TEST_ASSERT(fs_unlink(&scratch, sym_s) == STATUS_OK);
    TEST_ASSERT(fs_unlink(&scratch, main_s) == STATUS_OK);
    TEST_ASSERT(fs_unlink(&scratch, big_s) == STATUS_OK);
    TEST_ASSERT(fs_unlink(&scratch, peer_s) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(&scratch, dir_s) == STATUS_OK);

    heap_buf_destroy(&big_data);
    heap_buf_destroy(&p_ro_file);
    heap_buf_destroy(&p_peer);
    heap_buf_destroy(&p_big);
    heap_buf_destroy(&p_sym);
    heap_buf_destroy(&p_main);
    heap_buf_destroy(&dir);
    arena_destroy(&scratch);
}

int main(void) {
    const TestCase cases[] = {
        { "open_edit_noop_and_branching", test_open_edit_noop_and_branching },
        { "undo_limit_and_compaction", test_undo_limit_and_compaction },
        { "smart_atomic_save_suite", test_smart_atomic_save_suite },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
