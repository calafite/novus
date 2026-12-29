/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#include "core/slice.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "snippet.h"
#include "snippet_text.h"
#include "test_harness.h"

/**
 * return an empty successful provider for registry contract tests.
 *
 * @param context unused provider context.
 * @param token unused provider token.
 * @param out unused expansion destination.
 * @return success status.
 */
static ExecStatus expand_empty(void* context, u32 token, SnipExpansion* out) {
    static_cast(void, context);
    static_cast(void, token);
    static_cast(void, out);
    return STATUS_OK;
}

/**
 * confirm copied definitions shadow by owner and reveal after removal.
 */
static void test_shadow_reveal(void) {
    SnipRegistry* registry = nullptr;
    TEST_ASSERT(snip_reg_create(test_allocator(), &registry) == STATUS_OK);
    SnipSpec base = {
        .name = SLICE_LIT("guard"),
        .lang = SLICE_LIT("c"),
        .owner = 1U,
        .token = 10U,
        .expand = expand_empty,
    };
    SnipSpec overlay = base;
    overlay.owner = 2U;
    overlay.token = 20U;
    u32 base_id = 0U;
    u32 overlay_id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(registry, &base, &base_id, &old_token) == STATUS_OK);
    TEST_ASSERT(old_token == 0U);
    TEST_ASSERT(snip_reg_put(registry, &overlay, &overlay_id, &old_token) == STATUS_OK);
    u32 scan = 0U;
    SnipView view = { 0 };
    TEST_ASSERT(snip_reg_next(registry, SLICE_LIT("c"), &scan, &view));
    TEST_ASSERT(view.id == overlay_id && view.token == 20U);
    TEST_ASSERT(!snip_reg_next(registry, SLICE_LIT("c"), &scan, &view));
    TEST_ASSERT(snip_reg_remove(registry, overlay_id, &old_token));
    TEST_ASSERT(old_token == 20U);
    scan = 0U;
    TEST_ASSERT(snip_reg_next(registry, SLICE_LIT("c"), &scan, &view));
    TEST_ASSERT(view.id == base_id && view.token == 10U);
    TEST_ASSERT(!snip_reg_find(registry, overlay_id, &view));
    snip_reg_destroy(registry);
}

/**
 * confirm same-owner replacement keeps its id and copies updated strings.
 */
static void test_replace_and_copy(void) {
    SnipRegistry* registry = nullptr;
    TEST_ASSERT(snip_reg_create(test_allocator(), &registry) == STATUS_OK);
    u8 name[] = "alpha";
    SnipSpec spec = {
        .name = slice_from_parts(name, 5U),
        .detail = SLICE_LIT("first"),
        .owner = 4U,
        .token = 8U,
        .expand = expand_empty,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(registry, &spec, &id, &old_token) == STATUS_OK);
    name[0] = 'x';
    spec.name = SLICE_LIT("alpha");
    spec.detail = SLICE_LIT("second");
    spec.token = 9U;
    u32 next_id = 0U;
    TEST_ASSERT(snip_reg_put(registry, &spec, &next_id, &old_token) == STATUS_OK);
    TEST_ASSERT(next_id == id && old_token == 8U);
    SnipView view = { 0 };
    TEST_ASSERT(snip_reg_find(registry, id, &view));
    TEST_ASSERT(slice_eq(view.name, SLICE_LIT("alpha")));
    TEST_ASSERT(slice_eq(view.detail, SLICE_LIT("second")));
    TEST_ASSERT(view.token == 9U);
    snip_reg_destroy(registry);
}

/**
 * verify redefinition takes precedence and removed slots are compacted.
 */
static void test_redefine_precedence(void) {
    SnipRegistry* registry = nullptr;
    TEST_ASSERT(snip_reg_create(test_allocator(), &registry) == STATUS_OK);
    SnipSpec first = {
        .name = SLICE_LIT("same"),
        .owner = 1U,
        .token = 1U,
        .expand = expand_empty,
    };
    SnipSpec second = first;
    second.owner = 2U;
    second.token = 2U;
    u32 first_id = 0U;
    u32 second_id = 0U;
    u32 token = 0U;
    TEST_ASSERT(snip_reg_put(registry, &first, &first_id, &token) == STATUS_OK);
    TEST_ASSERT(snip_reg_put(registry, &second, &second_id, &token) == STATUS_OK);
    first.token = 3U;
    u32 stable_id = 0U;
    TEST_ASSERT(snip_reg_put(registry, &first, &stable_id, &token) == STATUS_OK);
    TEST_ASSERT(stable_id == first_id && token == 1U);
    u32 scan = 0U;
    SnipView view = { 0 };
    TEST_ASSERT(snip_reg_next(registry, slice_empty(), &scan, &view));
    TEST_ASSERT(view.id == first_id && view.token == 3U);
    TEST_ASSERT(!snip_reg_next(registry, slice_empty(), &scan, &view));
    TEST_ASSERT(snip_reg_remove(registry, first_id, &token));
    scan = 0U;
    TEST_ASSERT(snip_reg_next(registry, slice_empty(), &scan, &view));
    TEST_ASSERT(view.id == second_id && view.token == 2U);
    snip_reg_destroy(registry);
}

/**
 * confirm exact-language definitions beat global ones and unrelated languages filter out.
 */
static void test_language_precedence(void) {
    SnipRegistry* registry = nullptr;
    TEST_ASSERT(snip_reg_create(test_allocator(), &registry) == STATUS_OK);
    SnipSpec global = {
        .name = SLICE_LIT("head"),
        .owner = 1U,
        .token = 1U,
        .expand = expand_empty,
    };
    SnipSpec specific = global;
    specific.lang = SLICE_LIT("c");
    specific.owner = 2U;
    specific.token = 2U;
    u32 id = 0U;
    u32 token = 0U;
    TEST_ASSERT(snip_reg_put(registry, &global, &id, &token) == STATUS_OK);
    TEST_ASSERT(snip_reg_put(registry, &specific, &id, &token) == STATUS_OK);
    u32 scan = 0U;
    SnipView view = { 0 };
    TEST_ASSERT(snip_reg_next(registry, SLICE_LIT("c"), &scan, &view));
    TEST_ASSERT(view.token == 2U);
    scan = 0U;
    TEST_ASSERT(snip_reg_next(registry, SLICE_LIT("rust"), &scan, &view));
    TEST_ASSERT(view.token == 1U);
    snip_reg_destroy(registry);

    TEST_ASSERT(snip_reg_create(test_allocator(), &registry) == STATUS_OK);
    TEST_ASSERT(snip_reg_put(registry, &specific, &id, &token) == STATUS_OK);
    TEST_ASSERT(snip_reg_put(registry, &global, &id, &token) == STATUS_OK);
    scan = 0U;
    TEST_ASSERT(snip_reg_next(registry, SLICE_LIT("c"), &scan, &view));
    TEST_ASSERT(view.token == 2U);
    scan = 0U;
    TEST_ASSERT(snip_reg_next(registry, SLICE_LIT("rust"), &scan, &view));
    TEST_ASSERT(view.token == 1U);
    snip_reg_destroy(registry);
}

/**
 * reject names outside the documented ASCII identifier alphabet.
 */
static void test_invalid_names(void) {
    SnipRegistry* registry = nullptr;
    TEST_ASSERT(snip_reg_create(test_allocator(), &registry) == STATUS_OK);
    SnipSpec spec = {
        .name = SLICE_LIT("bad-name"),
        .expand = expand_empty,
    };
    u32 id = 0U;
    u32 token = 0U;
    TEST_ASSERT(snip_reg_put(registry, &spec, &id, &token) == STATUS_ERR_INVALID);
    spec.name = SLICE_LIT("ok_7");
    TEST_ASSERT(snip_reg_put(registry, &spec, &id, &token) == STATUS_OK);
    snip_reg_destroy(registry);
}

/**
 * verify every allocation in registry creation and insertion can fail cleanly.
 */
static void test_oom(void) {
    for (u64 fail = 0U; fail < 3U; fail += 1U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail);
        SnipRegistry* registry = nullptr;
        ExecStatus status = snip_reg_create(fault_allocator_iface(&fault), &registry);
        if (status == STATUS_OK) {
            SnipSpec spec = {
                .name = SLICE_LIT("guard"),
                .detail = SLICE_LIT("include guard"),
                .expand = expand_empty,
            };
            u32 id = 0U;
            u32 token = 0U;
            status = snip_reg_put(registry, &spec, &id, &token);
            snip_reg_destroy(registry);
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
    }
}

/**
 * preserve the current definition when replacement string allocation fails.
 */
static void test_replace_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    SnipRegistry* registry = nullptr;
    TEST_ASSERT(snip_reg_create(fault_allocator_iface(&fault), &registry) == STATUS_OK);
    SnipSpec spec = {
        .name = SLICE_LIT("guard"),
        .detail = SLICE_LIT("old"),
        .owner = 7U,
        .token = 11U,
        .expand = expand_empty,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(registry, &spec, &id, &old_token) == STATUS_OK);
    spec.detail = SLICE_LIT("new detail");
    spec.token = 12U;
    fault_allocator_arm(&fault, 0U);
    u32 next_id = 0U;
    TEST_ASSERT(snip_reg_put(registry, &spec, &next_id, &old_token) == STATUS_ERR_OOM);
    SnipView view = { 0 };
    TEST_ASSERT(snip_reg_find(registry, id, &view));
    TEST_ASSERT(view.token == 11U && slice_eq(view.detail, SLICE_LIT("old")));
    fault_allocator_disarm(&fault);
    snip_reg_destroy(registry);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify blank-line preservation, continuation indentation and cursor mapping.
 */
static void test_text_indentation(void) {
    ByteBuffer* output = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &output) == STATUS_OK);
    u64 cursor = 0U;
    ByteSlice source = SLICE_LIT("a\n\nb\nc");
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = source,
                .cursor = source.len,
                .indent = SLICE_LIT("  "),
                .newline = SLICE_LIT("\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(output), SLICE_LIT("a\n\n  b\n  c")));
    TEST_ASSERT(cursor == byte_buffer_length(output));
    source = SLICE_LIT("a\nb");
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = source,
                .cursor = 2U,
                .indent = SLICE_LIT("\t"),
                .newline = SLICE_LIT("\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(output), SLICE_LIT("a\n\tb")));
    TEST_ASSERT(cursor == 3U);
    byte_buffer_destroy(output);
}

/**
 * verify CRLF output and cursor mapping at the start, middle and end.
 */
static void test_text_crlf_cursor(void) {
    ByteBuffer* output = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &output) == STATUS_OK);
    ByteSlice source = SLICE_LIT("ab\r\ncd");
    u64 cursor = 0U;
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = source,
                .cursor = 0U,
                .indent = SLICE_LIT("  "),
                .newline = SLICE_LIT("\r\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(output), SLICE_LIT("ab\r\n  cd")));
    TEST_ASSERT(cursor == 0U);
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = source,
                .cursor = 1U,
                .indent = SLICE_LIT("  "),
                .newline = SLICE_LIT("\r\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(cursor == 1U);
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = source,
                .cursor = source.len,
                .indent = SLICE_LIT("  "),
                .newline = SLICE_LIT("\r\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(cursor == byte_buffer_length(output));
    byte_buffer_destroy(output);
}

/**
 * verify normalized LF output, CRLF boundary mapping and bare CR preservation.
 */
static void test_text_newline_edges(void) {
    ByteBuffer* output = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &output) == STATUS_OK);
    u64 cursor = 0U;
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = SLICE_LIT("a\r\nb"),
                .cursor = 2U,
                .indent = slice_empty(),
                .newline = SLICE_LIT("\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(output), SLICE_LIT("a\nb")));
    TEST_ASSERT(cursor == 1U);
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = SLICE_LIT("tail\r"),
                .cursor = 5U,
                .indent = slice_empty(),
                .newline = SLICE_LIT("\n"),
            },
            output, &cursor
        )
        == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(output), SLICE_LIT("tail\r")));
    TEST_ASSERT(cursor == 5U);
    byte_buffer_destroy(output);
}

/**
 * reject expansions beyond the configured byte ceiling before output mutation.
 */
static void test_text_limit(void) {
    ByteBuffer* output = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &output) == STATUS_OK);
    u8* text = nullptr;
    TEST_ASSERT(allocator_array(test_allocator(), u8, SNIP_EXPANSION_MAX + 1U, &text) == STATUS_OK);
    u64 cursor = 0U;
    TEST_ASSERT(
        snip_text_build(
            (SnipTextSpec){
                .text = slice_from_parts(text, SNIP_EXPANSION_MAX + 1U),
                .cursor = 0U,
                .indent = slice_empty(),
                .newline = SLICE_LIT("\n"),
            },
            output, &cursor
        )
        == STATUS_ERR_INVALID
    );
    allocator_free(test_allocator(), text, SNIP_EXPANSION_MAX + 1U);
    byte_buffer_destroy(output);
}

/**
 * run snippet registry behavior and failure contract checks.
 *
 * @return zero when every assertion passes.
 */
int main(void) {
    const TestCase cases[] = {
        { "shadow_reveal", test_shadow_reveal },
        { "replace_and_copy", test_replace_and_copy },
        { "redefine_precedence", test_redefine_precedence },
        { "language_precedence", test_language_precedence },
        { "invalid_names", test_invalid_names },
        { "oom", test_oom },
        { "replace_oom", test_replace_oom },
        { "text_indentation", test_text_indentation },
        { "text_crlf_cursor", test_text_crlf_cursor },
        { "text_newline_edges", test_text_newline_edges },
        { "text_limit", test_text_limit },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
