/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-28
 */
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "buffer/buffer.h"
#include "editor/ex.h"
#include "workspace_internal.h"
#include "grammar/grammar.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * purpose: compare the current workspace message with expected text.
 * invariants: both slices are borrowed and remain unchanged.
 * algorithm: compare the message and expected text as length-delimited byte slices.
 * params: ws supplies the current message and expect supplies its expected contents.
 * returns: true when both byte sequences match exactly.
 */
static bool message_is(const Workspace* ws, const char* expect) {
    return slice_eq(
        slice_from_parts(ws->msg_log->message, ws->msg_log->message_len), slice_from_cstr(expect)
    );
}

/*
 * purpose: verify grammar directives and language discovery in a tree-sitter-off build.
 * invariants: the command creates only its report buffer and leaves the grammar registry intact.
 * algorithm: execute commands and inspect their statuses, report text, and registry state.
 * params: none.
 * returns: void; failed assertions terminate the unit test.
 */
static void test_directives_report_missing_support(void) {
    TEST_ASSERT(!grammar_supported());
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(allocator_heap(), frame, (WsOpenSpec){ .rows = 8, .cols = 40 }, &ws) == STATUS_OK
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
    uint32_t buffers_before = ws_buffer_count(ws);
    uint32_t languages_before = grammar_registry_count(ws->grammars);
    TEST_ASSERT(ex_exec_line(ws, frame, slice_from_cstr("languages")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == buffers_before + 1U);
    TEST_ASSERT(grammar_registry_count(ws->grammars) == languages_before);
    const Buffer* report = ws_buffer_const(ws, ws_focused_view_const(ws)->buffer)->buf;
    uint64_t report_len = buffer_total_bytes(report);
    TEST_ASSERT(report_len < 4096U);
    char report_text[4096];
    TEST_ASSERT(buffer_read(report, 0, report_len, (uint8_t*)report_text) == STATUS_OK);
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
 * runs the tree-sitter-disabled behavior test.
 *
 * initializes the grammar runtime before the workspace checks.
 *
 * returns zero when the test succeeds.
 */
int main(void) {
    grammar_runtime_init();
    test_directives_report_missing_support();
    fprintf(stdout, "PASS directives_report_missing_support\n");
    return 0;
}
