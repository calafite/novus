/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "grammar/grammar.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <string.h>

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
 * verify grammar directives and language discovery in a tree-sitter-off build.
 */
static void test_off_directives(void) {
    TEST_ASSERT(!grammar_supported());
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 8, .cols = 40 }, &ws) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("language rust ext rs")) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(ws, frame, slice_from_cstr("grammar rust /x.so")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(ws, "tree-sitter support not built"));
    TEST_ASSERT(
        ex_exec_line(ws, frame, slice_from_cstr("highlights rust /x.scm")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(ws, "tree-sitter support not built"));
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("set syntax css")) == STATUS_ERR_INVALID);
    u32 buffers_before = ws_buffer_count(ws);
    u32 languages_before = grammar_registry_count(ws->grammars);
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("languages")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == buffers_before + 1U);
    TEST_ASSERT(grammar_registry_count(ws->grammars) == languages_before);
    const Buffer* report = ws_buffer_const(ws, ws_focused_view_const(ws)->buffer)->buf;
    u64 report_len = buffer_total_bytes(report);
    TEST_ASSERT(report_len < 4096U);
    char report_text[4096];
    TEST_ASSERT(
        buffer_read(report, 0, report_len, reinterpret_cast(u8*, report_text)) == STATUS_OK
    );
    report_text[report_len] = '\0';
    TEST_ASSERT(strstr(report_text, "c - built-in lexer\n") != nullptr);
    TEST_ASSERT(strstr(report_text, "rust - built-in lexer fallback; ") != nullptr);
    TEST_ASSERT(strstr(report_text, "css - optional Tree-sitter grammar disabled") != nullptr);
    TEST_ASSERT(strstr(report_text, "Tree-sitter support was disabled in this build.") != nullptr);
    const char* rust_row = strstr(report_text, "rust - ");
    TEST_ASSERT(rust_row != nullptr);
    TEST_ASSERT(strstr(rust_row + strlen("rust - "), "rust - ") == nullptr);
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("languages arg")) == STATUS_ERR_INVALID);
    TEST_ASSERT(message_is(ws, "usage: :languages"));
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("grammar-install")) == STATUS_OK);
    TEST_ASSERT(message_is(
        ws, "known grammars: css, go, html, java, javascript, lua, python, ruby, rust, tsx, "
            "typescript, yaml"
    ));
    TEST_ASSERT(
        ex_exec_line(ws, frame, slice_from_cstr("grammar-install rust")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(ws, "tree-sitter support not built"));
    ws_destroy(ws);
    arena_destroy(frame);
}

/**
 * run the tree-sitter-disabled behavior test.
 *
 * @return zero when the test succeeds
 */
int main(void) {
    grammar_runtime_init();
    test_off_directives();
    fprintf(stdout, "PASS directives_report_missing_support\n");
    return 0;
}
