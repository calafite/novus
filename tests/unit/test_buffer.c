/*
 * author: Walter Linhares
 * created: 2026-09-14
 * modified: 2026-12-31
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

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <unistd.h>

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

static constexpr u32 COMPACT_PIECES = 1000U;
static constexpr u32 COMPACT_EDITS = 200U;

/**
 * verify an undo limit does not compact the whole piece tree at nearly every edit.
 */
static void test_compact_spacing(void) {
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    for (u32 index = 0; index < COMPACT_PIECES; index += 1U) {
        const BufferApplySpec spec = { .offset = index / 2U, .text = slice_from_cstr("x") };
        TEST_ASSERT(buffer_apply_edit(buffer, spec, nullptr) == STATUS_OK);
    }
    TEST_ASSERT(buffer_cap_undo(buffer, 1U) == STATUS_OK);
    TEST_ASSERT(buffer_compact_pieces(buffer) == STATUS_OK);
    u32 compactions = 0;
    u64 capacity = buffer_tree_stats(buffer).node_capacity;
    for (u32 index = 0; index < COMPACT_EDITS; index += 1U) {
        const BufferApplySpec spec = { .offset = index, .text = slice_from_cstr("y") };
        TEST_ASSERT(buffer_apply_edit(buffer, spec, nullptr) == STATUS_OK);
        const u64 after = buffer_tree_stats(buffer).node_capacity;
        if (after != capacity) {
            compactions += 1U;
        }
        capacity = after;
    }
    TEST_ASSERT(compactions <= COMPACT_EDITS / 10U);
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

typedef struct {
    Arena* scratch;
    ByteSlice path;
    ByteSlice other_path;
    ByteBuffer* temp_path;
    bool make_fifo;
    bool make_symlink;
    bool write_existing;
    bool remove_target;
} SaveRace;

/** replace the temporary name after Novus has written through its descriptor. */
static void inject_temp_replacement(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    TEST_ASSERT(byte_buffer_append(race->temp_path, path) == STATUS_OK);
    const char* temp_name = nullptr;
    TEST_ASSERT(arena_push_cstr(race->scratch, path, &temp_name) == STATUS_OK);
    TEST_ASSERT(unlink(temp_name) == 0);
    TEST_ASSERT(fs_create_file(race->scratch, path, 0600) == STATUS_OK);
}

/**
 * create or change the destination after the save conflict check.
 *
 * @param context save race instructions supplied by the test
 * @param target_exists true when the save started with an existing target
 */
static void inject_save_race(void* context, bool target_exists) {
    SaveRace* race = static_cast(SaveRace*, context);
    TEST_ASSERT(target_exists == race->write_existing);
    const char* path = nullptr;
    TEST_ASSERT(arena_push_cstr(race->scratch, race->path, &path) == STATUS_OK);
    if (race->remove_target) {
        TEST_ASSERT(unlink(path) == 0);
        return;
    }
    if (race->make_fifo) {
        if (target_exists) {
            TEST_ASSERT(unlink(path) == 0);
        }
        TEST_ASSERT(mkfifo(path, 0600) == 0);
        return;
    }
    if (race->make_symlink) {
        if (target_exists) {
            TEST_ASSERT(unlink(path) == 0);
        }
        const char* other_path = nullptr;
        TEST_ASSERT(arena_push_cstr(race->scratch, race->other_path, &other_path) == STATUS_OK);
        TEST_ASSERT(symlink(other_path, path) == 0);
        return;
    }
    if (!target_exists) {
        i32 descriptor = -1;
        TEST_ASSERT(fs_open_inplace(race->scratch, race->path, 0600, &descriptor) == STATUS_OK);
        TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("arrived")) == STATUS_OK);
        fs_close(descriptor);
        return;
    }
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(race->scratch, race->path, 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_truncate(descriptor, 0) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("external")) == STATUS_OK);
    fs_close(descriptor);
}

/** replace a published file after its descriptor state has been captured. */
static void inject_post_publish_write(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    TEST_ASSERT(slice_eq(path, race->path));
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(race->scratch, path, 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_truncate(descriptor, 0) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("external")) == STATUS_OK);
    fs_close(descriptor);
}

/** replace a hard-linked destination after its recovery copy has been made. */
static void inject_inplace_replacement(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    const char* target = nullptr;
    TEST_ASSERT(arena_push_cstr(race->scratch, path, &target) == STATUS_OK);
    TEST_ASSERT(unlink(target) == 0);
    TEST_ASSERT(fs_create_file(race->scratch, path, 0600) == STATUS_OK);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(race->scratch, path, 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("external")) == STATUS_OK);
    fs_close(descriptor);
}

/** create a symlink during the forced publication fallback. */
static void inject_fallback_link(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    TEST_ASSERT(slice_eq(path, race->path));
    inject_save_race(context, false);
}

/** replace an existing target with a symlink at the final metadata check. */
static void inject_existing_link(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    TEST_ASSERT(slice_eq(path, race->path));
    inject_save_race(context, true);
}

/** append through a hard-link alias after Novus writes the in-place target. */
static void inject_inplace_append(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    TEST_ASSERT(slice_eq(path, race->path));
    const char* alias = nullptr;
    TEST_ASSERT(arena_push_cstr(race->scratch, race->other_path, &alias) == STATUS_OK);
    i32 descriptor = static_cast(i32, open(alias, O_WRONLY));
    TEST_ASSERT(descriptor >= 0);
    TEST_ASSERT(lseek(descriptor, 0, SEEK_END) >= 0);
    TEST_ASSERT(write(descriptor, "external", 8) == 8);
    close(descriptor);
}

/** report a simulated directory sync failure after successful publication. */
static ExecStatus fail_parent_sync(void* context, ByteSlice path) {
    static_cast(void, context);
    static_cast(void, path);
    return STATUS_ERR_IO;
}

/** preserve a destination file created after a new-path check. */
static void check_late_file(Arena* scratch, ByteSlice directory, ByteBuffer* path) {
    TEST_ASSERT(join_path(path, directory, SLICE_LIT("late-file")) == STATUS_OK);
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch, .path = byte_buffer_slice(path) };
    BufferSaveInjection injection = { .hook = inject_save_race, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, race.path, false, &injection) == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    Buffer* appeared = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, race.path, 4096, &appeared) == STATUS_OK
    );
    assert_buffer_eq(appeared, SLICE_LIT("arrived"));
    buffer_destroy(appeared);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
}

/** refuse to publish a replacement for the temporary inode Novus wrote. */
static void check_temp_replacement(Arena* scratch, ByteSlice directory, ByteBuffer* path) {
    TEST_ASSERT(join_path(path, directory, SLICE_LIT("temp-race")) == STATUS_OK);
    Buffer* buffer = nullptr;
    ByteBuffer* temp_path = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &temp_path) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = {
        .scratch = scratch,
        .path = byte_buffer_slice(path),
        .temp_path = temp_path,
    };
    BufferSaveInjection injection = { .temp_hook = inject_temp_replacement, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, race.path, false, &injection) == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    FsKind kind = FS_KIND_NONE;
    TEST_ASSERT(fs_path_kind(scratch, race.path, &kind) == STATUS_OK);
    TEST_ASSERT(kind == FS_KIND_NONE);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(temp_path)) == STATUS_OK);
    byte_buffer_destroy(temp_path);
    buffer_destroy(buffer);
}

/** preserve a FIFO created after a new-path check. */
static void check_late_fifo(Arena* scratch, ByteSlice directory, ByteBuffer* path) {
    TEST_ASSERT(join_path(path, directory, SLICE_LIT("late-pipe")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(path), 0600) == STATUS_OK);
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = {
        .scratch = scratch,
        .path = byte_buffer_slice(path),
        .make_fifo = true,
        .write_existing = true,
    };
    BufferSaveInjection injection = { .hook = inject_save_race, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, race.path, true, &injection) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
}

/** preserve an existing file changed after its conflict check. */
static void check_changed_file(Arena* scratch, ByteSlice directory, ByteBuffer* path, bool fifo) {
    TEST_ASSERT(join_path(path, directory, SLICE_LIT("changed")) == STATUS_OK);
    SaveRace race = { .scratch = scratch, .path = byte_buffer_slice(path) };
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, race.path, 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("original")) == STATUS_OK);
    fs_close(descriptor);
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_open_file(test_allocator(), scratch, race.path, 4096, &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    race.write_existing = true;
    race.make_fifo = fifo;
    BufferSaveInjection injection = { .hook = inject_save_race, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection)
        == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    if (!fifo) {
        Buffer* changed = nullptr;
        TEST_ASSERT(
            buffer_open_file(test_allocator(), scratch, race.path, 4096, &changed) == STATUS_OK
        );
        assert_buffer_eq(changed, SLICE_LIT("external"));
        buffer_destroy(changed);
    }
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
}

/** do not recreate a target removed after the initial save check. */
static void check_removed_inplace_target(Arena* scratch, ByteSlice directory) {
    ByteBuffer* path = nullptr;
    ByteBuffer* peer = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &peer) == STATUS_OK);
    TEST_ASSERT(join_path(path, directory, SLICE_LIT("removed")) == STATUS_OK);
    TEST_ASSERT(join_path(peer, directory, SLICE_LIT("peer")) == STATUS_OK);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, byte_buffer_slice(path), 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("original")) == STATUS_OK);
    fs_close(descriptor);
    const char* source = nullptr;
    const char* alias = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &source) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(peer), &alias) == STATUS_OK);
    TEST_ASSERT(link(source, alias) == 0);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = {
        .scratch = scratch,
        .path = byte_buffer_slice(path),
        .write_existing = true,
        .remove_target = true,
    };
    BufferSaveInjection injection = { .hook = inject_save_race, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection)
        == STATUS_ERR_CONFLICT
    );
    FsKind kind = FS_KIND_NONE;
    TEST_ASSERT(fs_path_kind(scratch, byte_buffer_slice(path), &kind) == STATUS_OK);
    TEST_ASSERT(kind == FS_KIND_NONE);
    TEST_ASSERT(fs_path_kind(scratch, byte_buffer_slice(peer), &kind) == STATUS_OK);
    TEST_ASSERT(kind == FS_KIND_FILE);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(peer)) == STATUS_OK);
    byte_buffer_destroy(peer);
    byte_buffer_destroy(path);
}

/** preserve late files and a changed existing target during save. */
static void test_save_publication_races(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    ByteSlice root = byte_buffer_slice(directory);
    check_late_file(scratch, root, path);
    check_temp_replacement(scratch, root, path);
    check_late_fifo(scratch, root, path);
    check_changed_file(scratch, root, path, false);
    check_changed_file(scratch, root, path, true);
    check_removed_inplace_target(scratch, root);
    TEST_ASSERT(fs_remove_dir(scratch, root) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** count a replaced file as saved when only its parent sync fails. */
static void test_save_sync_failure(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("saved")) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("saved") }, nullptr)
        == STATUS_OK
    );
    BufferSaveInjection injection = { .sync_hook = fail_parent_sync };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, byte_buffer_slice(path), false, &injection)
        == STATUS_OK
    );
    TEST_ASSERT(!buffer_is_dirty(buffer));
    TEST_ASSERT(buffer_durability_unknown(buffer));
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    buffer_destroy(buffer);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** keep an external write visible to the next save conflict check. */
static void test_save_postpub_write(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("published")) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch, .path = byte_buffer_slice(path) };
    BufferSaveInjection injection = { .publish_hook = inject_post_publish_write, .context = &race };
    TEST_ASSERT(buffer_save_with_hook(buffer, scratch, race.path, false, &injection) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edit") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_ERR_CONFLICT);
    Buffer* changed = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, race.path, 4096, &changed) == STATUS_OK
    );
    assert_buffer_eq(changed, SLICE_LIT("external"));
    buffer_destroy(changed);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** move the containing directory after publication so its real sync fails. */
static void move_sync_parent(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    static_cast(void, path);
    TEST_ASSERT(fs_rename_replace(race->scratch, race->path, race->other_path) == STATUS_OK);
}

/** propagate a real parent directory sync error to the saved buffer. */
static void test_real_sync_failure(void) {
    Arena* scratch = nullptr;
    ByteBuffer* root = nullptr;
    ByteBuffer* parent = nullptr;
    ByteBuffer* moved = nullptr;
    ByteBuffer* path = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &parent) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &moved) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, root) == STATUS_OK);
    TEST_ASSERT(join_path(parent, byte_buffer_slice(root), SLICE_LIT("parent")) == STATUS_OK);
    TEST_ASSERT(join_path(moved, byte_buffer_slice(root), SLICE_LIT("moved")) == STATUS_OK);
    TEST_ASSERT(fs_mkdir(scratch, byte_buffer_slice(parent), 0700) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(parent), SLICE_LIT("file")) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("saved") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(parent),
                      .other_path = byte_buffer_slice(moved) };
    BufferSaveInjection injection = { .publish_hook = move_sync_parent, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, byte_buffer_slice(path), false, &injection)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_durability_unknown(buffer));
    TEST_ASSERT(!buffer_is_dirty(buffer));
    TEST_ASSERT(join_path(path, byte_buffer_slice(moved), SLICE_LIT("file")) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(moved)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(root)) == STATUS_OK);
    buffer_destroy(buffer);
    byte_buffer_destroy(path);
    byte_buffer_destroy(moved);
    byte_buffer_destroy(parent);
    byte_buffer_destroy(root);
    arena_destroy(scratch);
}

/** refuse a late symlink in the forced unsupported-publication fallback. */
static void test_save_fallback_symlink(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* other = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("target")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(directory), SLICE_LIT("other")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(other), 0600) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(path),
                      .other_path = byte_buffer_slice(other),
                      .make_symlink = true };
    BufferSaveInjection injection = { .hook = inject_save_race,
                                      .unsupported_publish = true,
                                      .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, race.path, true, &injection) == STATUS_ERR_INVALID
    );
    bool is_link = false;
    TEST_ASSERT(fs_is_symlink(scratch, race.path, &is_link) == STATUS_OK && is_link);
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, race.other_path) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    buffer_destroy(buffer);
    byte_buffer_destroy(other);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** keep an external replacement conflicted after an open file is renamed. */
static void test_rename_refresh(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* source = nullptr;
    ByteBuffer* destination = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &source) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &destination) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(source, byte_buffer_slice(directory), SLICE_LIT("before")) == STATUS_OK);
    TEST_ASSERT(
        join_path(destination, byte_buffer_slice(directory), SLICE_LIT("after")) == STATUS_OK
    );
    i32 descriptor = -1;
    TEST_ASSERT(
        fs_open_inplace(scratch, byte_buffer_slice(source), 0600, &descriptor) == STATUS_OK
    );
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("accepted")) == STATUS_OK);
    fs_close(descriptor);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(source), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        fs_rename(scratch, byte_buffer_slice(source), byte_buffer_slice(destination)) == STATUS_OK
    );
    TEST_ASSERT(buffer_set_path(buffer, byte_buffer_slice(destination)) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(source), 0600) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(destination)) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(destination), 0600) == STATUS_OK);
    TEST_ASSERT(
        buffer_refresh_disk_stat(buffer, scratch, byte_buffer_slice(destination)) == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edited") }, nullptr)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_ERR_CONFLICT);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(source)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(destination)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(destination);
    byte_buffer_destroy(source);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** preserve a replacement file when an in-place save's path changes after backup. */
static void test_save_inplace_race(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* peer = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &peer) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("linked")) == STATUS_OK);
    TEST_ASSERT(join_path(peer, byte_buffer_slice(directory), SLICE_LIT("peer")) == STATUS_OK);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, byte_buffer_slice(path), 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("original")) == STATUS_OK);
    fs_close(descriptor);
    const char* path_cstr = nullptr;
    const char* peer_cstr = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &path_cstr) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(peer), &peer_cstr) == STATUS_OK);
    TEST_ASSERT(link(path_cstr, peer_cstr) == 0);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(
            buffer, (BufferApplySpec){ .delete_length = 8, .text = SLICE_LIT("buffer") }, nullptr
        )
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch, .path = byte_buffer_slice(path) };
    BufferSaveInjection injection = { .inplace_hook = inject_inplace_replacement,
                                      .context = &race };
    ExecStatus save_status =
        buffer_save_with_hook(buffer, scratch, slice_empty(), true, &injection);
    TEST_ASSERT(save_status == STATUS_ERR_CONFLICT);
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(fs_open_read(scratch, byte_buffer_slice(path), &descriptor) == STATUS_OK);
    u8 bytes[16] = { 0 };
    TEST_ASSERT(read(descriptor, bytes, sizeof(bytes)) == 8);
    fs_close(descriptor);
    TEST_ASSERT(memcmp(bytes, "external", 8) == 0);
    TEST_ASSERT(fs_open_read(scratch, byte_buffer_slice(peer), &descriptor) == STATUS_OK);
    memset(bytes, 0, sizeof(bytes));
    TEST_ASSERT(read(descriptor, bytes, sizeof(bytes)) == 8);
    fs_close(descriptor);
    TEST_ASSERT(memcmp(bytes, "original", 8) == 0);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(peer)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(peer);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** retain recovery data and reject an append that races an in-place save. */
static void check_save_inplace_postwrite(bool replace) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* peer = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &peer) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("target")) == STATUS_OK);
    TEST_ASSERT(join_path(peer, byte_buffer_slice(directory), SLICE_LIT("alias")) == STATUS_OK);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, byte_buffer_slice(path), 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("original")) == STATUS_OK);
    fs_close(descriptor);
    const char* source = nullptr;
    const char* alias = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &source) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(peer), &alias) == STATUS_OK);
    TEST_ASSERT(link(source, alias) == 0);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = {
        .scratch = scratch,
        .path = byte_buffer_slice(path),
        .other_path = byte_buffer_slice(peer),
    };
    BufferSaveInjection injection = { .postwrite_hook = inject_inplace_append, .context = &race };
    if (replace) {
        injection.postwrite_hook = inject_inplace_replacement;
    }
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection)
        == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    ByteSlice recovery = buffer_recovery_path(buffer);
    TEST_ASSERT(recovery.len > 0);
    TEST_ASSERT(recovery.len > byte_buffer_length(directory));
    TEST_ASSERT(
        slice_eq(slice_take(recovery, byte_buffer_length(directory)), byte_buffer_slice(directory))
    );
    TEST_ASSERT(fs_unlink(scratch, recovery) == STATUS_OK);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(peer)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(peer);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** retarget the path used to open the buffer after the write. */
static void inject_retarget(void* context, ByteSlice path) {
    SaveRace* race = static_cast(SaveRace*, context);
    static_cast(void, path);
    const char* link_name = nullptr;
    const char* target = nullptr;
    TEST_ASSERT(arena_push_cstr(race->scratch, race->path, &link_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(race->scratch, race->other_path, &target) == STATUS_OK);
    TEST_ASSERT(unlink(link_name) == 0);
    TEST_ASSERT(symlink(target, link_name) == 0);
}

/** retarget an opened link after a new-file conflict check. */
static void inject_new_retarget(void* context, bool exists) {
    TEST_ASSERT(!exists);
    inject_retarget(context, slice_empty());
}

/** preserve the recovery copy when the opened symlink is retargeted. */
static void test_inplace_retarget(void) {
    Arena* scratch = nullptr;
    ByteBuffer* root = nullptr;
    ByteBuffer* old = nullptr;
    ByteBuffer* peer = nullptr;
    ByteBuffer* link_path = nullptr;
    ByteBuffer* other = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &old) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &peer) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &link_path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, root) == STATUS_OK);
    TEST_ASSERT(join_path(old, byte_buffer_slice(root), SLICE_LIT("old")) == STATUS_OK);
    TEST_ASSERT(join_path(peer, byte_buffer_slice(root), SLICE_LIT("peer")) == STATUS_OK);
    TEST_ASSERT(join_path(link_path, byte_buffer_slice(root), SLICE_LIT("draft")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(root), SLICE_LIT("new")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(old), 0600) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(other), 0600) == STATUS_OK);
    const char* old_name = nullptr;
    const char* peer_name = nullptr;
    const char* link_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(old), &old_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(peer), &peer_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(link_path), &link_name) == STATUS_OK);
    TEST_ASSERT(link(old_name, peer_name) == 0);
    TEST_ASSERT(symlink(old_name, link_name) == 0);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(link_path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edited") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(link_path),
                      .other_path = byte_buffer_slice(other) };
    BufferSaveInjection injection = { .postwrite_hook = inject_retarget, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection)
        == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(buffer_recovery_path(buffer).len > 0);
    TEST_ASSERT(fs_unlink(scratch, buffer_recovery_path(buffer)) == STATUS_OK);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(link_path)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(old)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(peer)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(other)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(root)) == STATUS_OK);
    byte_buffer_destroy(other);
    byte_buffer_destroy(link_path);
    byte_buffer_destroy(peer);
    byte_buffer_destroy(old);
    byte_buffer_destroy(root);
    arena_destroy(scratch);
}

/** reject an atomic save when the opened symlink is retargeted. */
static void test_atomic_retarget(void) {
    Arena* scratch = nullptr;
    ByteBuffer* root = nullptr;
    ByteBuffer* old = nullptr;
    ByteBuffer* peer = nullptr;
    ByteBuffer* link_path = nullptr;
    ByteBuffer* other = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &old) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &peer) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &link_path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, root) == STATUS_OK);
    TEST_ASSERT(join_path(old, byte_buffer_slice(root), SLICE_LIT("old")) == STATUS_OK);
    TEST_ASSERT(join_path(peer, byte_buffer_slice(root), SLICE_LIT("peer")) == STATUS_OK);
    TEST_ASSERT(join_path(link_path, byte_buffer_slice(root), SLICE_LIT("draft")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(root), SLICE_LIT("new")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(old), 0600) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(other), 0600) == STATUS_OK);
    const char* old_name = nullptr;
    const char* peer_name = nullptr;
    const char* link_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(old), &old_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(peer), &peer_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(link_path), &link_name) == STATUS_OK);
    TEST_ASSERT(symlink(old_name, link_name) == 0);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(link_path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edited") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(link_path),
                      .other_path = byte_buffer_slice(other) };
    BufferSaveInjection injection = { .fallback_hook = inject_retarget, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection)
        == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(link_path)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(old)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(other)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(root)) == STATUS_OK);
    byte_buffer_destroy(other);
    byte_buffer_destroy(link_path);
    byte_buffer_destroy(peer);
    byte_buffer_destroy(old);
    byte_buffer_destroy(root);
    arena_destroy(scratch);
}

/** reject a new save when the opened symlink is retargeted. */
static void test_new_retarget(void) {
    Arena* scratch = nullptr;
    ByteBuffer* root = nullptr;
    ByteBuffer* old = nullptr;
    ByteBuffer* peer = nullptr;
    ByteBuffer* link_path = nullptr;
    ByteBuffer* other = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &old) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &peer) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &link_path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, root) == STATUS_OK);
    TEST_ASSERT(join_path(old, byte_buffer_slice(root), SLICE_LIT("old")) == STATUS_OK);
    TEST_ASSERT(join_path(peer, byte_buffer_slice(root), SLICE_LIT("peer")) == STATUS_OK);
    TEST_ASSERT(join_path(link_path, byte_buffer_slice(root), SLICE_LIT("draft")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(root), SLICE_LIT("new")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(other), 0600) == STATUS_OK);
    const char* old_name = nullptr;
    const char* peer_name = nullptr;
    const char* link_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(old), &old_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(peer), &peer_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(link_path), &link_name) == STATUS_OK);
    TEST_ASSERT(symlink(old_name, link_name) == 0);
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(link_path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edited") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(link_path),
                      .other_path = byte_buffer_slice(other) };
    BufferSaveInjection injection = { .hook = inject_new_retarget, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection)
        == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(link_path)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(other)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(root)) == STATUS_OK);
    byte_buffer_destroy(other);
    byte_buffer_destroy(link_path);
    byte_buffer_destroy(peer);
    byte_buffer_destroy(old);
    byte_buffer_destroy(root);
    arena_destroy(scratch);
}

/** reject both in-place appends and path replacements. */
static void test_save_inplace_append(void) {
    check_save_inplace_postwrite(false);
    check_save_inplace_postwrite(true);
}

/** verify an on-disk file still contains the original recovery bytes. */
static void check_original(Arena* scratch, ByteSlice path) {
    Buffer* original = nullptr;
    TEST_ASSERT(buffer_open_file(test_allocator(), scratch, path, 4096, &original) == STATUS_OK);
    assert_buffer_eq(original, SLICE_LIT("original"));
    buffer_destroy(original);
}

/** set a temporary state root while retaining the previous value in the arena. */
static const char* set_state_root(Arena* scratch, ByteSlice path) {
    const char* old_env = getenv("XDG_STATE_HOME");
    const char* saved_env = nullptr;
    if (old_env != nullptr) {
        TEST_ASSERT(arena_push_cstr(scratch, slice_from_cstr(old_env), &saved_env) == STATUS_OK);
    }
    const char* state_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, path, &state_name) == STATUS_OK);
    TEST_ASSERT(setenv("XDG_STATE_HOME", state_name, 1) == 0);
    return saved_env;
}

/** simulate a persistent failure to sync the state directory entry. */
static ExecStatus fail_state_sync(void* context, ByteSlice path) {
    static_cast(void, context);
    if (slice_ends_with(path, SLICE_LIT("/novus"))) {
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/** verify a failed recovery attempt leaves the original available. */
static void check_no_recovery(
    Buffer* buffer,
    Arena* scratch,
    ByteSlice path,
    u32 mode,
    BufferSaveInjection* injection
) {
    TEST_ASSERT(buffer_recovery_path(buffer).len == 0);
    check_original(scratch, path);
    injection->fail_write = false;
    if (mode == 4) {
        TEST_ASSERT(
            buffer_save_with_hook(buffer, scratch, slice_empty(), false, injection) == STATUS_ERR_IO
        );
        check_original(scratch, path);
    } else {
        TEST_ASSERT(
            buffer_save_with_hook(buffer, scratch, slice_empty(), true, injection) == STATUS_OK
        );
    }
}

/** check that the failed write changed the destination before returning. */
static void check_partial_write(Arena* scratch, ByteSlice path) {
    Buffer* damaged = nullptr;
    TEST_ASSERT(buffer_open_file(test_allocator(), scratch, path, 4096, &damaged) == STATUS_OK);
    assert_buffer_eq(damaged, SLICE_LIT("edi"));
    buffer_destroy(damaged);
}

/** exercise one recovery location and check the retained original bytes. */
static void check_recovery_mode(Arena* scratch, ByteBuffer* root, ByteBuffer* state_dir, u32 mode) {
    ByteBuffer* path = nullptr;
    ByteBuffer* alias = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &alias) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(root), SLICE_LIT("file")) == STATUS_OK);
    TEST_ASSERT(join_path(alias, byte_buffer_slice(root), SLICE_LIT("alias")) == STATUS_OK);
    const char* file_name = nullptr;
    const char* alias_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &file_name) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(alias), &alias_name) == STATUS_OK);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, byte_buffer_slice(path), 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("original")) == STATUS_OK);
    fs_close(descriptor);
    TEST_ASSERT(link(file_name, alias_name) == 0);
    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, byte_buffer_slice(path), 4096, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edited") }, nullptr)
        == STATUS_OK
    );
    BufferSaveInjection injection = { .deny_sibling = mode == 1 || mode >= 3,
                                      .deny_state = mode == 3,
                                      .fail_sibling_copy = mode == 2,
                                      .fail_write = true };
    if (mode == 4 || mode == 5) {
        injection.state_sync_hook = fail_state_sync;
    }
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, slice_empty(), false, &injection) == STATUS_ERR_IO
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    ByteSlice recovery = buffer_recovery_path(buffer);
    if (mode < 3 || mode == 5) {
        ByteSlice prefix = byte_buffer_slice(state_dir);
        if (mode == 0) {
            prefix = byte_buffer_slice(root);
        }
        TEST_ASSERT(
            recovery.len > prefix.len && slice_eq(slice_take(recovery, prefix.len), prefix)
        );
        Buffer* copy = nullptr;
        TEST_ASSERT(
            buffer_open_file(test_allocator(), scratch, recovery, 4096, &copy) == STATUS_OK
        );
        assert_buffer_eq(copy, SLICE_LIT("original"));
        buffer_destroy(copy);
        check_partial_write(scratch, byte_buffer_slice(path));
        TEST_ASSERT(fs_unlink(scratch, recovery) == STATUS_OK);
    } else {
        check_no_recovery(buffer, scratch, byte_buffer_slice(path), mode, &injection);
    }
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(alias)) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(path)) == STATUS_OK);
    byte_buffer_destroy(alias);
    byte_buffer_destroy(path);
}

/** preserve recovery bytes after a partial write, or refuse without a safe copy. */
static void test_recovery_locations(void) {
    Arena* scratch = nullptr;
    ByteBuffer* root = nullptr;
    ByteBuffer* state = nullptr;
    ByteBuffer* state_dir = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &state) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &state_dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, root) == STATUS_OK);
    TEST_ASSERT(join_path(state, byte_buffer_slice(root), SLICE_LIT("state")) == STATUS_OK);
    TEST_ASSERT(fs_mkdir(scratch, byte_buffer_slice(state), 0700) == STATUS_OK);
    TEST_ASSERT(join_path(state_dir, byte_buffer_slice(state), SLICE_LIT("novus")) == STATUS_OK);
    const char* state_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(state), &state_name) == STATUS_OK);
    const char* old_env = getenv("XDG_STATE_HOME");
    const char* saved_env = nullptr;
    if (old_env != nullptr) {
        TEST_ASSERT(arena_push_cstr(scratch, slice_from_cstr(old_env), &saved_env) == STATUS_OK);
    }
    TEST_ASSERT(setenv("XDG_STATE_HOME", state_name, 1) == 0);
    for (u32 mode = 0; mode < 4; mode += 1U) {
        check_recovery_mode(scratch, root, state_dir, mode);
    }
    check_recovery_mode(scratch, root, state_dir, 5);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(state_dir)) == STATUS_OK);
    check_recovery_mode(scratch, root, state_dir, 4);
    if (saved_env != nullptr) {
        TEST_ASSERT(setenv("XDG_STATE_HOME", saved_env, 1) == 0);
    } else {
        TEST_ASSERT(unsetenv("XDG_STATE_HOME") == 0);
    }
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(state)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(root)) == STATUS_OK);
    byte_buffer_destroy(state_dir);
    byte_buffer_destroy(state);
    byte_buffer_destroy(root);
    arena_destroy(scratch);
}

/** refuse to publish through a symlink installed after a forced save check. */
static void test_save_late_symlink(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* other = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("target")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(directory), SLICE_LIT("other")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(path), 0600) == STATUS_OK);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, byte_buffer_slice(other), 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("keep")) == STATUS_OK);
    fs_close(descriptor);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("buffer") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = {
        .scratch = scratch,
        .path = byte_buffer_slice(path),
        .other_path = byte_buffer_slice(other),
        .make_symlink = true,
        .write_existing = true,
    };
    BufferSaveInjection injection = { .fallback_hook = inject_existing_link, .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, race.path, true, &injection) == STATUS_ERR_INVALID
    );
    bool is_link = false;
    TEST_ASSERT(fs_is_symlink(scratch, race.path, &is_link) == STATUS_OK && is_link);
    Buffer* preserved = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, race.other_path, 4096, &preserved) == STATUS_OK
    );
    assert_buffer_eq(preserved, SLICE_LIT("keep"));
    buffer_destroy(preserved);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, race.other_path) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(other);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** reject a late symlink when a hard link selects an in-place save. */
static void test_inplace_late_symlink(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* other = nullptr;
    ByteBuffer* alias = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &alias) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("target")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(directory), SLICE_LIT("other")) == STATUS_OK);
    TEST_ASSERT(join_path(alias, byte_buffer_slice(directory), SLICE_LIT("alias")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(path), 0600) == STATUS_OK);
    const char* target = nullptr;
    const char* alias_name = nullptr;
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(path), &target) == STATUS_OK);
    TEST_ASSERT(arena_push_cstr(scratch, byte_buffer_slice(alias), &alias_name) == STATUS_OK);
    TEST_ASSERT(link(target, alias_name) == 0);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(scratch, byte_buffer_slice(other), 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("keep")) == STATUS_OK);
    fs_close(descriptor);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edit") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(path),
                      .other_path = byte_buffer_slice(other),
                      .make_symlink = true,
                      .write_existing = true };
    BufferSaveInjection injection = { .hook = inject_save_race, .context = &race };
    TEST_ASSERT(buffer_save_with_hook(buffer, scratch, race.path, true, &injection) != STATUS_OK);
    Buffer* preserved = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, race.other_path, 4096, &preserved) == STATUS_OK
    );
    assert_buffer_eq(preserved, SLICE_LIT("keep"));
    buffer_destroy(preserved);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, race.other_path) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, byte_buffer_slice(alias)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(alias);
    byte_buffer_destroy(other);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    arena_destroy(scratch);
}

/** preserve a late symlink during forced publication fallback. */
static void test_fallback_symlink(void) {
    Arena* scratch = nullptr;
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    ByteBuffer* other = nullptr;
    Buffer* buffer = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &other) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, directory) == STATUS_OK);
    TEST_ASSERT(join_path(path, byte_buffer_slice(directory), SLICE_LIT("target")) == STATUS_OK);
    TEST_ASSERT(join_path(other, byte_buffer_slice(directory), SLICE_LIT("other")) == STATUS_OK);
    TEST_ASSERT(fs_create_file(scratch, byte_buffer_slice(other), 0600) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &buffer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(buffer, (BufferApplySpec){ .text = SLICE_LIT("edit") }, nullptr)
        == STATUS_OK
    );
    SaveRace race = { .scratch = scratch,
                      .path = byte_buffer_slice(path),
                      .other_path = byte_buffer_slice(other),
                      .make_symlink = true };
    BufferSaveInjection injection = { .fallback_hook = inject_fallback_link,
                                      .unsupported_publish = true,
                                      .context = &race };
    TEST_ASSERT(
        buffer_save_with_hook(buffer, scratch, race.path, true, &injection) == STATUS_ERR_INVALID
    );
    bool link = false;
    TEST_ASSERT(fs_is_symlink(scratch, race.path, &link) == STATUS_OK && link);
    buffer_destroy(buffer);
    TEST_ASSERT(fs_unlink(scratch, race.path) == STATUS_OK);
    TEST_ASSERT(fs_unlink(scratch, race.other_path) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(other);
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
    ByteBuffer* state = nullptr;
    ByteBuffer* state_dir = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &state) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &state_dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, state) == STATUS_OK);
    const char* saved_env = set_state_root(scratch, byte_buffer_slice(state));
    TEST_ASSERT(fs_chmod_path(scratch, dir_path, 0500U) == STATUS_OK);
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    TEST_ASSERT(fs_chmod_path(scratch, dir_path, 0700U) == STATUS_OK);
    if (saved_env != nullptr) {
        TEST_ASSERT(setenv("XDG_STATE_HOME", saved_env, 1) == 0);
    } else {
        TEST_ASSERT(unsetenv("XDG_STATE_HOME") == 0);
    }
    TEST_ASSERT(join_path(state_dir, byte_buffer_slice(state), SLICE_LIT("novus")) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(state_dir)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(scratch, byte_buffer_slice(state)) == STATUS_OK);
    byte_buffer_destroy(state_dir);
    byte_buffer_destroy(state);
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

typedef struct {
    Arena* scratch;
    ByteBuffer* directory;
    ByteBuffer* path;
    ByteBuffer* expected;
} EndingFixture;

static constexpr u64 MARK_BYTES = 3U;
static constexpr u8 MARK[MARK_BYTES] = { 0xEF, 0xBB, 0xBF };
static constexpr u64 MIX_BYTES = 48U;
static constexpr u32 MIX_ROUNDS = 400U;
static constexpr u32 MIX_MARKED_MIN = 30U;

/**
 * decide the line ending of raw bytes one byte at a time.
 *
 * @param text file bytes
 * @return true when CRLF endings win the majority or win a tie by coming first
 */
static bool reference_crlf(ByteSlice text) {
    i64 balance = 0;
    bool first_crlf = false;
    bool seen = false;
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] != '\n') {
            continue;
        }
        bool paired = index > 0U && text.ptr[index - 1U] == '\r';
        if (!seen) {
            first_crlf = paired;
            seen = true;
        }
        if (paired) {
            balance += 1;
        } else {
            balance -= 1;
        }
    }
    return balance > 0 || (balance == 0 && first_crlf);
}

/**
 * open a file holding the given bytes and compare flags and text with a per-byte reference.
 *
 * @param fixture reusable scratch storage and file path
 * @param raw bytes written to the file
 */
static void check_endings(EndingFixture* fixture, ByteSlice raw) {
    ByteSlice path = byte_buffer_slice(fixture->path);
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(fixture->scratch, path, 0644U, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, raw) == STATUS_OK);
    TEST_ASSERT(fs_truncate(descriptor, raw.len) == STATUS_OK);
    fs_close(descriptor);

    bool bom = slice_starts_with(raw, SLICE_LIT("\xEF\xBB\xBF"));
    bool crlf = reference_crlf(raw);
    byte_buffer_clear(fixture->expected);
    u64 index = 0U;
    if (bom) {
        index = MARK_BYTES;
    }
    for (; index < raw.len; index += 1U) {
        ByteSlice rest = slice_drop(raw, index);
        if (crlf && slice_starts_with(rest, SLICE_LIT("\r\n"))) {
            continue;
        }
        TEST_ASSERT(byte_buffer_append(fixture->expected, slice_take(rest, 1U)) == STATUS_OK);
    }

    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), fixture->scratch, path, 4096U, &buffer) == STATUS_OK
    );
    TEST_ASSERT(buffer_has_bom(buffer) == bom);
    TEST_ASSERT(buffer_is_crlf(buffer) == crlf);
    assert_buffer_eq(buffer, byte_buffer_slice(fixture->expected));
    buffer_destroy(buffer);
    arena_reset(fixture->scratch);
}

/**
 * place line endings and lone CRs at and around power-of-two offsets.
 *
 * @param fixture reusable scratch storage and file path
 */
static void check_ending_offsets(EndingFixture* fixture) {
    static const u64 EDGES[] = { 16U, 64U, 4096U, 65536U };
    ByteBuffer* raw = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &raw) == STATUS_OK);
    for (u64 edge = 0; edge < sizeof(EDGES) / sizeof(EDGES[0]); edge += 1U) {
        for (u64 pad = EDGES[edge] - 3U; pad <= EDGES[edge] + 1U; pad += 1U) {
            byte_buffer_clear(raw);
            TEST_ASSERT(byte_buffer_resize(raw, pad) == STATUS_OK);
            core_memset(byte_buffer_mutable_data(raw), 'a', pad);
            TEST_ASSERT(byte_buffer_append(raw, SLICE_LIT("\r\nb\r\r\nc\nd\r")) == STATUS_OK);
            check_endings(fixture, byte_buffer_slice(raw));
        }
    }
    byte_buffer_destroy(raw);
}

/**
 * compare pseudo-random mixes of text, CR, and LF, with and without a byte order mark.
 *
 * the seed is fixed, so the closing count of marked CRLF files with a body is deterministic.
 *
 * @param fixture reusable scratch storage and file path
 */
static void check_ending_mixes(EndingFixture* fixture) {
    static const u8 ALPHABET[] = { 'a', '\r', '\r', '\n' };
    u8 raw[MIX_BYTES] = { 0 };
    u64 seed = 7U;
    u32 marked_crlf = 0U;
    for (u32 round = 0; round < MIX_ROUNDS; round += 1U) {
        u64 prefix = 0U;
        if (round % 4U == 0U) {
            prefix = MARK_BYTES;
        }
        core_memcpy(raw, MARK, prefix);
        u64 length = prefix + round % 40U;
        for (u64 index = prefix; index < length; index += 1U) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            raw[index] = ALPHABET[(seed >> 33U) % sizeof(ALPHABET)];
        }
        ByteSlice mix = slice_from_parts(raw, length);
        bool marked = slice_starts_with(mix, slice_from_parts(MARK, MARK_BYTES));
        bool filled = marked && length > MARK_BYTES;
        if (filled && reference_crlf(mix)) {
            marked_crlf += 1U;
        }
        check_endings(fixture, mix);
    }
    TEST_ASSERT(marked_crlf >= MIX_MARKED_MIN);
}

/**
 * verify loaded line ending detection and folding against a per-byte reference.
 */
static void test_ending_detection(void) {
    static const char* const CASES[] = {
        "",
        "x",
        "\n",
        "\r",
        "\r\n",
        "a\r",
        "a\r\nb\n",
        "a\nb\r\n",
        "a\r\nb\r\nc\n",
        "a\nb\nc\r\n",
        "a\rb\r\nc\r",
        "\r\r\n\r\n",
        "\xEF\xBB",
        "\xEF\xBB\xBF",
        "\xEF\xBB\xBF\r\n",
        "\357\273\277a\r\nb\r\n",
        "\357\273\277a\nb\n",
        "a\r\n\xEF\xBB\xBF\r\n",
    };
    EndingFixture fixture = { 0 };
    TEST_ASSERT(arena_create(4096, &fixture.scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fixture.directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fixture.path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fixture.expected) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(fixture.scratch, fixture.directory) == STATUS_OK);
    ByteSlice directory = byte_buffer_slice(fixture.directory);
    TEST_ASSERT(join_path(fixture.path, directory, SLICE_LIT("endings")) == STATUS_OK);

    for (u64 index = 0; index < sizeof(CASES) / sizeof(CASES[0]); index += 1U) {
        check_endings(&fixture, slice_from_cstr(CASES[index]));
    }
    check_ending_offsets(&fixture);
    check_ending_mixes(&fixture);

    TEST_ASSERT(fs_unlink(fixture.scratch, byte_buffer_slice(fixture.path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(fixture.scratch, byte_buffer_slice(fixture.directory)) == STATUS_OK);
    byte_buffer_destroy(fixture.expected);
    byte_buffer_destroy(fixture.path);
    byte_buffer_destroy(fixture.directory);
    arena_destroy(fixture.scratch);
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
        { "compact_spacing", test_compact_spacing },
        { "truncated_source", test_truncated_source },
        { "save_fifo", test_save_fifo },
        { "save_publication_races", test_save_publication_races },
        { "save_sync_failure", test_save_sync_failure },
        { "save_real_sync_failure", test_real_sync_failure },
        { "save_fallback_symlink", test_save_fallback_symlink },
        { "save_postpub_write", test_save_postpub_write },
        { "rename_refresh", test_rename_refresh },
        { "save_inplace_race", test_save_inplace_race },
        { "save_inplace_append_race", test_save_inplace_append },
        { "inplace_retarget", test_inplace_retarget },
        { "atomic_retarget", test_atomic_retarget },
        { "new_retarget", test_new_retarget },
        { "recovery_locations", test_recovery_locations },
        { "inplace_late_symlink", test_inplace_late_symlink },
        { "fallback_symlink", test_fallback_symlink },
        { "save_late_symlink", test_save_late_symlink },
        { "atomic_mode", test_atomic_mode },
        { "smart_atomic_save_suite", test_atomic_save },
        { "line_ending_detection", test_ending_detection },
        { "text_source_slice", test_text_source_slice },
        { "text_source_buffer_parity", test_source_buffer_parity },
        { "text_source_contracts", test_text_source_contracts },
        { "buffer_edit_handle", test_buffer_edit_handle },
        { "buffer_observer_dispatch", test_observer_dispatch },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
