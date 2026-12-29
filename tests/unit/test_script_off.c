/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "script/script.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>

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
 * verify scripting commands report disabled mruby support cleanly.
 */
static void test_script_disabled(void) {
    TEST_ASSERT(!script_supported());
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* workspace = nullptr;
    TEST_ASSERT(
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 8, .cols = 40 }, &workspace)
        == STATUS_OK
    );

    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("eval 1 + 1")) == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(workspace->msg_log->message_is_error);
    TEST_ASSERT(message_is(workspace, "mruby support is disabled"));

    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("ruby-load /tmp/missing.rb"))
        == STATUS_ERR_NOT_FOUND
    );
    TEST_ASSERT(message_is(workspace, "mruby support is disabled"));

    ws_destroy(workspace);
    arena_destroy(frame);
}

/**
 * run disabled-mruby stub tests.
 *
 * @return zero on success.
 */
int main(void) {
    const TestCase cases[] = {
        { "script_disabled", test_script_disabled },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
