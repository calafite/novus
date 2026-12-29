/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "fault_allocator.h"
#include "grammar/grammar.h"
#include "lsp/lsp.h"
#include "snippet.h"
#include "test_harness.h"
#include "workspace.h"
#include "workspace_internal.h"

#include <string.h>

static constexpr u64 ARENA_CAP = 64ULL * 1024ULL;

/**
 * read the full contents of the currently focused buffer into out.
 *
 * @param workspace active workspace handle.
 * @param out destination byte buffer cleared before reading.
 */
static void read_focused(const Workspace* workspace, ByteBuffer* out) {
    const Buffer* buf = ws_focused_buffer_const(workspace)->buf;
    u64 len = buffer_total_bytes(buf);
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_resize(out, len) == STATUS_OK);
    if (len > 0U) {
        TEST_ASSERT(buffer_read(buf, 0U, len, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * check whether haystack contains the literal C string needle.
 *
 * @param haystack byte slice to search.
 * @param needle null-terminated substring to locate.
 * @return true when needle occurs inside haystack.
 */
static bool slice_has(ByteSlice haystack, const char* needle) {
    ByteSlice sub = slice_from_cstr(needle);
    if (sub.len == 0U) {
        return true;
    }
    if (sub.len > haystack.len) {
        return false;
    }
    u64 last = haystack.len - sub.len;
    for (u64 index = 0U; index <= last; index += 1U) {
        if (memcmp(haystack.ptr + index, sub.ptr, sub.len) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * return a successful empty provider for inspect registry setup.
 *
 * @param context unused provider context.
 * @param token unused provider token.
 * @param out unused expansion output.
 * @return success status.
 */
static ExecStatus inspect_snippet(void* context, u32 token, SnipExpansion* out) {
    static_cast(void, context);
    static_cast(void, token);
    static_cast(void, out);
    return STATUS_OK;
}

/**
 * seed the focused scratch buffer with non-empty text so it is not auto-closed.
 *
 * @param workspace active workspace handle.
 */
static void seed_focused(Workspace* workspace) {
    Buffer* buf = ws_focused_buffer(workspace)->buf;
    BufferApplySpec spec = { .text = SLICE_LIT("hello\nworld\n") };
    TEST_ASSERT(buffer_apply_edit(buf, spec, nullptr) == STATUS_OK);
    buffer_mark_saved(buf);
}

/**
 * verify :inspect default invocation emits all runtime sections into *inspect*.
 */
static void test_inspect_all_sections(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), scratch, open, &ws) == STATUS_OK);
    seed_focused(ws);

    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("inspect")) != nullptr);
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect")) == STATUS_OK);
    TEST_ASSERT(!ws_focused_dirty(ws));
    ByteSlice title = buffer_file_path(ws_focused_buffer_const(ws)->buf);
    TEST_ASSERT(slice_eq(title, SLICE_LIT("*inspect*")));

    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(fault_allocator_iface(&fault), 0U, &text) == STATUS_OK);
    read_focused(ws, text);
    ByteSlice body = byte_buffer_slice(text);
    TEST_ASSERT(slice_has(body, "[buffers]"));
    TEST_ASSERT(slice_has(body, "views:"));
    TEST_ASSERT(slice_has(body, "[commands]"));
    TEST_ASSERT(slice_has(body, "inspect [dynamic]"));
    TEST_ASSERT(slice_has(body, "[bus]"));
    TEST_ASSERT(slice_has(body, "gitsigns"));
    TEST_ASSERT(slice_has(body, "[overlays]"));
    TEST_ASSERT(slice_has(body, "[lsp]"));
    TEST_ASSERT(slice_has(body, "[grammars]"));
    TEST_ASSERT(slice_has(body, "[snippets]"));
    if (lsp_supported()) {
        TEST_ASSERT(slice_has(body, "supported: yes"));
    } else {
        TEST_ASSERT(slice_has(body, "supported: no"));
    }
    if (grammar_supported()) {
        TEST_ASSERT(slice_has(body, "declared:"));
    } else {
        TEST_ASSERT(slice_has(body, "supported: no"));
    }

    byte_buffer_destroy(text);
    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify focused section selectors emit only their requested runtime section.
 */
static void test_inspect_sections(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), scratch, open, &ws) == STATUS_OK);
    seed_focused(ws);

    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(fault_allocator_iface(&fault), 0U, &text) == STATUS_OK);

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect bus")) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[bus]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "subscribers:"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "gitsigns"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[overlays]"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[commands]"));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect overlays")) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[overlays]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "priority="));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "status=idle"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[bus]"));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect commands")) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[commands]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "builtin:"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "dynamic: 1"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "inspect [dynamic]"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[buffers]"));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect buffers")) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[buffers]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "*inspect*"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[lsp]"));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect lsp")) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[lsp]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "configured:"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[grammars]"));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect grammars")) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[grammars]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "declared:"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[lsp]"));

    byte_buffer_destroy(text);
    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify :inspect snippets lists registered definitions only.
 */
static void test_inspect_snippets(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), scratch, open, &ws) == STATUS_OK);
    seed_focused(ws);
    SnipSpec spec = {
        .name = SLICE_LIT("headers"),
        .lang = SLICE_LIT("c"),
        .owner = 7U,
        .expand = inspect_snippet,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect snippets")) == STATUS_OK);
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(fault_allocator_iface(&fault), 0U, &text) == STATUS_OK);
    read_focused(ws, text);
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "[snippets]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(text), "headers lang=c owner=7"));
    TEST_ASSERT(!slice_has(byte_buffer_slice(text), "[grammars]"));
    byte_buffer_destroy(text);
    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify repeated :inspect calls reuse *inspect* without growing buffer count.
 */
static void test_inspect_reuse(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), scratch, open, &ws) == STATUS_OK);
    seed_focused(ws);

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect")) == STATUS_OK);
    u32 count_after_first = ws_buffer_count(ws);
    BufferId inspect_id = ws_focused_view_const(ws)->buffer;
    TEST_ASSERT(count_after_first == 2U);

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect all")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == count_after_first);
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(ws)->buffer, inspect_id));
    TEST_ASSERT(!ws_focused_dirty(ws));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":bd")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == 1U);
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == 2U);

    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify invalid section names and extra arguments fail without creating *inspect*.
 */
static void test_inspect_invalid_args(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), scratch, open, &ws) == STATUS_OK);
    seed_focused(ws);

    BufferId orig = ws_focused_view_const(ws)->buffer;
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect bogus")) == STATUS_ERR_INVALID);
    TEST_ASSERT(ws_buffer_count(ws) == 1U);
    TEST_ASSERT(buffer_id_eq(ws_focused_view_const(ws)->buffer, orig));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":inspect bus extra")) == STATUS_ERR_INVALID);
    TEST_ASSERT(ws_buffer_count(ws) == 1U);

    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * execute all :inspect unit and integration tests.
 *
 * @return zero when all assertions pass.
 */
int main(void) {
    const TestCase cases[] = {
        { "inspect_all_sections", test_inspect_all_sections },
        { "inspect_focused_sections", test_inspect_sections },
        { "inspect_snippets", test_inspect_snippets },
        { "inspect_reuse_and_recreate", test_inspect_reuse },
        { "inspect_invalid_args", test_inspect_invalid_args },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
