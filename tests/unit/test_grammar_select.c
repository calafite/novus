/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "ex.h"
#include "grammar/parse.h"
#include "grammar_test_util.h"
#include "relex.h"
#include "selection/selection.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>

typedef void (*SelectTestFn)(const GrammarArgs*);

typedef struct {
    const char* name;
    SelectTestFn fn;
} SelectCase;

/**
 * assert that a byte range matches the expected start and end offsets.
 *
 * @param got observed byte range
 * @param start expected inclusive start offset
 * @param end expected exclusive end offset
 */
static void expect_range(ByteRange got, u64 start, u64 end) {
    TEST_ASSERT(got.start.raw == start);
    TEST_ASSERT(got.end.raw == end);
}

/**
 * assert that a byte range is zero-initialized.
 *
 * @param got observed byte range
 */
static void expect_zero_range(ByteRange got) {
    TEST_ASSERT(got.start.raw == 0U);
    TEST_ASSERT(got.end.raw == 0U);
}

/**
 * configure the editor fixture with the json grammar and finish parsing.
 *
 * @param fx editor fixture to configure
 * @param args paths to the compiled grammar module and query
 */
static void load_editor_json(Fx* fx, const GrammarArgs* args) {
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, SLICE_LIT("language json ext json")) == STATUS_OK);
    char line[512];
    i32 written = snprintf(line, sizeof(line), "grammar json %s", args->module_path);
    TEST_ASSERT(written > 0 && static_cast(usize, written) < sizeof(line));
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, SLICE_LIT("set syntax json")) == STATUS_OK);
    while (editor_has_syntax_work(fx->ws)) {
        TEST_ASSERT(editor_run_syntax(fx->ws, fs_monotonic_ns(), UINT64_MAX) == STATUS_OK);
    }
    TEST_ASSERT(grammar_parse_has_tree(fx_slot(fx)->gparse));
}

/**
 * verify enclosing and child node navigation steps.
 *
 * @param args grammar fixture paths
 */
static void test_enclosing_child(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "{\"a\": [1, 2], \"b\": 3}");
    ByteRange out = range_new(byte_offset(99U), byte_offset(99U));
    TEST_ASSERT(
        !grammar_parse_node_enclosing(fx.parse, range_new(byte_offset(7U), byte_offset(8U)), &out)
    );
    expect_zero_range(out);
    out = range_new(byte_offset(99U), byte_offset(99U));
    TEST_ASSERT(
        !grammar_parse_node_child(fx.parse, range_new(byte_offset(0U), byte_offset(21U)), &out)
    );
    expect_zero_range(out);

    gfx_finish(&fx);
    TEST_ASSERT(
        grammar_parse_node_enclosing(fx.parse, range_new(byte_offset(7U), byte_offset(8U)), &out)
    );
    expect_range(out, 6U, 12U);
    TEST_ASSERT(grammar_parse_node_enclosing(fx.parse, out, &out));
    expect_range(out, 1U, 12U);
    TEST_ASSERT(grammar_parse_node_enclosing(fx.parse, out, &out));
    expect_range(out, 0U, 21U);
    TEST_ASSERT(!grammar_parse_node_enclosing(fx.parse, out, &out));
    expect_zero_range(out);

    TEST_ASSERT(
        grammar_parse_node_child(fx.parse, range_new(byte_offset(0U), byte_offset(21U)), &out)
    );
    expect_range(out, 1U, 12U);
    TEST_ASSERT(grammar_parse_node_child(fx.parse, out, &out));
    expect_range(out, 1U, 4U);
    TEST_ASSERT(
        grammar_parse_node_child(fx.parse, range_new(byte_offset(6U), byte_offset(12U)), &out)
    );
    expect_range(out, 7U, 8U);
    TEST_ASSERT(!grammar_parse_node_child(fx.parse, out, &out));
    expect_zero_range(out);
    gfx_destroy(&fx);
}

/**
 * verify around and inside grammar textobject ranges.
 *
 * @param args grammar fixture paths
 */
static void test_textobj_bounds(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "{\"a\": [1, 2], \"b\": {}}");
    gfx_finish(&fx);
    ByteRange out = { 0 };

    TEST_ASSERT(grammar_parse_textobject(fx.parse, 7U, GRAMMAR_OBJ_BLOCK, true, &out));
    expect_range(out, 6U, 12U);
    TEST_ASSERT(grammar_parse_textobject(fx.parse, 7U, GRAMMAR_OBJ_BLOCK, false, &out));
    expect_range(out, 7U, 11U);

    TEST_ASSERT(grammar_parse_textobject(fx.parse, 1U, GRAMMAR_OBJ_BLOCK, true, &out));
    expect_range(out, 0U, 22U);
    TEST_ASSERT(grammar_parse_textobject(fx.parse, 1U, GRAMMAR_OBJ_BLOCK, false, &out));
    expect_range(out, 1U, 21U);

    TEST_ASSERT(grammar_parse_textobject(fx.parse, 2U, GRAMMAR_OBJ_PARAMETER, true, &out));
    expect_range(out, 1U, 12U);
    TEST_ASSERT(grammar_parse_textobject(fx.parse, 2U, GRAMMAR_OBJ_PARAMETER, false, &out));
    expect_range(out, 6U, 12U);

    TEST_ASSERT(grammar_parse_textobject(fx.parse, 19U, GRAMMAR_OBJ_BLOCK, true, &out));
    expect_range(out, 19U, 21U);
    TEST_ASSERT(grammar_parse_textobject(fx.parse, 19U, GRAMMAR_OBJ_BLOCK, false, &out));
    expect_range(out, 20U, 20U);

    out = range_new(byte_offset(9U), byte_offset(10U));
    TEST_ASSERT(!grammar_parse_textobject(fx.parse, 2U, GRAMMAR_OBJ_FUNCTION, true, &out));
    expect_zero_range(out);
    gfx_destroy(&fx);
}

/**
 * verify forward and backward next-node jumps including nested blocks.
 *
 * @param args grammar fixture paths
 */
static void test_next_node(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "{\"a\": 1, \"b\": 2, \"c\": 3}");
    gfx_finish(&fx);
    ByteRange out = { 0 };

    TEST_ASSERT(grammar_parse_next_node(fx.parse, 0U, GRAMMAR_OBJ_PARAMETER, true, &out));
    expect_range(out, 1U, 7U);
    TEST_ASSERT(grammar_parse_next_node(fx.parse, 1U, GRAMMAR_OBJ_PARAMETER, true, &out));
    expect_range(out, 9U, 15U);
    TEST_ASSERT(grammar_parse_next_node(fx.parse, 9U, GRAMMAR_OBJ_PARAMETER, true, &out));
    expect_range(out, 17U, 23U);
    TEST_ASSERT(!grammar_parse_next_node(fx.parse, 17U, GRAMMAR_OBJ_PARAMETER, true, &out));
    expect_zero_range(out);

    TEST_ASSERT(grammar_parse_next_node(fx.parse, 24U, GRAMMAR_OBJ_PARAMETER, false, &out));
    expect_range(out, 17U, 23U);
    TEST_ASSERT(grammar_parse_next_node(fx.parse, 17U, GRAMMAR_OBJ_PARAMETER, false, &out));
    expect_range(out, 9U, 15U);
    TEST_ASSERT(grammar_parse_next_node(fx.parse, 9U, GRAMMAR_OBJ_PARAMETER, false, &out));
    expect_range(out, 1U, 7U);
    TEST_ASSERT(!grammar_parse_next_node(fx.parse, 1U, GRAMMAR_OBJ_PARAMETER, false, &out));
    expect_zero_range(out);
    gfx_destroy(&fx);

    GFx nested = { 0 };
    gfx_init(&nested, args, "[[1], [2]]");
    gfx_finish(&nested);
    TEST_ASSERT(grammar_parse_next_node(nested.parse, 0U, GRAMMAR_OBJ_BLOCK, true, &out));
    expect_range(out, 1U, 4U);
    TEST_ASSERT(grammar_parse_next_node(nested.parse, 1U, GRAMMAR_OBJ_BLOCK, true, &out));
    expect_range(out, 6U, 9U);
    TEST_ASSERT(grammar_parse_next_node(nested.parse, 8U, GRAMMAR_OBJ_BLOCK, false, &out));
    expect_range(out, 6U, 9U);
    TEST_ASSERT(grammar_parse_next_node(nested.parse, 6U, GRAMMAR_OBJ_BLOCK, false, &out));
    expect_range(out, 1U, 4U);
    TEST_ASSERT(grammar_parse_next_node(nested.parse, 1U, GRAMMAR_OBJ_BLOCK, false, &out));
    expect_range(out, 0U, 10U);
    gfx_destroy(&nested);
}

/**
 * verify grammar selection keys are graceful no-ops without a parse tree.
 *
 * @param args unused grammar fixture paths
 */
static void test_no_tree_noop(const GrammarArgs* args) {
    static_cast(void, args);
    Fx fx = { 0 };
    fx_init(&fx, "{\"a\": [1, 2], \"b\": 3}");
    FX_SET(&fx, 0, fwd(7, 8));
    TEST_ASSERT(!grammar_parse_has_tree(fx_slot(&fx)->gparse));
    keys(&fx, "<A-o><A-i>]f[f]c[cmaamia");
    FX_SELS(&fx, fwd(7, 8));
    fx_destroy(&fx);
}

/**
 * verify editor expand, shrink, and textobject keybindings against json ast nodes.
 *
 * @param args grammar fixture paths
 */
static void test_editor_ast_select(const GrammarArgs* args) {
    Fx fx = { 0 };
    fx_init(&fx, "{\"a\": [1, 2], \"b\": 3}");
    load_editor_json(&fx, args);
    FX_SET(&fx, 0, fwd(7, 8));

    keys(&fx, "<A-o>");
    FX_SELS(&fx, fwd(6, 12));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 1U);
    keys(&fx, "<A-o>");
    FX_SELS(&fx, fwd(1, 12));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 2U);
    keys(&fx, "<A-o>");
    FX_SELS(&fx, fwd(0, 21));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 3U);
    keys(&fx, "<A-o>");
    FX_SELS(&fx, fwd(0, 21));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 3U);

    keys(&fx, "<A-i>");
    FX_SELS(&fx, fwd(1, 12));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 2U);
    keys(&fx, "<A-i>");
    FX_SELS(&fx, fwd(6, 12));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 1U);
    keys(&fx, "<A-i>");
    FX_SELS(&fx, fwd(7, 8));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 0U);
    keys(&fx, "<A-i>");
    FX_SELS(&fx, fwd(7, 8));

    keys(&fx, "<A-o>");
    FX_SELS(&fx, fwd(6, 12));
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 1U);
    FX_SET(&fx, 0, fwd(0, 21));
    keys(&fx, "<A-i>");
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 0U);
    FX_SELS(&fx, fwd(1, 12));

    FX_SET(&fx, 0, fwd(7, 8));
    keys(&fx, "v<A-o>");
    FX_SELS(&fx, fwd(6, 12));
    keys(&fx, "<A-i>");
    FX_SELS(&fx, fwd(7, 8));
    keys(&fx, "<Esc>");

    FX_SET(&fx, 0, fwd(2, 3));
    keys(&fx, "maa");
    FX_SELS(&fx, fwd(1, 12));
    keys(&fx, "mia");
    FX_SELS(&fx, fwd(6, 12));

    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(fx.ws, &other) == STATUS_OK);
    FX_SET(&fx, 0, fwd(7, 8));
    keys(&fx, "<A-o>");
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), other) == STATUS_OK);
    TEST_ASSERT(fx_view_c(&fx)->ast_hist.len == 0U);
    fx_destroy(&fx);
}

static const SelectCase CASES[] = {
    { "enclosing_and_child_steps", test_enclosing_child },
    { "textobject_around_and_inside", test_textobj_bounds },
    { "next_node_forward_and_backward", test_next_node },
    { "editor_no_tree_graceful_noop", test_no_tree_noop },
    { "editor_ast_expand_shrink_and_textobj", test_editor_ast_select },
};

/**
 * run all grammar selection unit tests against the supplied fixture paths.
 *
 * @param argc argument count
 * @param argv argument vector containing module and highlights query paths
 * @return zero when all tests pass, or 2 on invalid arguments
 */
int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: test_grammar_select <module> <highlights.scm>\n");
        return 2;
    }
    grammar_runtime_init();
    GrammarArgs args = { .module_path = argv[1], .highlights_path = argv[2] };
    const u32 count = static_cast(u32, sizeof(CASES) / sizeof(CASES[0]));
    for (u32 index = 0U; index < count; index += 1U) {
        CASES[index].fn(&args);
        fprintf(stdout, "PASS %s\n", CASES[index].name);
    }
    fprintf(stdout, "Ran %u tests successfully.\n", count);
    return 0;
}
