/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "editor/editor.h"
#include "editor/keyhelp.h"
#include "editor/keymap.h"
#include "editor/picker.h"
#include "workspace_internal.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <string.h>

static bool label_has(const Fx* fx, uint32_t match, const char* needle) {
    const PickerState* p = &fx->ws->picker;
    const PickerItem* item = picker_item_at(p, picker_match_at(p, match)->item_idx);
    ByteSlice label =
        slice_from_parts(byte_buffer_data(p->strings) + item->label_off, item->label_len);
    for (uint64_t i = 0; i + strlen(needle) <= label.len; i += 1U) {
        if (memcmp(label.ptr + i, needle, strlen(needle)) == 0) {
            return true;
        }
    }
    return false;
}

static bool any_label_has(const Fx* fx, const char* needle) {
    for (uint32_t i = 0; i < picker_match_count(&fx->ws->picker); i += 1U) {
        if (label_has(fx, i, needle)) {
            return true;
        }
    }
    return false;
}

static void test_every_action_has_a_description(void) {
    for (uint32_t i = 0; i < keymap_table_count(); i += 1U) {
        Action a = keymap_table_at(i);
        TEST_ASSERT(keymap_action_name(a).len > 0);
        TEST_ASSERT(keymap_action_desc(a).len >= 8);
    }
}

static void test_screen_lists_groups_and_ex_commands(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    keys(&fx, ":?<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_KEYHELP);
    TEST_ASSERT(any_label_has(&fx, "Normal"));
    TEST_ASSERT(any_label_has(&fx, "Insert"));
    TEST_ASSERT(any_label_has(&fx, "Goto"));
    TEST_ASSERT(any_label_has(&fx, "Match"));
    TEST_ASSERT(any_label_has(&fx, "Space"));
    TEST_ASSERT(any_label_has(&fx, "Window"));
    TEST_ASSERT(any_label_has(&fx, "Next"));
    TEST_ASSERT(any_label_has(&fx, "Prev"));
    TEST_ASSERT(any_label_has(&fx, "Tree"));
    TEST_ASSERT(any_label_has(&fx, "move_left"));
    TEST_ASSERT(any_label_has(&fx, "alias :bdelete"));
    TEST_ASSERT(any_label_has(&fx, ":wq"));
    TEST_ASSERT(any_label_has(&fx, "Format the buffer"));
    TEST_ASSERT(any_label_has(&fx, "Ctrl-k"));
    TEST_ASSERT(any_label_has(&fx, "Space K"));
    TEST_ASSERT(any_label_has(&fx, "] b"));
    TEST_ASSERT(any_label_has(&fx, "[ b"));
    fx_render(&fx);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

static void test_user_remaps_show_up(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    keys(&fx, ":map normal Q move_down<CR>");
    keys(&fx, ":map normal W :set nowrap<CR>");
    keys(&fx, ":?<CR>");
    keys(&fx, "Q  move_down");
    TEST_ASSERT(picker_match_count(&fx.ws->picker) >= 1U);
    TEST_ASSERT(label_has(&fx, 0, "Normal"));
    TEST_ASSERT(label_has(&fx, 0, "Q"));
    keys(&fx, "<Esc>:?<CR>");
    keys(&fx, ":set nowrap");
    TEST_ASSERT(any_label_has(&fx, ":set nowrap"));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_filter_narrows_and_enter_runs_action(void) {
    Fx fx = { 0 };
    fx_init(&fx, "one two\nthree\n");
    FX_SET(&fx, 0, sel_point(0));
    keys(&fx, ":?<CR>");
    uint32_t all = picker_match_count(&fx.ws->picker);
    keys(&fx, "select_all");
    TEST_ASSERT(picker_match_count(&fx.ws->picker) < all);
    TEST_ASSERT(label_has(&fx, 0, "select_all"));
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fx, fwd(0, 14));
    fx_destroy(&fx);
}

static void test_enter_on_ex_command_prefills_the_prompt(void) {
    Fx fx = { 0 };
    fx_init(&fx, "x\n");
    keys(&fx, ":?<CR>");
    keys(&fx, "Ex  :theme");
    TEST_ASSERT(picker_match_count(&fx.ws->picker) >= 1U);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) == strlen("theme"));
    TEST_ASSERT(memcmp(byte_buffer_data(fx.ws->prompt.text), "theme", 5) == 0);
    keys(&fx, "<Esc><Esc>");
    fx_destroy(&fx);
}

static void test_enter_on_command_binding_runs_it(void) {
    Fx fx = { 0 };
    fx_init(&fx, "x\n");
    keys(&fx, ":map normal W :set nowrap<CR>");
    keys(&fx, ":?<CR>");
    keys(&fx, "Normal  W");
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!fx.ws->options.layout.wrap);
    fx_destroy(&fx);
}

static void test_tree_rows_only_close_the_screen(void) {
    Fx fx = { 0 };
    fx_init(&fx, "x\n");
    keys(&fx, ":?<CR>");
    keys(&fx, "Tree  Rescan");
    TEST_ASSERT(picker_match_count(&fx.ws->picker) == 1U);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

static void test_pending_action_waits_for_its_key(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc abc\n");
    keys(&fx, ":?<CR>");
    keys(&fx, "find_next");
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx.ws->modal.pending != PENDING_NONE);
    keys(&fx, "c");
    FX_SELS(&fx, fwd(0, 3));
    fx_destroy(&fx);
}

int main(void) {
    const TestCase cases[] = {
        { "action_descriptions", test_every_action_has_a_description },
        { "screen_groups", test_screen_lists_groups_and_ex_commands },
        { "user_remaps", test_user_remaps_show_up },
        { "filter_and_run", test_filter_narrows_and_enter_runs_action },
        { "ex_prefill", test_enter_on_ex_command_prefills_the_prompt },
        { "command_binding", test_enter_on_command_binding_runs_it },
        { "tree_rows", test_tree_rows_only_close_the_screen },
        { "pending_action", test_pending_action_waits_for_its_key },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
