/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "fault_allocator.h"
#include "picker.h"
#include "picker_preview.h"
#include "render.h"
#include "script/script.h"
#include "script/script_port.h"
#include "script_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "test_harness.h"
#include "ui/theme.h"
#include "workspace_internal.h"

#include <string.h>
#include <time.h>

/**
 * return true when the workspace status message equals expected.
 *
 * @param workspace active workspace handle.
 * @param expected expected null-terminated message string.
 * @return true when the message bytes match expected exactly.
 */
static bool message_is(const Workspace* workspace, const char* expected) {
    ByteSlice actual =
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
    return slice_eq(actual, slice_from_cstr(expected));
}

/**
 * read the focused buffer text into out_text for test assertions.
 *
 * @param workspace active workspace handle.
 * @param out_text destination byte buffer.
 */
static void read_focused_text(const Workspace* workspace, ByteBuffer* out_text) {
    const Buffer* buffer = ws_focused_buffer_const(workspace)->buf;
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(byte_buffer_resize(out_text, total) == STATUS_OK);
    if (total > 0U) {
        TEST_ASSERT(
            buffer_read(buffer, 0U, total, byte_buffer_mutable_data(out_text)) == STATUS_OK
        );
    }
}

/**
 * send a single normal-mode character key such as undo ('u').
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for event dispatch.
 * @param codepoint unicode codepoint for the key event.
 */
static void send_key_char(Workspace* workspace, Arena* frame, u32 codepoint) {
    InputEvent ev = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = KEY_CODEPOINT,
            .mods = 0U,
            .codepoint = codepoint,
        },
    };
    TEST_ASSERT(editor_handle_event(workspace, &ev, 0U, frame) == STATUS_OK);
}

/**
 * send a non-printable control key such as enter or escape.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for event dispatch.
 * @param code special key code to dispatch.
 */
static void send_key_code(Workspace* workspace, Arena* frame, KeyCode code) {
    InputEvent ev = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = code,
            .mods = 0U,
            .codepoint = 0U,
        },
    };
    TEST_ASSERT(editor_handle_event(workspace, &ev, 0U, frame) == STATUS_OK);
}

/**
 * check whether a row range in grid contains needle as contiguous single-cell ASCII text.
 *
 * @param grid rendered terminal cell grid.
 * @param row row index to inspect.
 * @param from_col inclusive starting column.
 * @param to_col exclusive ending column.
 * @param needle null-terminated ASCII substring to find.
 * @return true when needle appears inside the requested span.
 */
static bool row_span_has(
    const CellGrid* grid,
    u16 row,
    u16 from_col,
    u16 to_col,
    const char* needle
) {
    u64 nlen = strlen(needle);
    if (nlen == 0U || to_col <= from_col) {
        return false;
    }
    if (static_cast(u64, to_col - from_col) < nlen) {
        return false;
    }
    for (u16 col = from_col; col + nlen <= to_col; col += 1U) {
        bool matched = true;
        for (u64 idx = 0U; idx < nlen; idx += 1U) {
            const Cell* cell = cell_grid_at(grid, row, static_cast(u16, col + idx));
            ByteSlice slice = cell_grid_cell_bytes(grid, cell);
            if (!slice_eq(slice, slice_from_parts(reinterpret_cast(const u8*, &needle[idx]), 1U))) {
                matched = false;
                break;
            }
        }
        if (matched) {
            return true;
        }
    }
    return false;
}

/**
 * create a temp directory and file path buffer inside it.
 *
 * @param frame scratch arena for temp dir lookup.
 * @param leaf file name appended under the temp dir.
 * @param out_dir output buffer receiving the temp directory path.
 * @param out_path output buffer receiving the full file path.
 */
static void make_temp_file(
    Arena* frame,
    const char* leaf,
    ByteBuffer** out_dir,
    ByteBuffer** out_path
) {
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, out_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, out_path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, *out_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(*out_path, byte_buffer_slice(*out_dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(*out_path, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(*out_path, slice_from_cstr(leaf)) == STATUS_OK);
}

/**
 * verify arithmetic and string evaluation through :eval.
 */
static void test_eval_expressions(void) {
    TEST_ASSERT(script_supported());
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message((2 + 3 * 4).to_s)"))
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "14"));

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message('nov' + 'us')")) == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "novus"));

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify legacy module-level buffer insert, delete, text read, and line count bindings.
 */
static void test_buffer_bindings(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer_insert(0, \"hello\\nworld\")"))
        == STATUS_OK
    );
    ByteBuffer* actual = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &actual) == STATUS_OK);
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("hello\nworld")));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.message(Novus.buffer_line_count.to_s)")
        )
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "2"));

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer_delete(5, 6)")) == STATUS_OK
    );
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("hello")));

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message(Novus.buffer_text.upcase)"))
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "HELLO"));

    byte_buffer_destroy(actual);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * create a temp file seeded with sample three-line text for buffer model tests.
 *
 * @param frame scratch arena for temp dir lookup.
 * @param out_dir output buffer receiving the temp directory path.
 * @param out_path output buffer receiving the full file path.
 */
static void seed_obj_file(Arena* frame, ByteBuffer** out_dir, ByteBuffer** out_path) {
    make_temp_file(frame, "obj.txt", out_dir, out_path);
    i32 fd = -1;
    TEST_ASSERT(fs_open_inplace(frame, byte_buffer_slice(*out_path), 0644U, &fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(fd, SLICE_LIT("alpha\nbeta\ngamma")) == STATUS_OK);
    fs_close(fd);
}

/**
 * assert Novus.scratch creates a named buffer and supports in-place edits.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for command dispatch.
 */
static void assert_buffer_scratch(Workspace* workspace, Arena* frame) {
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval s = Novus.scratch('notes', \"one\\ntwo\"); "
                "Novus.message(\"#{Novus.buffers.length}|#{s.name}|#{s.line(0)}|#{s.line(1)}\")"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "2|notes|one|two"));

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval s = Novus.buffer; s.insert(3, '!')"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message(Novus.buffer.line(0))"))
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "one!"));
}

/** check that Ruby exposes the normal save conflict message. */
static void check_save_conflict(Workspace* workspace, Arena* frame, ByteSlice path) {
    i32 descriptor = -1;
    TEST_ASSERT(fs_open_inplace(frame, path, 0600, &descriptor) == STATUS_OK);
    TEST_ASSERT(fs_truncate(descriptor, 0) == STATUS_OK);
    TEST_ASSERT(fs_write_all(descriptor, SLICE_LIT("external")) == STATUS_OK);
    fs_close(descriptor);
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval begin; Novus.buffer.save; rescue => e; Novus.message(e.message); end")
        )
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "file changed on disk: use :w! to overwrite"));
}

/** verify buffer listing, inspection, editing, and saving through Ruby. */
static void test_buffer_object_model(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* file_path = nullptr;
    seed_obj_file(frame, &temp_dir, &file_path);

    ByteBuffer* cmd = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &cmd) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, SLICE_LIT("eval b = Novus.open('")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(cmd, byte_buffer_slice(file_path)) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(
            cmd, SLICE_LIT(
                     "'); "
                     "lines = []; b.each_line { |l, i| lines << \"#{i}:#{l}\" }; "
                     "Novus.message(\"#{b.name}|#{b.line(1)}|#{b.slice(6, "
                     "4)}|#{lines.join(',')}|#{b.length}|#{b.dirty?}\")"
                 )
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(cmd)) == STATUS_OK);
    TEST_ASSERT(message_is(workspace, "obj.txt|beta|beta|0:alpha,1:beta,2:gamma|16|false"));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval b = Novus.buffer; b.replace(6, 10, 'BETA'); "
                "ok = b.dirty?; b.save(true); "
                "Novus.message(\"#{ok}|#{b.dirty?}|#{b.line(1)}\")"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "true|false|BETA"));

    check_save_conflict(workspace, frame, byte_buffer_slice(file_path));

    assert_buffer_scratch(workspace, frame);

    static_cast(void, fs_unlink(frame, byte_buffer_slice(file_path)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(temp_dir)));
    byte_buffer_destroy(cmd);
    byte_buffer_destroy(file_path);
    byte_buffer_destroy(temp_dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify Novus::Buffer#transaction applies multiple edits as a single undo step.
 */
static void test_buffer_transaction_undo(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer.insert(0, 'aaa bbb ccc')"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval Novus.buffer.transaction { |b| "
                "b.replace(0, 3, 'AAA'); "
                "b.delete(3, 1); "
                "b.replace(8, 11, 'CCC') }"
            )
        )
        == STATUS_OK
    );

    ByteBuffer* actual = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &actual) == STATUS_OK);
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("AAAbbb CCC")));

    send_key_char(workspace, frame, 'u');
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("aaa bbb ccc")));

    byte_buffer_destroy(actual);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify nested transactions join the outer one and a raising block drops its edits.
 */
static void test_buffer_tx_nesting(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer.insert(0, 'abc')")) == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval b = Novus.buffer; b.transaction { b.insert(0, 'x'); "
                "b.transaction { b.insert(1, 'y') }; b.insert(2, 'z') }"
            )
        )
        == STATUS_OK
    );

    ByteBuffer* actual = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &actual) == STATUS_OK);
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("xaybzc")));
    send_key_char(workspace, frame, 'u');
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("abc")));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval b = Novus.buffer; "
                "begin; b.transaction { b.insert(0, 'lost'); raise 'stop' }; "
                "rescue RuntimeError; b.insert(3, '!'); end"
            )
        )
        == STATUS_OK
    );
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("abc!")));

    byte_buffer_destroy(actual);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify Novus::View, Novus::Selection, and replace_selections undo as one step.
 */
static void test_view_selections(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer.insert(0, 'foo bar baz')"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval v = Novus.view; v.cursor = 4; "
                "Novus.message(\"#{v.cursor}|#{Novus.cursor_offset}|#{v.buffer.id == "
                "Novus.buffer.id}\")"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "4|4|true"));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval v = Novus.view; v.set_selections([[0, 3], [8, 11]]); "
                "sels = v.selections; "
                "Novus.message(\"#{sels.length}|#{sels[0].text}|#{sels[1].text}|#{sels[0].empty?}"
                "\")"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "2|foo|baz|false"));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.view.replace_selections { |txt, _s| txt.upcase }")
        )
        == STATUS_OK
    );
    ByteBuffer* actual = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &actual) == STATUS_OK);
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("FOO bar BAZ")));

    send_key_char(workspace, frame, 'u');
    read_focused_text(workspace, actual);
    TEST_ASSERT(slice_eq(byte_buffer_slice(actual), SLICE_LIT("foo bar baz")));

    byte_buffer_destroy(actual);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify Novus.command registration, invocation with args, and replacement.
 */
static void test_custom_command(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.command('hello') { |name| Novus.message('hi ' + name) }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("hello world")) == STATUS_OK);
    TEST_ASSERT(message_is(workspace, "hi world"));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.command('hello') { Novus.message('replaced') }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("hello")) == STATUS_OK);
    TEST_ASSERT(message_is(workspace, "replaced"));

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify Novus::Event fields and string concatenation compatibility on :buf_saved.
 */
static void test_event_buf_saved(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* file_path = nullptr;
    make_temp_file(frame, "saved.txt", &temp_dir, &file_path);

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.on(:buf_saved) { |ev| Novus.message('saved:' + ev) }")
        )
        == STATUS_OK
    );
    BufferId buffer_id = ws_focused_view_const(workspace)->buffer;
    TEST_ASSERT(
        ws_save_buffer(workspace, buffer_id, frame, byte_buffer_slice(file_path), true) == STATUS_OK
    );
    ByteSlice msg = slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
    TEST_ASSERT(slice_starts_with(msg, SLICE_LIT("saved:")));
    TEST_ASSERT(workspace->msg_log->message_len > 6U);

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval Novus.on(:buf_saved) { |ev| "
                "Novus.message(\"#{ev.kind}|#{ev.buffer_id > 0}|#{ev.view_id >= 0}|"
                "#{ev.buffer.id == ev.buffer_id}|#{ev.path == ev.to_s}\") }"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        ws_save_buffer(workspace, buffer_id, frame, byte_buffer_slice(file_path), true) == STATUS_OK
    );
    TEST_ASSERT(message_is(workspace, "buf_saved|true|true|true|true"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(file_path)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(temp_dir)));
    byte_buffer_destroy(file_path);
    byte_buffer_destroy(temp_dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/** allow a save callback to close the saved buffer. */
static void test_save_callback_close(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    ByteBuffer* dir = nullptr;
    ByteBuffer* path = nullptr;
    seed_obj_file(frame, &dir, &path);
    ByteBuffer* command = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &command) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(command)) == STATUS_OK);
    byte_buffer_destroy(command);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { Novus.exec('bd') }"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { |ev| Novus.message(ev.path) }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer.save")) == STATUS_OK);
    TEST_ASSERT(slice_eq(
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len),
        byte_buffer_slice(path)
    ));
    TEST_ASSERT(fs_unlink(frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(frame, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/** allow a save callback to close the buffer during an ex write. */
static void test_write_callback_close(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    ByteBuffer* dir = nullptr;
    ByteBuffer* path = nullptr;
    seed_obj_file(frame, &dir, &path);
    ByteBuffer* command = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &command) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(command)) == STATUS_OK);
    byte_buffer_destroy(command);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { Novus.exec('bd') }"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { |ev| Novus.message(ev.path) }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("w")) == STATUS_OK);
    TEST_ASSERT(slice_eq(
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len),
        byte_buffer_slice(path)
    ));
    TEST_ASSERT(fs_unlink(frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(frame, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/** keep the sibling split open when a save callback closes the original view. */
static void test_wq_callback_close(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* path = nullptr;
    seed_obj_file(frame, &temp_dir, &path);
    ByteBuffer* command = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &command) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(command)) == STATUS_OK);
    byte_buffer_destroy(command);
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("sp")) == STATUS_OK);
    TEST_ASSERT(ws_view_count(workspace) == 2U);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { Novus.exec('q') }"))
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("wq")) == STATUS_OK);
    TEST_ASSERT(ws_view_count(workspace) == 1U);
    TEST_ASSERT(!ws_quit_requested(workspace));
    TEST_ASSERT(fs_unlink(frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(frame, byte_buffer_slice(temp_dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(temp_dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/** keep the sibling split open when :wq has no save callback. */
static void test_wq_no_callback(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* path = nullptr;
    seed_obj_file(frame, &temp_dir, &path);
    ByteBuffer* command = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &command) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(command)) == STATUS_OK);
    byte_buffer_destroy(command);
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("sp")) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("wq")) == STATUS_OK);
    TEST_ASSERT(ws_view_count(workspace) == 1U);
    TEST_ASSERT(!ws_quit_requested(workspace));
    TEST_ASSERT(fs_unlink(frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(frame, byte_buffer_slice(temp_dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(temp_dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/** allow a save callback to close the buffer during a write all. */
static void test_writeall_close(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    ByteBuffer* dir = nullptr;
    ByteBuffer* path = nullptr;
    seed_obj_file(frame, &dir, &path);
    ByteBuffer* command = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &command) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(command)) == STATUS_OK);
    byte_buffer_destroy(command);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { Novus.exec('bd') }"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { |ev| Novus.message(ev.path) }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer.insert(0, 'x')")) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("wa")) == STATUS_OK);
    TEST_ASSERT(message_is(workspace, "all saved"));
    TEST_ASSERT(fs_unlink(frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(frame, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/** allow a save callback to close the focused split during Ctrl-S. */
static void test_ctrl_s_close(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    ByteBuffer* dir = nullptr;
    ByteBuffer* path = nullptr;
    seed_obj_file(frame, &dir, &path);
    ByteBuffer* command = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &command) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, SLICE_LIT("e ")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(command, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(command)) == STATUS_OK);
    byte_buffer_destroy(command);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.on(:buf_saved) { Novus.exec('q') }"))
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("sp")) == STATUS_OK);
    TEST_ASSERT(ws_view_count(workspace) == 2U);
    InputEvent event = { .kind = INPUT_EVENT_KEY };
    event.as.key = (InputKeyEvent){ .code = KEY_CODEPOINT, .mods = KEY_MOD_CTRL, .codepoint = 's' };
    TEST_ASSERT(editor_handle_event(workspace, &event, 0U, frame) == STATUS_OK);
    TEST_ASSERT(ws_view_count(workspace) == 1U);
    TEST_ASSERT(fs_unlink(frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(frame, byte_buffer_slice(dir)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify Ruby exceptions are reported cleanly without poisoning subsequent evals.
 */
static void test_exception_recovery(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval raise 'boom'")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(workspace->msg_log->message_is_error);
    TEST_ASSERT(message_is(workspace, "boom"));

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message('recovered')")) == STATUS_OK
    );
    TEST_ASSERT(!workspace->msg_log->message_is_error);
    TEST_ASSERT(message_is(workspace, "recovered"));

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify command callbacks raising an error report the real exception message.
 */
static void test_cmd_exception_msg(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.command('boomcmd') { raise 'custom boom' }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("boomcmd")) == STATUS_ERR_INVALID);
    TEST_ASSERT(workspace->msg_log->message_is_error);
    TEST_ASSERT(message_is(workspace, "custom boom"));

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify script_vm_load_file rejects files exceeding the 4 MiB limit with STATUS_ERR_OVERFLOW.
 */
static void test_load_size_cap(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("eval 1")) == STATUS_OK);

    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* big_path = nullptr;
    make_temp_file(frame, "oversized.rb", &temp_dir, &big_path);
    constexpr u64 BIG_SIZE = (4ULL * 1024ULL * 1024ULL) + 16ULL;
    i32 fd = -1;
    TEST_ASSERT(fs_open_inplace(frame, byte_buffer_slice(big_path), 0644U, &fd) == STATUS_OK);
    TEST_ASSERT(fs_truncate(fd, BIG_SIZE) == STATUS_OK);
    fs_close(fd);

    TEST_ASSERT(
        script_vm_load_file(workspace->script->vm, frame, byte_buffer_slice(big_path))
        == STATUS_ERR_OVERFLOW
    );

    static_cast(void, fs_unlink(frame, byte_buffer_slice(big_path)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(temp_dir)));
    byte_buffer_destroy(big_path);
    byte_buffer_destroy(temp_dir);
    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify pick, apply_edits, and set_selections reject arrays exceeding 65536 items.
 */
static void test_collection_caps(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.pick(Array.new(65537, 'x')) { |_v| }"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(workspace->msg_log->message_is_error);

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.buffer.apply_edits(Array.new(65537) { [0, 0, ''] })")
        )
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(workspace->msg_log->message_is_error);

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.view.set_selections(Array.new(65537) { [0, 0] })")
        )
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(workspace->msg_log->message_is_error);

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * no-op buffer info callback for the leak-check unit test.
 */
static ExecStatus stub_info(void* context, u32 buffer_id, ScriptBufferInfo* out_info) {
    static_cast(void, context);
    u32 id = buffer_id;
    if (id == 0U) {
        id = 1U;
    }
    *out_info = (ScriptBufferInfo){
        .id = id,
        .bytes = 0U,
        .lines = 1U,
        .dirty = false,
    };
    return STATUS_OK;
}

/**
 * no-op buffer list callback for the leak-check unit test.
 */
static ExecStatus stub_list(void* context, ByteBuffer* out_ids) {
    static_cast(void, context);
    u32 id = 1U;
    byte_buffer_clear(out_ids);
    return byte_buffer_append(out_ids, slice_from_parts(reinterpret_cast(const u8*, &id), 4U));
}

/**
 * no-op buffer text callback for the leak-check unit test.
 */
static ExecStatus stub_text(
    void* context,
    u32 buffer_id,
    Allocator allocator,
    ByteBuffer* out_text
) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, allocator);
    byte_buffer_clear(out_text);
    return STATUS_OK;
}

/**
 * no-op buffer path callback for the leak-check unit test.
 */
static ExecStatus stub_path(void* context, u32 buffer_id, ByteBuffer* out_path) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    byte_buffer_clear(out_path);
    return STATUS_OK;
}

/**
 * no-op buffer line callback for the leak-check unit test.
 */
static ExecStatus stub_line(void* context, u32 buffer_id, u64 line_idx, ByteBuffer* out_text) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, line_idx);
    byte_buffer_clear(out_text);
    return STATUS_OK;
}

/**
 * no-op buffer slice callback for the leak-check unit test.
 */
static ExecStatus stub_slice(void* context, u32 buffer_id, ByteRange range, ByteBuffer* out_text) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, range);
    byte_buffer_clear(out_text);
    return STATUS_OK;
}

/**
 * no-op apply edits callback for the leak-check unit test.
 */
static ExecStatus stub_apply(void* context, u32 buffer_id, const ScriptTextEdit* edits, u32 count) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, edits);
    static_cast(void, count);
    return STATUS_OK;
}

/**
 * no-op save callback for the leak-check unit test.
 */
static ExecStatus stub_save(void* context, u32 buffer_id, bool force, ByteSlice* out_error) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, force);
    *out_error = slice_empty();
    return STATUS_OK;
}

/**
 * no-op open file callback for the leak-check unit test.
 */
static ExecStatus stub_open(void* context, ByteSlice path, u32* out_buf_id) {
    static_cast(void, context);
    static_cast(void, path);
    *out_buf_id = 1U;
    return STATUS_OK;
}

/**
 * no-op focused view callback for the leak-check unit test.
 */
static u32 stub_view_id(void* context) {
    static_cast(void, context);
    return 1U;
}

/**
 * no-op view buffer callback for the leak-check unit test.
 */
static u32 stub_view_buf(void* context, u32 view_id) {
    static_cast(void, context);
    static_cast(void, view_id);
    return 1U;
}

/**
 * no-op view selections callback for the leak-check unit test.
 */
static ExecStatus stub_sels(void* context, u32 view_id, ByteBuffer* out_sels) {
    static_cast(void, context);
    static_cast(void, view_id);
    ScriptSelection sel = { .anchor = 0U, .head = 0U };
    byte_buffer_clear(out_sels);
    return byte_buffer_append(
        out_sels, slice_from_parts(reinterpret_cast(const u8*, &sel), sizeof(sel))
    );
}

/**
 * no-op set selections callback for the leak-check unit test.
 */
static ExecStatus stub_set_sels(
    void* context,
    u32 view_id,
    const ScriptSelection* sels,
    u32 count
) {
    static_cast(void, context);
    static_cast(void, view_id);
    static_cast(void, sels);
    static_cast(void, count);
    return STATUS_OK;
}

/**
 * no-op cursor offset callback for the leak-check unit test.
 */
static u64 stub_cursor(void* context, u32 view_id) {
    static_cast(void, context);
    static_cast(void, view_id);
    return 0U;
}

/**
 * no-op set cursor callback for the leak-check unit test.
 */
static ExecStatus stub_set_cursor(void* context, u32 view_id, u64 offset) {
    static_cast(void, context);
    static_cast(void, view_id);
    static_cast(void, offset);
    return STATUS_OK;
}

/**
 * no-op ex command callback for the leak-check unit test.
 */
static ExecStatus stub_exec(void* context, ByteSlice command) {
    static_cast(void, context);
    static_cast(void, command);
    return STATUS_OK;
}

/**
 * no-op command registration callback for the leak-check unit test.
 */
static ExecStatus stub_reg_cmd(void* context, ByteSlice name, u32 callback_id) {
    static_cast(void, context);
    static_cast(void, name);
    static_cast(void, callback_id);
    return STATUS_OK;
}

/**
 * record the event callback id for leak-check event invocation.
 */
static ExecStatus stub_sub_evt(void* context, ByteSlice event_name, u32 callback_id) {
    static_cast(void, event_name);
    u32* out_id = reinterpret_cast(u32*, context);
    *out_id = callback_id;
    return STATUS_OK;
}

/**
 * no-op message callback for the leak-check unit test.
 */
static void stub_msg(void* context, ByteSlice text) {
    static_cast(void, context);
    static_cast(void, text);
}

/**
 * no-op scratch callback for the leak-check unit test.
 */
static ExecStatus stub_scratch(void* context, ByteSlice title, ByteSlice text, u32* out_buf_id) {
    static_cast(void, context);
    static_cast(void, title);
    static_cast(void, text);
    if (out_buf_id != nullptr) {
        *out_buf_id = 1U;
    }
    return STATUS_OK;
}

/**
 * no-op keymap bind callback for the leak-check unit test.
 */
static ExecStatus stub_map_key(void* context, const ScriptKeySpec* spec, u32* out_map_id) {
    static_cast(void, context);
    static_cast(void, spec);
    if (out_map_id != nullptr) {
        *out_map_id = 1U;
    }
    return STATUS_OK;
}

/**
 * no-op keymap unbind callback for the leak-check unit test.
 */
static void stub_unmap_key(void* context, u32 map_id) {
    static_cast(void, context);
    static_cast(void, map_id);
}

/**
 * stub plugin begin callback used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param meta unused plugin metadata.
 * @param out_id non-null output receiving dummy plugin id.
 * @return success status STATUS_OK.
 */
static ExecStatus stub_plug_begin(void* context, const ScriptPluginMeta* meta, u32* out_id) {
    static_cast(void, context);
    static_cast(void, meta);
    *out_id = 1U;
    return STATUS_OK;
}

/**
 * stub plugin end callback used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param plugin_id unused plugin id.
 * @param ok unused completion flag.
 * @param error unused error slice.
 */
static void stub_plug_end(void* context, u32 plugin_id, bool ok, ByteSlice error) {
    static_cast(void, context);
    static_cast(void, plugin_id);
    static_cast(void, ok);
    static_cast(void, error);
}

/**
 * stub relative require callback used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param rel_path unused relative path.
 * @return success status STATUS_OK.
 */
static ExecStatus stub_plug_req(void* context, ByteSlice rel_path) {
    static_cast(void, context);
    static_cast(void, rel_path);
    return STATUS_OK;
}

/**
 * stub unload registration callback used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param plugin_id unused plugin id.
 * @param callback_id unused callback id.
 * @return success status STATUS_OK.
 */
static ExecStatus stub_plug_unload(void* context, u32 plugin_id, u32 callback_id) {
    static_cast(void, context);
    static_cast(void, plugin_id);
    static_cast(void, callback_id);
    return STATUS_OK;
}

/**
 * stub plugin option setter used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param plugin_id unused plugin id.
 * @param key unused option key.
 * @param value unused option value.
 * @return success status STATUS_OK.
 */
static ExecStatus stub_plug_set(void* context, u32 plugin_id, ByteSlice key, ByteSlice value) {
    static_cast(void, context);
    static_cast(void, plugin_id);
    static_cast(void, key);
    static_cast(void, value);
    return STATUS_OK;
}

/**
 * stub plugin option getter used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param plugin_id unused plugin id.
 * @param key unused option key.
 * @param out_value unused output buffer.
 * @return status code STATUS_ERR_NOT_FOUND.
 */
static ExecStatus stub_plug_get(
    void* context,
    u32 plugin_id,
    ByteSlice key,
    ByteBuffer* out_value
) {
    static_cast(void, context);
    static_cast(void, plugin_id);
    static_cast(void, key);
    static_cast(void, out_value);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * stub named plugin option setter used in fault-allocator VM unit tests.
 *
 * @param context unused caller context.
 * @param opt unused plugin option descriptor.
 * @return success status STATUS_OK.
 */
static ExecStatus stub_plug_named(void* context, const ScriptPluginOpt* opt) {
    static_cast(void, context);
    static_cast(void, opt);
    return STATUS_OK;
}

/**
 * no-op picker callback for the leak-check unit test.
 */
static ExecStatus stub_open_picker(
    void* context,
    const ScriptPickItem* items,
    u32 count,
    u32 callback_id
) {
    static_cast(void, context);
    static_cast(void, items);
    static_cast(void, count);
    static_cast(void, callback_id);
    return STATUS_OK;
}

/**
 * verify Novus.map dispatches Ruby blocks and Novus.unmap restores prior key behavior.
 */
static void test_keymap_map_unmap(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(
            fault_allocator_iface(&fault), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace
        )
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval $mid = Novus.map(:space, 'z') { Novus.message('mapped!') }")
        )
        == STATUS_OK
    );
    send_key_char(workspace, frame, ' ');
    send_key_char(workspace, frame, 'z');
    TEST_ASSERT(message_is(workspace, "mapped!"));

    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.unmap($mid)")) == STATUS_OK);
    KeyChord z_chord = { .code = KEY_CODEPOINT, .mods = 0U, .codepoint = 'z' };
    TEST_ASSERT(keymap_lookup(&workspace->keymap, KEYMAP_SPACE, z_chord) == ACT_NONE);

    KeyChord f_chord = { .code = KEY_CODEPOINT, .mods = 0U, .codepoint = 'f' };
    Action prior = keymap_lookup(&workspace->keymap, KEYMAP_SPACE, f_chord);
    TEST_ASSERT(prior == ACT_PICKER_FILES);
    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval $mid2 = Novus.map(:space, 'f', 'eval Novus.message(\"over\")')")
        )
        == STATUS_OK
    );
    send_key_char(workspace, frame, ' ');
    send_key_char(workspace, frame, 'f');
    TEST_ASSERT(message_is(workspace, "over"));
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.unmap($mid2)")) == STATUS_OK);
    TEST_ASSERT(keymap_lookup(&workspace->keymap, KEYMAP_SPACE, f_chord) == prior);

    ws_destroy(workspace);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify Novus.pick filters, selects, closes before callback, and supports nested pickers.
 */
static void test_pick_filter_select(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.pick(['a'])")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(workspace->msg_log->message_is_error);

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.pick(['alpha', 'beta']) { |v| Novus.message('picked:' + v) }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(workspace->modal.mode == MODE_PICKER);
    TEST_ASSERT(workspace->picker.kind == PICKER_SCRIPT);
    send_key_char(workspace, frame, 'b');
    send_key_char(workspace, frame, 'e');
    send_key_code(workspace, frame, KEY_ENTER);
    TEST_ASSERT(workspace->modal.mode == MODE_NORMAL);
    TEST_ASSERT(message_is(workspace, "picked:beta"));

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT(
                "eval Novus.pick([{ label: 'item', value: 'v1' }]) { |v| "
                "Novus.pick([{ 'label' => 'nested', 'value' => v + ':2' }]) { |w| "
                "Novus.message(w) } }"
            )
        )
        == STATUS_OK
    );
    send_key_code(workspace, frame, KEY_ENTER);
    TEST_ASSERT(workspace->modal.mode == MODE_PICKER);
    TEST_ASSERT(workspace->picker.kind == PICKER_SCRIPT);
    send_key_code(workspace, frame, KEY_ENTER);
    TEST_ASSERT(workspace->modal.mode == MODE_NORMAL);
    TEST_ASSERT(message_is(workspace, "v1:2"));

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * verify cancelling Novus.pick with Escape leaks zero allocations or GC roots.
 */
static void test_pick_cancel_clean(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(
            fault_allocator_iface(&fault), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace
        )
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame, SLICE_LIT("eval Novus.pick(['one', 'two']) { |v| Novus.message(v) }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(workspace->modal.mode == MODE_PICKER);
    send_key_code(workspace, frame, KEY_ESC);
    TEST_ASSERT(workspace->modal.mode == MODE_NORMAL);
    TEST_ASSERT(workspace->picker.script_cb == 0U);

    ws_destroy(workspace);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * assert that the rendered grid contains the preview header, target line, and highlight.
 *
 * @param workspace active workspace handle with theme colors.
 * @param grid rendered terminal cell grid.
 */
static void assert_preview_rendered(const Workspace* workspace, const CellGrid* grid) {
    bool saw_header = false;
    bool saw_code = false;
    bool saw_highlight = false;
    CellColor cur_bg = theme_role_color(workspace->theme, THEME_ROLE_CURSORLINE_BG);
    if (color_is_default(cur_bg)) {
        cur_bg = theme_role_color(workspace->theme, THEME_ROLE_PICKER_SEL_BG);
    }
    for (u16 row = 5U; row < 20U; row += 1U) {
        if (row_span_has(grid, row, 50U, 90U, "pick_prev.c:2")) {
            saw_header = true;
        }
        if (row_span_has(grid, row, 50U, 90U, "int target = 42;")) {
            saw_code = true;
            const Cell* cell = cell_grid_at(grid, row, 55U);
            if (color_eq(cell->bg, cur_bg)) {
                saw_highlight = true;
            }
        }
    }
    TEST_ASSERT(saw_header);
    TEST_ASSERT(saw_code);
    TEST_ASSERT(saw_highlight);
}

/**
 * verify Novus.pick items with path and line render a highlighted preview pane on wide grids.
 */
static void test_pick_preview_pane(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(alloc, frame, (WsOpenSpec){ .rows = 24U, .cols = 100U }, &workspace) == STATUS_OK
    );

    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* file_path = nullptr;
    make_temp_file(frame, "pick_prev.c", &temp_dir, &file_path);
    i32 fd = -1;
    TEST_ASSERT(fs_open_inplace(frame, byte_buffer_slice(file_path), 0644U, &fd) == STATUS_OK);
    TEST_ASSERT(
        fs_write_all(fd, SLICE_LIT("int first = 1;\nint target = 42;\nreturn target;\n"))
        == STATUS_OK
    );
    fs_close(fd);

    ByteBuffer* cmd = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &cmd) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(cmd, SLICE_LIT("eval Novus.pick([{ label: 'hit', value: 'v1', path: '"))
        == STATUS_OK
    );
    TEST_ASSERT(byte_buffer_append(cmd, byte_buffer_slice(file_path)) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(cmd, SLICE_LIT("', line: 2 }]) { |v| Novus.message(v) }")) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, byte_buffer_slice(cmd)) == STATUS_OK);
    TEST_ASSERT(picker_preview_has_target(workspace));

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(alloc, 24U, 100U, &grid) == STATUS_OK);
    RenderCursor cursor = { 0 };
    TEST_ASSERT(render_workspace(workspace, grid, frame, &cursor) == STATUS_OK);
    assert_preview_rendered(workspace, grid);

    send_key_code(workspace, frame, KEY_ESC);
    cell_grid_destroy(grid);
    byte_buffer_destroy(cmd);
    static_cast(void, fs_unlink(frame, byte_buffer_slice(file_path)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(temp_dir)));
    byte_buffer_destroy(file_path);
    byte_buffer_destroy(temp_dir);
    ws_destroy(workspace);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * stub buffer language lookup reporting an unclassified buffer.
 *
 * @param context unused stub context.
 * @param buffer_id unused buffer id.
 * @param out_name unused destination.
 * @return success status.
 */
static ExecStatus stub_language(void* context, u32 buffer_id, ByteBuffer* out_name) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, out_name);
    return STATUS_OK;
}

/**
 * stub snippet registration accepting nothing.
 *
 * @param context unused stub context.
 * @param spec unused definition.
 * @param out_id unused destination.
 * @return invalid input, so the runtime keeps no callback.
 */
static ExecStatus stub_snippet_add(void* context, const ScriptSnippetSpec* spec, u32* out_id) {
    static_cast(void, context);
    static_cast(void, spec);
    static_cast(void, out_id);
    return STATUS_ERR_INVALID;
}

/**
 * register each stub snippet in order for VM interface tests.
 */
static ExecStatus stub_snippet_many(
    void* context,
    const ScriptSnippetSpec* specs,
    u32 count,
    u32* out_ids,
    u32* out_old_callbacks
) {
    for (u32 index = 0U; index < count; index += 1U) {
        TRY(stub_snippet_add(context, &specs[index], &out_ids[index]));
        out_old_callbacks[index] = 0U;
    }
    return STATUS_OK;
}

/**
 * stub snippet removal.
 *
 * @param context unused stub context.
 * @param snippet_id unused definition id.
 */
static void stub_snippet_remove(void* context, u32 snippet_id) {
    static_cast(void, context);
    static_cast(void, snippet_id);
}

/**
 * stub system query that takes a text argument and produces nothing.
 *
 * @param context unused stub context.
 * @param argument unused query text.
 * @param out_text unused destination.
 * @return success status.
 */
static ExecStatus stub_text_query(void* context, ByteSlice argument, ByteBuffer* out_text) {
    static_cast(void, context);
    static_cast(void, argument);
    static_cast(void, out_text);
    return STATUS_OK;
}

/**
 * stub configuration directory lookup finding none.
 *
 * @param context unused stub context.
 * @param out_path unused destination.
 * @return not found.
 */
static ExecStatus stub_config_dir(void* context, ByteBuffer* out_path) {
    static_cast(void, context);
    static_cast(void, out_path);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * build a stubbed ScriptPort wired to evt_cb_id for fault-allocator leak testing.
 *
 * @param evt_cb_id destination storing the subscribed event callback id.
 * @return initialized stub ScriptPort value.
 */
static ScriptPort make_stub_port(u32* evt_cb_id) {
    return (ScriptPort){
        .context = evt_cb_id,
        .buffer = {
            .info = stub_info,
            .list_ids = stub_list,
            .text = stub_text,
            .path = stub_path,
            .line_text = stub_line,
            .slice = stub_slice,
            .apply_edits = stub_apply,
            .save = stub_save,
            .open_file = stub_open,
            .language = stub_language,
        },
        .view = {
            .focused_view_id = stub_view_id,
            .view_buffer_id = stub_view_buf,
            .selections = stub_sels,
            .set_selections = stub_set_sels,
            .cursor_offset = stub_cursor,
            .set_cursor = stub_set_cursor,
        },
        .host = {
            .run_ex = stub_exec,
            .register_command = stub_reg_cmd,
            .subscribe_event = stub_sub_evt,
            .map_key = stub_map_key,
            .unmap_key = stub_unmap_key,
            .local_time = stub_text_query,
            .read_file = stub_text_query,
            .list_dir = stub_text_query,
            .path_language = stub_text_query,
            .config_dir = stub_config_dir,
        },
        .ui = {
            .post_message = stub_msg,
            .post_error = stub_msg,
            .open_scratch = stub_scratch,
            .open_picker = stub_open_picker,
        },
        .plugin = {
            .begin = stub_plug_begin,
            .end = stub_plug_end,
            .require_rel = stub_plug_req,
            .add_unload = stub_plug_unload,
            .set_option = stub_plug_set,
            .get_option = stub_plug_get,
            .set_named_opt = stub_plug_named,
        },
        .snippet = {
            .add = stub_snippet_add,
            .add_many = stub_snippet_many,
            .remove = stub_snippet_remove,
        },
    };
}

/**
 * verify FaultAllocator observes zero live allocations after create, eval, and destroy.
 */
static void test_fault_allocator_clean(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    u32 evt_cb_id = 0U;
    ScriptPort port = make_stub_port(&evt_cb_id);
    ScriptVm* vm = nullptr;
    TEST_ASSERT(script_vm_create(fault_allocator_iface(&fault), port, &vm) == STATUS_OK);
    TEST_ASSERT(
        script_vm_eval(vm, SLICE_LIT("x = [1, 2, 3].map { |n| n * 2 }; Novus.message(x.to_s)"))
        == STATUS_OK
    );
    TEST_ASSERT(
        script_vm_eval(
            vm, SLICE_LIT(
                    "b = Novus.buffer; b.transaction { |x| x.insert(0, 'a'); x.delete(0, 1) }; "
                    "Novus.buffers; v = Novus.view; v.set_selections([[0, 0]]); "
                    "v.replace_selections { |t, _s| t }"
                )
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        script_vm_eval(vm, SLICE_LIT("Novus.on(:buf_saved) { |ev| 'saved:' + ev }")) == STATUS_OK
    );
    ScriptEvent event = {
        .kind = SLICE_LIT("buf_saved"),
        .buffer_id = 1U,
        .view_id = 1U,
        .path = SLICE_LIT("/tmp/a.rb"),
    };
    TEST_ASSERT(script_vm_invoke_event(vm, evt_cb_id, &event) == STATUS_OK);
    TEST_ASSERT(script_vm_eval(vm, SLICE_LIT("Novus.command('leak_test') { |a| a }")) == STATUS_OK);
    TEST_ASSERT(script_vm_eval(vm, SLICE_LIT("raise 'checked'")) == STATUS_ERR_INVALID);
    script_vm_destroy(vm);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * stand in for a save that blocks for 100 ms without using the processor.
 *
 * @param context unused.
 * @param buffer_id unused.
 * @param force unused.
 * @param out_error receives an empty message.
 * @return always success.
 */
static ExecStatus slow_save(void* context, u32 buffer_id, bool force, ByteSlice* out_error) {
    *out_error = slice_empty();
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, force);
    const struct timespec pause = { .tv_nsec = 100000000L };
    TEST_ASSERT(nanosleep(&pause, nullptr) == 0);
    return STATUS_OK;
}

/**
 * verify a blocking call does not use up the limit, and that the code after it
 * is still limited.
 */
static void test_wait_is_free(void) {
    u32 evt_cb_id = 0;
    ScriptPort port = make_stub_port(&evt_cb_id);
    port.buffer.save = slow_save;
    ScriptVm* vm = nullptr;
    TEST_ASSERT(script_vm_create(test_allocator(), port, &vm) == STATUS_OK);
    script_vm_set_limits(vm, (ScriptLimits){ .command_ms = 50U });
    ByteSlice waits = SLICE_LIT("Novus.buffer.save; i = 0; i += 1 while i < 2000");
    TEST_ASSERT(script_vm_eval(vm, waits) == STATUS_OK);
    ByteSlice spins = SLICE_LIT("Novus.buffer.save; while true; end");
    TEST_ASSERT(script_vm_eval(vm, spins) == STATUS_ERR_INVALID);
    script_vm_destroy(vm);
}

/**
 * verify a late vm initialization failure releases its allocations.
 */
static void test_vm_init_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    u32 evt_cb_id = 0U;
    ScriptPort port = make_stub_port(&evt_cb_id);
    ScriptVm* vm = nullptr;
    TEST_ASSERT(script_vm_create(fault_allocator_iface(&fault), port, &vm) == STATUS_OK);
    const u64 alloc_count = fault.total_allocs;
    script_vm_destroy(vm);
    TEST_ASSERT(fault_allocator_is_clean(&fault));

    fault_allocator_reset_stats(&fault);
    fault_allocator_arm(&fault, alloc_count - 1U);
    vm = nullptr;
    TEST_ASSERT(script_vm_create(fault_allocator_iface(&fault), port, &vm) == STATUS_ERR_OOM);
    TEST_ASSERT(vm == nullptr);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * run all mruby scripting unit tests.
 *
 * @return zero on success.
 */
int main(void) {
    const TestCase cases[] = {
        { "eval_expressions", test_eval_expressions },
        { "buffer_bindings", test_buffer_bindings },
        { "buffer_object_model", test_buffer_object_model },
        { "buffer_transaction_undo", test_buffer_transaction_undo },
        { "buffer_tx_nesting", test_buffer_tx_nesting },
        { "view_selections", test_view_selections },
        { "custom_command", test_custom_command },
        { "event_buf_saved", test_event_buf_saved },
        { "save_callback_close", test_save_callback_close },
        { "write_all_callback_close", test_writeall_close },
        { "ctrl_s_callback_close", test_ctrl_s_close },
        { "write_callback_close", test_write_callback_close },
        { "wq_callback_close", test_wq_callback_close },
        { "wq_no_callback", test_wq_no_callback },
        { "keymap_map_unmap", test_keymap_map_unmap },
        { "pick_filter_and_select", test_pick_filter_select },
        { "pick_cancel_clean", test_pick_cancel_clean },
        { "pick_preview_pane", test_pick_preview_pane },
        { "exception_recovery", test_exception_recovery },
        { "command_exception_message", test_cmd_exception_msg },
        { "load_file_size_cap", test_load_size_cap },
        { "collection_caps", test_collection_caps },
        { "fault_allocator_clean", test_fault_allocator_clean },
        { "vm_init_oom", test_vm_init_oom },
        { "wait_is_free", test_wait_is_free },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
