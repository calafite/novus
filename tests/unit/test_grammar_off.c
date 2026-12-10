/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-10
 */
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/workspace.h"
#include "grammar/grammar.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>

static bool message_is(const Workspace* ws, const char* expect) {
    return slice_eq(slice_from_parts(ws->message, ws->message_len), slice_from_cstr(expect));
}

static void test_directives_report_missing_support(void) {
    TEST_ASSERT(!grammar_supported());
    Arena frame = { 0 };
    TEST_ASSERT(arena_init(&frame, 1U << 16) == STATUS_OK);
    Workspace ws = { 0 };
    TEST_ASSERT(ws_open(&ws, &frame, slice_empty(), 8, 40) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(&ws, &frame, slice_from_cstr("language rust ext rs")) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(&ws, &frame, slice_from_cstr("grammar rust /x.so")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(&ws, "tree-sitter support not built"));
    TEST_ASSERT(
        ex_exec_line(&ws, &frame, slice_from_cstr("highlights rust /x.scm")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(&ws, "tree-sitter support not built"));
    TEST_ASSERT(
        ex_exec_line(&ws, &frame, slice_from_cstr("set syntax rust")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(ex_exec_line(&ws, &frame, slice_from_cstr("grammar-install")) == STATUS_OK);
    TEST_ASSERT(message_is(
        &ws, "known grammars: css, go, html, javascript, lua, python, rust, tsx, typescript, yaml"
    ));
    TEST_ASSERT(
        ex_exec_line(&ws, &frame, slice_from_cstr("grammar-install rust")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(message_is(&ws, "tree-sitter support not built"));
    ws_destroy(&ws);
    arena_destroy(&frame);
}

int main(void) {
    grammar_runtime_init();
    test_directives_report_missing_support();
    fprintf(stdout, "PASS directives_report_missing_support\n");
    return 0;
}
