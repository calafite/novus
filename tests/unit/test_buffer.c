/*
 * author: Walter Linhares
 * created: 2026-09-14
 * modified: 2026-12-30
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
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"

#include <sys/stat.h>

/**
 * verify buffer invariants and confirm its full contents match expected.
 *
 * @param buffer buffer instance under inspection
 * @param expected expected byte contents
 */
static void assert_buffer_eq(const Buffer* buffer, ByteSlice expected) {
    buffer_verify_invariants(buffer);
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(total == expected.len);
    if (total == 0) {
        return;
    }
    ByteBuffer* tmp = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &tmp) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(tmp, total) == STATUS_OK);
    TEST_ASSERT(buffer_read(buffer, 0, total, byte_buffer_mutable_data(tmp)) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(byte_buffer_data(tmp), total), expected));
    byte_buffer_destroy(tmp);
}

/**
 * join a directory path and file name with a single forward slash separator.
 *
 * @param out output buffer replaced with the joined path
 * @param directory parent directory path slice
 * @param name child file name slice
 * @return status from appending path components
 */
static ExecStatus join_path(ByteBuffer* out, ByteSlice directory, ByteSlice name) {
    byte_buffer_clear(out);
    ExecStatus st = byte_buffer_append(out, directory);
    if (st != STATUS_OK) {
        return st;
    }
    st = byte_buffer_append(out, SLICE_LIT("/"));
    if (st != STATUS_OK) {
        return st;
    }
    return byte_buffer_append(out, name);
}

/**
 * verify undo branching, checkout mapping, and branch selection on buffer.
 *
 * @param buffer buffer holding the base history
 * @param first_id undo node where the alternate branch diverges
 * @param third_id tip undo node on the original branch
 */
static void check_branch_checkout(Buffer* buffer, UndoId first_id, UndoId third_id) {
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    assert_buffer_eq(buffer, slice_from_cstr("hello world"));

    UndoId branch_id = UNDO_NULL;
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .delete_length = 5,
                .text = slice_from_cstr("hi"),
            },
            &branch_id
        )
        == STATUS_OK
    );
    assert_buffer_eq(buffer, slice_from_cstr("hi world"));
    TEST_ASSERT(undo_tree_child_count(buffer_undo_tree(buffer), first_id) == 2);

    u64 marker = 7;
    TEST_ASSERT(buffer_checkout_undo(buffer, third_id, steps) == STATUS_OK);
    assert_buffer_eq(buffer, slice_from_cstr("hello novus!"));
    const UndoStep* step_items = reinterpret_cast(const UndoStep*, byte_buffer_data(steps));
    u64 step_count = byte_buffer_length(steps) / static_cast(u64, sizeof(UndoStep));
    TEST_ASSERT(step_count == 3);
    UndoStepSlice step_slice = { .items = step_items, .count = step_count };
    u64 mapped = undo_steps_map_pos(buffer_undo_tree(buffer), step_slice, marker, ASSOC_BEFORE);
    TEST_ASSERT(mapped == 6);

    TEST_ASSERT(buffer_checkout_undo(buffer, first_id, steps) == STATUS_OK);
    TEST_ASSERT(buffer_select_branch(buffer, 0) == STATUS_OK);
    TEST_ASSERT(buffer_redo(buffer, steps) == STATUS_OK);
    assert_buffer_eq(buffer, slice_from_cstr("hello novus"));
    byte_buffer_destroy(steps);
}

/**
 * verify no-op open edit discarding and undo tree branching.
 */
static void test_edit_noop_branch(void) {
    buffer_destroy(nullptr);

    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(buffer));

    TEST_ASSERT(buffer_begin_edit(buffer, slice_from_cstr("s0")) == STATUS_OK);
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(
        buffer_edit_replace(buffer, (BufferReplaceSpec){ .text = slice_from_cstr("abc") }).status
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_edit_replace(buffer, (BufferReplaceSpec){ .delete_length = 3 }).status == STATUS_OK
    );
    UndoId noop_id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(buffer, slice_from_cstr("s0"), &noop_id) == STATUS_OK);
    TEST_ASSERT(undo_id_eq(noop_id, undo_tree_root(buffer_undo_tree(buffer))));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 0);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    assert_buffer_eq(buffer, slice_empty());

    UndoId first_id = UNDO_NULL;
    UndoId second_id = UNDO_NULL;
    UndoId third_id = UNDO_NULL;
    TEST_ASSERT(
        buffer_apply_edit(
            buffer, (BufferApplySpec){ .text = slice_from_cstr("hello world") }, &first_id
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .offset = 6,
                .delete_length = 5,
                .text = slice_from_cstr("novus"),
            },
            &second_id
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer, (BufferApplySpec){ .offset = 11, .text = slice_from_cstr("!") }, &third_id
        )
        == STATUS_OK
    );
    assert_buffer_eq(buffer, slice_from_cstr("hello novus!"));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 3);

    check_branch_checkout(buffer, first_id, third_id);
    buffer_destroy(buffer);
}

/**
 * verify undo history capping and piece tree compaction preserve reachable state.
 */
static void test_undo_cap_compact(void) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);

    for (u32 index = 0; index < 30; index += 1) {
        u8 ch = static_cast(u8, 'a' + (index % 26U));
        TEST_ASSERT(
            buffer_apply_edit(
                buffer,
                (BufferApplySpec){
                    .offset = buffer_total_bytes(buffer),
                    .text = slice_from_parts(&ch, 1),
                },
                nullptr
            )
            == STATUS_OK
        );
    }
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 30);

    TEST_ASSERT(buffer_cap_undo(buffer, 5) == STATUS_OK);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 5);
    TEST_ASSERT(buffer_compact_pieces(buffer) == STATUS_OK);
    BufferTreeStats stats = buffer_tree_stats(buffer);
    TEST_ASSERT(stats.live_nodes <= stats.node_capacity);
    TEST_ASSERT(stats.live_nodes >= 1U);
    assert_buffer_eq(buffer, slice_from_cstr("abcdefghijklmnopqrstuvwxyzabcd"));

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    u32 undos = 0;
    while (buffer_undo(buffer, steps) == STATUS_OK) {
        undos += 1;
    }
    TEST_ASSERT(undos == 5);
    assert_buffer_eq(buffer, slice_from_cstr("abcdefghijklmnopqrstuvwxy"));

    TEST_ASSERT(buffer_cap_undo(buffer, 2) == STATUS_OK);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 2);
    assert_buffer_eq(buffer, slice_from_cstr("abcdefghijklmnopqrstuvwxy"));

    byte_buffer_destroy(steps);
    buffer_destroy(buffer);
}

/**
 * verify saving through a symlink preserves the link and detects external conflicts.
 *
 * @param scratch scratch arena for filesystem helpers
 * @param main_path path to the backing target file
 * @param sym_path path to the symlink targeting main_path
 */
static void check_symlink_and_conflict(Arena* scratch, ByteSlice main_path, ByteSlice sym_path) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, main_path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer, (BufferApplySpec){ .text = slice_from_cstr("initial content\n") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    buffer_destroy(buffer);
    buffer = nullptr;

    TEST_ASSERT(fs_create_symlink(scratch, slice_from_cstr("real.txt"), sym_path) == STATUS_OK);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, sym_path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    assert_buffer_eq(buffer, slice_from_cstr("initial content\n"));
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .offset = 8,
                .delete_length = 7,
                .text = slice_from_cstr("SYMLINK"),
            },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    bool is_link = false;
    TEST_ASSERT(fs_is_symlink(scratch, sym_path, &is_link) == STATUS_OK);
    TEST_ASSERT(is_link);
    buffer_destroy(buffer);
    buffer = nullptr;

    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, main_path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    assert_buffer_eq(buffer, slice_from_cstr("initial SYMLINK\n"));

    i32 ext_fd = -1;
    TEST_ASSERT(fs_open_inplace(scratch, main_path, 0644U, &ext_fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(ext_fd, slice_from_cstr("externally modified file!")) == STATUS_OK);
    TEST_ASSERT(fs_sync_fd(ext_fd) == STATUS_OK);
    fs_close(ext_fd);

    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = slice_from_cstr("A") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), true) == STATUS_OK);
    buffer_destroy(buffer);
}

/**
 * create a repeating lowercase pattern buffer and write it to path.
 *
 * @param scratch scratch arena for filesystem helpers
 * @param path destination file path
 * @param size total byte count to generate
 * @param out output receiving the populated byte buffer
 */
static void write_pattern_file(Arena* scratch, ByteSlice path, u64 size, ByteBuffer** out) {
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, out) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(*out, size) == STATUS_OK);
    u8* data = byte_buffer_mutable_data(*out);
    for (u64 index = 0; index < size; index += 1) {
        data[index] = static_cast(u8, 'a' + (index % 26ULL));
    }
    i32 fd = -1;
    TEST_ASSERT(fs_open_inplace(scratch, path, 0644U, &fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(fd, byte_buffer_slice(*out)) == STATUS_OK);
    fs_close(fd);
}

/**
 * retain edited text and undo history after an external truncation.
 */
static void test_truncated_source(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* original = nullptr;
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("large")) == STATUS_OK);
    ByteSlice filename = byte_buffer_slice(path);
    write_pattern_file(scratch, filename, 262144, &original);
    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, filename, 262144, &buffer) == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edit") }, nullptr)
        == STATUS_OK
    );
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, filename, 0644, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_truncate(descriptor, 0) == STATUS_OK);
    fs_close(descriptor);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    assert_buffer_eq(buffer, byte_buffer_slice(original));
    TEST_ASSERT(buffer_redo(buffer, steps) == STATUS_OK);
    u8 text[4] = { 0 };
    TEST_ASSERT(buffer_read(buffer, 0, 4, text) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(text, 4), SLICE_LIT("edit")));
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, filename) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(steps);
    byte_buffer_destroy(original);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/**
 * reject a forced save to a pipe without waiting for a reader.
 */
static void test_save_fifo(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("pipe")) == STATUS_OK);
    const char* name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &name) == STATUS_OK);
    TEST_ASSERT(mkfifo(name, 0600) == 0);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    alarm(2);
    ExecStatus status = buffer_save(buffer, scratch, byte_buffer_slice(path), true);
    alarm(0);
    TEST_ASSERT(status == STATUS_ERR_INVALID);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/**
 * set special permission bits on the file used by the hard-link save test.
 *
 * @param scratch arena for the temporary path string
 * @param path path to the file
 */
static void set_special_mode(Arena* scratch, ByteSlice path) {
    const char* name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, path, &name) == STATUS_OK);
    TEST_ASSERT(chmod(name, 04755) == 0);
}

/**
 * preserve special permission bits when replacing a single-link file.
 */
static void test_atomic_mode(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* original = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("mode")) == STATUS_OK);
    ByteSlice filename = byte_buffer_slice(path);
    write_pattern_file(scratch, filename, 10, &original);
    set_special_mode(scratch, filename);
    TEST_ASSERT(buffer_open_file(test_allocator(), scratch, filename, 4096, &buffer) == STATUS_OK);
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    FileStat saved = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, filename, &saved) == STATUS_OK);
    TEST_ASSERT((saved.mode & 07777U) == 04755U);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, filename) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(original);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/**
 * verify saving a hard-linked file writes in place and preserves undo content.
 *
 * @param scratch scratch arena for filesystem helpers
 * @param big_path primary path to the large mapped file
 * @param peer_path hard-link peer path sharing the inode
 */
static void check_hardlink_save(Arena* scratch, ByteSlice big_path, ByteSlice peer_path) {
    constexpr u64 BIG_LEN = 20480ULL;
    ByteBuffer* big_data = nullptr;
    write_pattern_file(scratch, big_path, BIG_LEN, &big_data);

    TEST_ASSERT(fs_create_hardlink(scratch, big_path, peer_path) == STATUS_OK);
    set_special_mode(scratch, big_path);
    FileStat peer_before = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, peer_path, &peer_before) == STATUS_OK);
    TEST_ASSERT(peer_before.nlink == 2);

    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, big_path, 4096ULL, &buffer) == STATUS_OK
    );
    TEST_ASSERT(!buffer_is_mapped(buffer));
    TEST_ASSERT(
        buffer_apply_edit(
            buffer, (BufferApplySpec){ .delete_length = 5, .text = slice_from_cstr("HEAD1") },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .offset = 100,
                .delete_length = 4,
                .text = slice_from_cstr("TAIL2"),
            },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!buffer_is_mapped(buffer));

    FileStat peer_after = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, peer_path, &peer_after) == STATUS_OK);
    TEST_ASSERT(peer_after.ino == peer_before.ino);
    TEST_ASSERT((peer_after.mode & 07777U) == (peer_before.mode & 07777U));
    TEST_ASSERT(peer_after.size == BIG_LEN + 1ULL);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    assert_buffer_eq(buffer, byte_buffer_slice(big_data));
    byte_buffer_destroy(steps);
    buffer_destroy(buffer);

    Buffer* peer_reloaded = nullptr;
    TEST_ASSERT(
        buffer_open_file(
            test_allocator(), scratch, peer_path, DEFAULT_MMAP_THRESHOLD, &peer_reloaded
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_total_bytes(peer_reloaded) == BIG_LEN + 1ULL);
    u8 head_chk[5] = { 0 };
    TEST_ASSERT(buffer_read(peer_reloaded, 0, 5, head_chk) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(head_chk, 5), slice_from_cstr("HEAD1")));
    buffer_destroy(peer_reloaded);
    byte_buffer_destroy(big_data);
}

/**
 * verify saving inside a read-only directory falls back to in-place write when non-root.
 *
 * @param scratch scratch arena for filesystem helpers
 * @param dir_path temporary directory holding the test file
 */
static void check_ro_dir_inplace(Arena* scratch, ByteSlice dir_path) {
    if (fs_is_root()) {
        return;
    }
    ByteBuffer* ro_file = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &ro_file) == STATUS_OK);
    TEST_ASSERT(join_path(ro_file, dir_path, slice_from_cstr("rofile.txt")) == STATUS_OK);
    ByteSlice ro_path = byte_buffer_slice(ro_file);

    i32 ro_fd = -1;
    TEST_ASSERT(fs_open_inplace(scratch, ro_path, 0644U, &ro_fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(ro_fd, slice_from_cstr("old")) == STATUS_OK);
    fs_close(ro_fd);

    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, ro_path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .delete_length = 3,
                .text = slice_from_cstr("new-inplace"),
            },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(fs_chmod_path(scratch, dir_path, 0500U) == STATUS_OK);
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(fs_chmod_path(scratch, dir_path, 0700U) == STATUS_OK);
    buffer_destroy(buffer);
    buffer = nullptr;

    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, ro_path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    assert_buffer_eq(buffer, slice_from_cstr("new-inplace"));
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, ro_path) == STATUS_OK);
    byte_buffer_destroy(ro_file);
}

/**
 * exercise symlink preservation, external conflict checks, hard links, and read-only saves.
 */
static void test_atomic_save(void) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);

    ByteBuffer* directory = nullptr;
    ByteBuffer* path_main = nullptr;
    ByteBuffer* path_sym = nullptr;
    ByteBuffer* path_big = nullptr;
    ByteBuffer* path_peer = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path_main) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path_sym) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path_big) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path_peer) == STATUS_OK);

    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    ByteSlice dir_slice = byte_buffer_slice(directory);
    TEST_ASSERT(join_path(path_main, dir_slice, slice_from_cstr("real.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(path_sym, dir_slice, slice_from_cstr("sym.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(path_big, dir_slice, slice_from_cstr("big.txt")) == STATUS_OK);
    TEST_ASSERT(join_path(path_peer, dir_slice, slice_from_cstr("peer.txt")) == STATUS_OK);

    ByteSlice main_slice = byte_buffer_slice(path_main);
    ByteSlice sym_slice = byte_buffer_slice(path_sym);
    ByteSlice big_slice = byte_buffer_slice(path_big);
    ByteSlice peer_slice = byte_buffer_slice(path_peer);

    check_symlink_and_conflict(scratch, main_slice, sym_slice);
    check_hardlink_save(scratch, big_slice, peer_slice);
    check_ro_dir_inplace(scratch, dir_slice);

    TEST_ASSERT(fs_unlink(scratch, sym_slice) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, main_slice) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, big_slice) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, peer_slice) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, dir_slice) == STATUS_OK);

    byte_buffer_destroy(path_peer);
    byte_buffer_destroy(path_big);
    byte_buffer_destroy(path_sym);
    byte_buffer_destroy(path_main);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

typedef struct {
    u64 change_calls;
    u64 last_change_count;
    u64 undo_calls;
    u64 last_step_count;
    u64 saved_calls;
} ObserverSpy;

/**
 * record a buffer change callback invocation on the test spy.
 *
 * @param context pointer to ObserverSpy state
 * @param changes reported change set
 */
static void spy_on_changes(void* context, const ChangeSet* changes) {
    ObserverSpy* spy = static_cast(ObserverSpy*, context);
    spy->change_calls += 1;
    spy->last_change_count = change_set_count(changes);
}

/**
 * record an undo step callback invocation on the test spy.
 *
 * @param context pointer to ObserverSpy state
 * @param steps reported undo step array
 * @param count number of entries in steps
 */
static void spy_on_undo_steps(void* context, [[maybe_unused]] const UndoStep* steps, u64 count) {
    ObserverSpy* spy = static_cast(ObserverSpy*, context);
    spy->undo_calls += 1;
    spy->last_step_count = count;
}

/**
 * record a buffer save notification on the test spy.
 *
 * @param context pointer to ObserverSpy state
 */
static void spy_on_saved(void* context) {
    ObserverSpy* spy = static_cast(ObserverSpy*, context);
    spy->saved_calls += 1;
}

/**
 * verify TextSource behavior on an empty ByteSlice backing store.
 */
static void check_empty_text_source(void) {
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

    LineLookupResult lookup0 = text_source_line_at(empty_src, byte_offset(0));
    TEST_ASSERT(
        lookup0.status == STATUS_OK && lookup0.line.raw == 0 && lookup0.line_start.raw == 0
    );
    TEST_ASSERT(text_source_line_at(empty_src, byte_offset(1)).status == STATUS_ERR_INVALID);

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
}

/**
 * verify TextSource line lookups, chunk traversal, and UTF-8 snapping on a sample slice.
 */
static void test_text_source_slice(void) {
    check_empty_text_source();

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

    LineLookupResult l_a = text_source_line_at(src, byte_offset(0));
    LineLookupResult l_nl = text_source_line_at(src, byte_offset(2));
    LineLookupResult l_e = text_source_line_at(src, byte_offset(3));
    LineLookupResult l_eof = text_source_line_at(src, byte_offset(14));
    TEST_ASSERT(l_a.status == STATUS_OK && l_a.line.raw == 0 && l_a.line_start.raw == 0);
    TEST_ASSERT(l_nl.status == STATUS_OK && l_nl.line.raw == 0 && l_nl.line_start.raw == 0);
    TEST_ASSERT(l_e.status == STATUS_OK && l_e.line.raw == 1 && l_e.line_start.raw == 3);
    TEST_ASSERT(l_eof.status == STATUS_OK && l_eof.line.raw == 3 && l_eof.line_start.raw == 11);

    u8 copy[6] = { 0 };
    TEST_ASSERT(text_source_read_bytes(src, byte_offset(3), 6, copy) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(copy, 6), slice_sub(text, 3, 9)));
    TEST_ASSERT(text_source_read_bytes(src, byte_offset(10), 5, copy) == STATUS_ERR_INVALID);

    ByteOffset chunk_start = byte_offset(0);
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

/**
 * assert TextSource line start and range queries match the direct Buffer API.
 *
 * @param buffer buffer backing source
 * @param source text source view over buffer
 */
static void check_line_parity(const Buffer* buffer, TextSource source) {
    u64 lines = buffer_line_count(buffer);
    TEST_ASSERT(text_source_line_count(source) == lines);
    for (u64 line = 0; line <= lines; line += 1) {
        u64 expected_start = 0;
        ExecStatus st_start = buffer_line_start(buffer, line, &expected_start);
        ByteOffsetResult got_start = text_source_line_start(source, line_index(line));
        ByteOffsetResult typed_start = buffer_line_offset(buffer, line_index(line));
        TEST_ASSERT(got_start.status == st_start && typed_start.status == st_start);
        if (st_start == STATUS_OK) {
            TEST_ASSERT(got_start.offset.raw == expected_start);
            TEST_ASSERT(typed_start.offset.raw == expected_start);
        }

        u64 exp_r_start = 0;
        u64 exp_r_end = 0;
        ExecStatus st_range = buffer_line_range(buffer, line, &exp_r_start, &exp_r_end);
        LineRangeResult got_range = text_source_line_range(source, line_index(line));
        LineRangeResult typed_range = buffer_line_span(buffer, line_index(line));
        TEST_ASSERT(got_range.status == st_range && typed_range.status == st_range);
        if (st_range == STATUS_OK) {
            TEST_ASSERT(got_range.start.raw == exp_r_start && got_range.end.raw == exp_r_end);
            TEST_ASSERT(typed_range.start.raw == exp_r_start && typed_range.end.raw == exp_r_end);
        }
    }
}

/**
 * assert forward and backward chunk traversal matches the flattened buffer text.
 *
 * @param source text source view over the buffer
 * @param full_text flattened expected buffer contents
 */
static void check_chunk_walk_parity(TextSource source, ByteSlice full_text) {
    u64 total = full_text.len;
    u64 walk = 0;
    while (walk < total) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(source, byte_offset(walk), &chunk_start);
        TEST_ASSERT(chunk.len > 0);
        TEST_ASSERT(chunk_start.raw <= walk);
        TEST_ASSERT(chunk_start.raw + chunk.len > walk);
        u64 rel = walk - chunk_start.raw;
        TEST_ASSERT(slice_eq(
            slice_sub(chunk, rel, chunk.len),
            slice_sub(full_text, walk, chunk_start.raw + chunk.len)
        ));
        walk = chunk_start.raw + chunk.len;
    }
    ByteOffset eof_start = byte_offset(0);
    TEST_ASSERT(text_source_chunk_at(source, byte_offset(total), &eof_start).len == 0);
    TEST_ASSERT(eof_start.raw == total);

    u64 back = total;
    while (back > 0) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_before(source, byte_offset(back), &chunk_start);
        TEST_ASSERT(chunk.len > 0);
        TEST_ASSERT(chunk_start.raw < back);
        TEST_ASSERT(chunk_start.raw + chunk.len == back);
        TEST_ASSERT(slice_eq(chunk, slice_sub(full_text, chunk_start.raw, back)));
        back = chunk_start.raw;
    }
    TEST_ASSERT(text_source_chunk_before(source, byte_offset(0), &eof_start).len == 0);
}

/**
 * assert line lookup and codepoint snap parity across every byte offset in buffer.
 *
 * @param buffer buffer backing source
 * @param source text source view over buffer
 * @param total total byte length of buffer
 */
static void check_lookup_snap_parity(const Buffer* buffer, TextSource source, u64 total) {
    for (u64 offset = 0; offset <= total + 1; offset += 1) {
        u64 exp_line = 0;
        u64 exp_lstart = 0;
        ExecStatus st_lookup = buffer_line_at(buffer, offset, &exp_line, &exp_lstart);
        LineLookupResult got_lookup = text_source_line_at(source, byte_offset(offset));
        LineLookupResult typed_lookup = buffer_lookup_line(buffer, byte_offset(offset));
        TEST_ASSERT(got_lookup.status == st_lookup && typed_lookup.status == st_lookup);
        if (st_lookup == STATUS_OK) {
            TEST_ASSERT(got_lookup.line.raw == exp_line && got_lookup.line_start.raw == exp_lstart);
            TEST_ASSERT(
                typed_lookup.line.raw == exp_line && typed_lookup.line_start.raw == exp_lstart
            );
        }
        TEST_ASSERT(
            text_source_snap_floor(source, byte_offset(offset)).raw
            == buffer_snap_codepoint_floor(buffer, offset)
        );
        TEST_ASSERT(
            text_source_snap_ceil(source, byte_offset(offset)).raw
            == buffer_snap_codepoint_ceil(buffer, offset)
        );
    }
}

/**
 * verify parity between TextSource and direct Buffer APIs across fragmented pieces.
 */
static void test_source_buffer_parity(void) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TextSource src = buffer_text_source(buffer);
    TEST_ASSERT(text_source_is_valid(src));
    TEST_ASSERT(text_source_total_bytes(src) == 0);
    TEST_ASSERT(text_source_line_count(src) == 1);

    static const u8 PART1[] = { 'h', 'e', 'l', 'l', 'o', '\n', 0xC3, 0xA9 };
    static const u8 PART2[] = { '\n', 0xF0, 0x9F, 0x98, 0x80, '!', '\n', 'z' };
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){ .text = slice_from_parts(PART1, static_cast(u64, sizeof(PART1))) },
            nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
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
            buffer, (BufferApplySpec){ .offset = 5, .text = slice_from_cstr("!!") }, nullptr
        )
        == STATUS_OK
    );

    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(text_source_total_bytes(src) == total);
    check_line_parity(buffer, src);

    ByteBuffer* full = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &full) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(full, total) == STATUS_OK);
    TEST_ASSERT(
        text_source_read_bytes(src, byte_offset(0), total, byte_buffer_mutable_data(full))
        == STATUS_OK
    );
    ByteSlice full_s = byte_buffer_slice(full);
    assert_buffer_eq(buffer, full_s);
    check_lookup_snap_parity(buffer, src, total);
    check_chunk_walk_parity(src, full_s);
    byte_buffer_destroy(full);
    buffer_destroy(buffer);
}

/**
 * verify save notifications and that detaching silences subsequent observer events.
 *
 * @param buffer buffer under test
 * @param observer attached observer handle
 * @param spy spy tracking callback counts
 * @param steps scratch byte buffer for undo operations
 */
static void check_observer_save_detach(
    Buffer* buffer,
    BufferObserver observer,
    ObserverSpy* spy,
    ByteBuffer* steps
) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    ByteBuffer* directory = nullptr;
    ByteBuffer* file_path = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &file_path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(
        join_path(file_path, byte_buffer_slice(directory), slice_from_cstr("obs.txt")) == STATUS_OK
    );
    ByteSlice path_s = byte_buffer_slice(file_path);
    TEST_ASSERT(buffer_save(buffer, scratch, path_s, true) == STATUS_OK);
    TEST_ASSERT(spy->saved_calls == 1);

    buffer_detach_observer(buffer, observer);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = slice_from_cstr("x") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), true) == STATUS_OK);
    TEST_ASSERT(spy->change_calls == 2);
    TEST_ASSERT(spy->undo_calls == 3);
    TEST_ASSERT(spy->saved_calls == 1);

    buffer_detach_observer(nullptr, observer);
    buffer_detach_observer(buffer, observer);

    TEST_ASSERT(fs_unlink(scratch, path_s) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(file_path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/**
 * verify observer validation, duplicate rejection, event dispatch, and detachment.
 */
static void test_observer_dispatch(void) {
    BufferObserver empty_obs = { 0 };
    TEST_ASSERT(!buffer_observer_is_valid(empty_obs));

    static const BufferObserverVtable vtable = {
        .on_changes = spy_on_changes,
        .on_undo_steps = spy_on_undo_steps,
        .on_saved = spy_on_saved,
    };

    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(buffer_attach_observer(nullptr, empty_obs) == STATUS_ERR_INVALID);
    TEST_ASSERT(buffer_attach_observer(buffer, empty_obs) == STATUS_ERR_INVALID);

    ObserverSpy spy = { 0 };
    BufferObserver observer = { .vtable = &vtable, .context = &spy };
    TEST_ASSERT(buffer_attach_observer(buffer, observer) == STATUS_OK);
    TEST_ASSERT(buffer_attach_observer(buffer, observer) == STATUS_ERR_CONFLICT);

    UndoId first_id = UNDO_NULL;
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = slice_from_cstr("alpha") }, &first_id)
        == STATUS_OK
    );
    TEST_ASSERT(spy.change_calls == 1);
    TEST_ASSERT(spy.last_change_count == 1);

    TEST_ASSERT(buffer_begin_edit(buffer, slice_empty()) == STATUS_OK);
    TEST_ASSERT(
        buffer_edit_replace(
            buffer, (BufferReplaceSpec){ .offset = 5, .text = slice_from_cstr(" beta") }
        )
            .status
        == STATUS_OK
    );
    UndoId second_id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(buffer, slice_empty(), &second_id) == STATUS_OK);
    TEST_ASSERT(spy.change_calls == 2);
    TEST_ASSERT(spy.last_change_count == 1);

    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &steps) == STATUS_OK);
    TEST_ASSERT(buffer_undo(buffer, steps) == STATUS_OK);
    TEST_ASSERT(spy.undo_calls == 1);
    TEST_ASSERT(spy.last_step_count == 1);

    TEST_ASSERT(buffer_redo(buffer, steps) == STATUS_OK);
    TEST_ASSERT(spy.undo_calls == 2);
    TEST_ASSERT(spy.last_step_count == 1);

    TEST_ASSERT(
        buffer_checkout_undo(buffer, undo_tree_root(buffer_undo_tree(buffer)), steps) == STATUS_OK
    );
    TEST_ASSERT(spy.undo_calls == 3);
    TEST_ASSERT(spy.last_step_count == 2);

    check_observer_save_detach(buffer, observer, &spy, steps);
    byte_buffer_destroy(steps);
    buffer_destroy(buffer);
}

/**
 * run the shared TextSource Liskov contract suite on slice and buffer implementations.
 */
static void test_text_source_contracts(void) {
    ByteSlice empty_text = SLICE_LIT("");
    verify_text_source_contract(text_source_from_slice(&empty_text), empty_text);

    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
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
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);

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
    TEST_ASSERT(undo_id_eq(buffer_saved_undo(buffer), base_id));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(buffer)) == 1U);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    assert_buffer_eq(buffer, SLICE_LIT("hello world"));

    buffer_destroy(buffer);
}

/**
 * run all buffer unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "open_edit_noop_and_branching", test_edit_noop_branch },
        { "undo_limit_and_compaction", test_undo_cap_compact },
        { "truncated_source", test_truncated_source },
        { "save_fifo", test_save_fifo },
        { "atomic_mode", test_atomic_mode },
        { "smart_atomic_save_suite", test_atomic_save },
        { "text_source_slice", test_text_source_slice },
        { "text_source_buffer_parity", test_source_buffer_parity },
        { "text_source_contracts", test_text_source_contracts },
        { "buffer_edit_handle", test_buffer_edit_handle },
        { "buffer_observer_dispatch", test_observer_dispatch },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
