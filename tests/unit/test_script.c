/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "fault_allocator.h"
#include "script/script.h"
#include "script/script_port.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <string.h>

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
 * verify arithmetic and string evaluation through :eval.
 */
static void test_eval_expressions(void) {
    TEST_ASSERT(script_supported());
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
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
 * verify buffer insert, delete, text read, and line count bindings.
 */
static void test_buffer_bindings(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.buffer_insert(0, \"hello\\nworld\")"))
        == STATUS_OK
    );
    ByteBuffer* actual = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &actual) == STATUS_OK);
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
 * verify Novus.command registration, invocation with args, and replacement.
 */
static void test_custom_command(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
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
 * verify Novus.on(:buf_saved) fires when the focused buffer is saved.
 */
static void test_event_buf_saved(void) {
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    ByteBuffer* temp_dir = nullptr;
    ByteBuffer* file_path = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &temp_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &file_path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, temp_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(file_path, byte_buffer_slice(temp_dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(file_path, SLICE_LIT("/saved.txt")) == STATUS_OK);

    TEST_ASSERT(
        ex_exec_line(
            workspace, frame,
            SLICE_LIT("eval Novus.on(:buf_saved) { |path| Novus.message('saved:' + path) }")
        )
        == STATUS_OK
    );
    BufferId buffer_id = ws_focused_view_const(workspace)->buffer;
    TEST_ASSERT(
        ws_save_buffer(workspace, buffer_id, frame, byte_buffer_slice(file_path), true) == STATUS_OK
    );
    TEST_ASSERT(workspace->msg_log->message_len > 6U);
    TEST_ASSERT(slice_starts_with(
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len),
        SLICE_LIT("saved:")
    ));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(file_path)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(temp_dir)));
    byte_buffer_destroy(file_path);
    byte_buffer_destroy(temp_dir);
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
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 12, .cols = 40 }, &workspace)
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
 * no-op buffer text callback for the leak-check unit test.
 */
static ExecStatus stub_text(void* context, Allocator allocator, ByteBuffer* out_text) {
    static_cast(void, context);
    static_cast(void, allocator);
    byte_buffer_clear(out_text);
    return STATUS_OK;
}

/**
 * no-op buffer path callback for the leak-check unit test.
 */
static ExecStatus stub_path(void* context, ByteBuffer* out_path) {
    static_cast(void, context);
    byte_buffer_clear(out_path);
    return STATUS_OK;
}

/**
 * no-op line count callback for the leak-check unit test.
 */
static u64 stub_lines(void* context) {
    static_cast(void, context);
    return 0U;
}

/**
 * no-op insert callback for the leak-check unit test.
 */
static ExecStatus stub_insert(void* context, u64 offset, ByteSlice text) {
    static_cast(void, context);
    static_cast(void, offset);
    static_cast(void, text);
    return STATUS_OK;
}

/**
 * no-op remove callback for the leak-check unit test.
 */
static ExecStatus stub_remove(void* context, u64 start, u64 length) {
    static_cast(void, context);
    static_cast(void, start);
    static_cast(void, length);
    return STATUS_OK;
}

/**
 * no-op cursor offset callback for the leak-check unit test.
 */
static u64 stub_cursor(void* context) {
    static_cast(void, context);
    return 0U;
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
 * no-op event subscription callback for the leak-check unit test.
 */
static ExecStatus stub_sub_evt(void* context, ByteSlice event_name, u32 callback_id) {
    static_cast(void, context);
    static_cast(void, event_name);
    static_cast(void, callback_id);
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
static ExecStatus stub_scratch(void* context, ByteSlice title, ByteSlice text) {
    static_cast(void, context);
    static_cast(void, title);
    static_cast(void, text);
    return STATUS_OK;
}

/**
 * verify FaultAllocator observes zero live allocations after create, eval, and destroy.
 */
static void test_fault_allocator_clean(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    ScriptPort port = {
        .buffer = {
            .text = stub_text,
            .path = stub_path,
            .line_count = stub_lines,
            .insert = stub_insert,
            .remove = stub_remove,
            .cursor_offset = stub_cursor,
        },
        .host = {
            .run_ex = stub_exec,
            .register_command = stub_reg_cmd,
            .subscribe_event = stub_sub_evt,
        },
        .ui = {
            .post_message = stub_msg,
            .post_error = stub_msg,
            .open_scratch = stub_scratch,
        },
    };
    ScriptVm* vm = nullptr;
    TEST_ASSERT(script_vm_create(fault_allocator_iface(&fault), port, &vm) == STATUS_OK);
    TEST_ASSERT(
        script_vm_eval(vm, SLICE_LIT("x = [1, 2, 3].map { |n| n * 2 }; Novus.message(x.to_s)"))
        == STATUS_OK
    );
    TEST_ASSERT(script_vm_eval(vm, SLICE_LIT("Novus.command('leak_test') { |a| a }")) == STATUS_OK);
    TEST_ASSERT(script_vm_eval(vm, SLICE_LIT("raise 'checked'")) == STATUS_ERR_INVALID);
    script_vm_destroy(vm);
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
        { "custom_command", test_custom_command },
        { "event_buf_saved", test_event_buf_saved },
        { "exception_recovery", test_exception_recovery },
        { "fault_allocator_clean", test_fault_allocator_clean },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
