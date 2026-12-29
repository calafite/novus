/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-29
 */
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>

/**
 * compare the current workspace message with expected text.
 *
 * @param workspace workspace supplying the message log
 * @param expect expected null-terminated message text
 * @return true when both byte sequences match exactly
 */
static bool message_is(const Workspace* workspace, const char* expect) {
    return slice_eq(
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len),
        slice_from_cstr(expect)
    );
}

/**
 * verify lsp directives report missing support in an lsp-disabled build.
 */
static void test_off_directives(void) {
    TEST_ASSERT(!lsp_supported());
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 8, .cols = 40 }, &ws) == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(ws, frame, slice_from_cstr("lsp rust rust-analyzer")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(ws, "lsp support not built"));
    TEST_ASSERT(
        ex_exec_line(ws, frame, slice_from_cstr("lsp_root rust Cargo.toml")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(ws, "lsp support not built"));
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("lsp-restart")) == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("lsp-stop")) == STATUS_ERR_INVALID);
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("lsp-info")) == STATUS_ERR_INVALID);
    TEST_ASSERT(!lsp_has_servers(ws->lsp));
    lsp_shutdown_all(ws->lsp, 10);
    ws_destroy(ws);
    arena_destroy(frame);
}

/**
 * run the lsp-disabled directive test.
 *
 * @return zero when the test succeeds
 */
int main(void) {
    test_off_directives();
    fprintf(stdout, "PASS directives_report_missing_support\n");
    return 0;
}
