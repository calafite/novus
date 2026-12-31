/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "selection/selection.h"
#include "test_harness.h"
#include "text/grapheme.h"
#include "workspace_internal.h"

constexpr u64 LONG_LINE_BYTES = 1000000;
constexpr u64 LONG_LINE_STRIDE = 50;
constexpr u64 TEXT_CAP = 512;

/**
 * press tab at one cursor in insert mode, then leave insert mode.
 *
 * @param fx active editor fixture with expandtab enabled
 * @param offset byte offset of the cursor
 */
static void tab_at(Fx* fx, u64 offset) {
    FX_SET(fx, 0, fwd(offset, offset + 1U));
    keys(fx, "i<Tab><Esc>");
}

/**
 * verify that tabbing many cursors at once matches tabbing them one at a time from the end,
 * over tabs, wide characters, combining marks and crlf line endings.
 */
static void test_tab_parity(void) {
    static const char* const TEXT = "ab\tc\xE4\xB8\x96\xE7\x95\x8C"
                                    "de\tfg hij\r\n\t\tx\xE4\xB8\x96yz\r\n\r\n"
                                    "e\xCC\x81q\trstuvwx\n";
    ByteSlice text = slice_from_cstr(TEXT);
    u64 offsets[TEXT_CAP];
    u64 count = 0;
    u64 offset = 0;
    while (offset < text.len) {
        offsets[count] = offset;
        count += 1U;
        offset = grapheme_next_break(text, offset);
    }
    for (u64 step = 1U; step <= 3U; step += 1U) {
        Fx together = { 0 };
        Fx single = { 0 };
        fx_init(&together, TEXT);
        fx_init(&single, TEXT);
        together.ws->options.expandtab = true;
        single.ws->options.expandtab = true;
        Selection cursors[TEXT_CAP];
        u64 chosen = 0;
        for (u64 index = 0; index < count; index += step) {
            cursors[chosen] = fwd(offsets[index], offsets[index] + 1U);
            chosen += 1U;
        }
        fx_set(&together, cursors, chosen, 0);
        keys(&together, "i<Tab><Esc>");
        for (u64 index = chosen; index > 0; index -= 1U) {
            tab_at(&single, cursors[index - 1U].anchor);
        }
        u8 expected[TEXT_CAP * 8U] = { 0 };
        u64 length = buffer_total_bytes(fx_buf(&single));
        TEST_ASSERT(length < sizeof(expected));
        TEST_ASSERT(buffer_read(fx_buf(&single), 0, length, expected) == STATUS_OK);
        FX_TEXT(&together, reinterpret_cast(const char*, expected));
        fx_destroy(&single);
        fx_destroy(&together);
    }
}

typedef struct {
    const char* text;
    u64 inside;
    const char* expected;
} InsideCase;

/**
 * verify tab with a cursor inside a grapheme, between cr and lf or before a combining mark,
 * alone and after another cursor on the same line. the whole cluster counts toward the column.
 */
static void test_tab_inside_grapheme(void) {
    static const InsideCase cases[] = {
        { "ab\r\ncd\n", 3, "ab\r \ncd\n" },
        { "abe\xCC\x81z\n", 3, "abe \xCC\x81z\n" },
    };
    for (u64 index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1U) {
        InsideCase item = cases[index];
        Fx fx = { 0 };
        fx_init(&fx, item.text);
        fx.ws->options.expandtab = true;
        fx_view(&fx)->cfg.tabstop = 4;
        tab_at(&fx, item.inside);
        FX_TEXT(&fx, item.expected);
        fx_destroy(&fx);

        fx_init(&fx, item.text);
        fx.ws->options.expandtab = true;
        fx_view(&fx)->cfg.tabstop = 4;
        FX_SET(&fx, 0, fwd(0, 1), fwd(item.inside, item.inside + 1U));
        keys(&fx, "i<Tab><Esc>");
        u8 expected[TEXT_CAP] = { ' ', ' ', ' ', ' ' };
        ByteSlice after = slice_from_cstr(item.expected);
        core_memcpy(expected + 4, after.ptr, after.len);
        FX_TEXT(&fx, reinterpret_cast(const char*, expected));
        fx_destroy(&fx);
    }
}

/**
 * verify tab at many cursors on one very long line. measuring every column from the line start
 * reads about ten billion characters here and cannot finish within the test timeout.
 */
static void test_tab_long_line(void) {
    u8* line = nullptr;
    TEST_ASSERT(allocator_array(test_allocator(), u8, LONG_LINE_BYTES + 1U, &line) == STATUS_OK);
    core_memset(line, 'a', LONG_LINE_BYTES);
    line[LONG_LINE_BYTES] = 0;
    Fx fx = { 0 };
    fx_init(&fx, "");
    BufferApplySpec fill = { .text = slice_from_parts(line, LONG_LINE_BYTES) };
    TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    fx.ws->options.expandtab = true;
    sel_set_clear(fx_view(&fx)->sel);
    u64 cursors = LONG_LINE_BYTES / LONG_LINE_STRIDE;
    for (u64 index = 0; index < cursors; index += 1U) {
        u64 at = index * LONG_LINE_STRIDE;
        TEST_ASSERT(sel_set_push(fx_view(&fx)->sel, fwd(at, at + 1U)) == STATUS_OK);
    }
    TEST_ASSERT(sel_set_normalize(fx_view(&fx)->sel) == STATUS_OK);
    TEST_ASSERT(goal_cols_reset(&fx_view(&fx)->goals, cursors) == STATUS_OK);

    keys(&fx, "i<Tab>");
    u64 width = buffer_total_bytes(fx_buf(&fx)) - LONG_LINE_BYTES;
    TEST_ASSERT(width >= cursors && width <= cursors * 8U);

    fx_destroy(&fx);
    allocator_free(test_allocator(), line, LONG_LINE_BYTES + 1U);
}

/**
 * run all insert-mode tab tests.
 *
 * @return zero on success
 */
int main(void) {
    static const TestCase cases[] = {
        { "tab_matches_one_cursor_at_a_time", test_tab_parity },
        { "tab_inside_a_grapheme", test_tab_inside_grapheme },
        { "tab_on_one_long_line_cost", test_tab_long_line },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
