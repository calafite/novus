/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-29
 */
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "keyhelp.h"
#include "keymap.h"
#include "picker.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <string.h>

/**
 * check whether a picker match label contains needle as a contiguous substring.
 *
 * @param fixture active editor test fixture
 * @param match match index in the active picker
 * @param needle null-terminated substring to locate
 * @return true when needle appears inside the match label
 */
static bool label_has(const Fx* fixture, u32 match, const char* needle) {
    const PickerState* picker = &fixture->ws->picker;
    const PickerItem* item = picker_item_at(picker, picker_match_at(picker, match)->item_idx);
    ByteSlice label =
        slice_from_parts(byte_buffer_data(picker->strings) + item->label_off, item->label_len);
    for (u64 index = 0; index + strlen(needle) <= label.len; index += 1U) {
        if (memcmp(label.ptr + index, needle, strlen(needle)) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * check whether any current picker match label contains needle.
 *
 * @param fixture active editor test fixture
 * @param needle null-terminated substring to locate
 * @return true when at least one match label contains needle
 */
static bool any_label_has(const Fx* fixture, const char* needle) {
    for (u32 index = 0; index < picker_match_count(&fixture->ws->picker); index += 1U) {
        if (label_has(fixture, index, needle)) {
            return true;
        }
    }
    return false;
}

/**
 * verify that every registered keymap action has a name and non-trivial description.
 */
static void test_action_descriptions(void) {
    for (u32 index = 0; index < keymap_table_count(); index += 1U) {
        Action action = keymap_table_at(index);
        TEST_ASSERT(keymap_action_name(action).len > 0);
        TEST_ASSERT(keymap_action_desc(action).len >= 8);
    }
}

/**
 * verify that the keyhelp picker lists all groups, actions, aliases, and ex commands.
 */
static void test_screen_groups(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "hello\n");
    keys(&fixture, ":?<CR>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fixture.ws->picker.kind == PICKER_KEYHELP);
    TEST_ASSERT(any_label_has(&fixture, "Normal"));
    TEST_ASSERT(any_label_has(&fixture, "Insert"));
    TEST_ASSERT(any_label_has(&fixture, "Goto"));
    TEST_ASSERT(any_label_has(&fixture, "Match"));
    TEST_ASSERT(any_label_has(&fixture, "Space"));
    TEST_ASSERT(any_label_has(&fixture, "Window"));
    TEST_ASSERT(any_label_has(&fixture, "Next"));
    TEST_ASSERT(any_label_has(&fixture, "Prev"));
    TEST_ASSERT(any_label_has(&fixture, "Tree"));
    TEST_ASSERT(any_label_has(&fixture, "move_left"));
    TEST_ASSERT(any_label_has(&fixture, "alias :bdelete"));
    TEST_ASSERT(any_label_has(&fixture, ":wq"));
    TEST_ASSERT(any_label_has(&fixture, "Format the buffer"));
    TEST_ASSERT(any_label_has(&fixture, "Ctrl-k"));
    TEST_ASSERT(any_label_has(&fixture, "Space K"));
    TEST_ASSERT(any_label_has(&fixture, "] b"));
    TEST_ASSERT(any_label_has(&fixture, "[ b"));
    fx_render(&fixture);
    keys(&fixture, "<Esc>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fixture);
}

/**
 * verify that user-defined action and command remaps appear in the keyhelp picker.
 */
static void test_user_remaps(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "hello\n");
    keys(&fixture, ":map normal Q move_down<CR>");
    keys(&fixture, ":map normal W :set nowrap<CR>");
    keys(&fixture, ":?<CR>");
    keys(&fixture, "Q  move_down");
    TEST_ASSERT(picker_match_count(&fixture.ws->picker) >= 1U);
    TEST_ASSERT(label_has(&fixture, 0, "Normal"));
    TEST_ASSERT(label_has(&fixture, 0, "Q"));
    keys(&fixture, "<Esc>:?<CR>");
    keys(&fixture, ":set nowrap");
    TEST_ASSERT(any_label_has(&fixture, ":set nowrap"));
    keys(&fixture, "<Esc>");
    fx_destroy(&fixture);
}

/**
 * verify that typing filters keyhelp matches and enter executes the selected action.
 */
static void test_filter_and_run(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "one two\nthree\n");
    FX_SET(&fixture, 0, sel_point(0));
    keys(&fixture, ":?<CR>");
    u32 all = picker_match_count(&fixture.ws->picker);
    keys(&fixture, "select_all");
    TEST_ASSERT(picker_match_count(&fixture.ws->picker) < all);
    TEST_ASSERT(label_has(&fixture, 0, "select_all"));
    keys(&fixture, "<CR>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fixture, fwd(0, 14));
    fx_destroy(&fixture);
}

/**
 * verify that selecting an ex command entry prefills the command prompt.
 */
static void test_ex_prefill(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "x\n");
    keys(&fixture, ":?<CR>");
    keys(&fixture, "Ex  :theme");
    TEST_ASSERT(picker_match_count(&fixture.ws->picker) >= 1U);
    keys(&fixture, "<CR>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(byte_buffer_length(fixture.ws->prompt.text) == strlen("theme"));
    TEST_ASSERT(memcmp(byte_buffer_data(fixture.ws->prompt.text), "theme", 5) == 0);
    keys(&fixture, "<Esc><Esc>");
    fx_destroy(&fixture);
}

/**
 * verify that selecting a command binding entry executes the bound ex command.
 */
static void test_command_binding(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "x\n");
    keys(&fixture, ":map normal W :set nowrap<CR>");
    keys(&fixture, ":?<CR>");
    keys(&fixture, "Normal  W");
    keys(&fixture, "<CR>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!fixture.ws->options.layout.wrap);
    fx_destroy(&fixture);
}

/**
 * verify that selecting a tree help row closes the keyhelp picker cleanly.
 */
static void test_tree_rows(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "x\n");
    keys(&fixture, ":?<CR>");
    keys(&fixture, "Tree  Rescan");
    TEST_ASSERT(picker_match_count(&fixture.ws->picker) == 1U);
    keys(&fixture, "<CR>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fixture);
}

/**
 * verify that selecting a pending action waits for its follow-up key input.
 */
static void test_pending_action(void) {
    Fx fixture = { 0 };
    fx_init(&fixture, "abc abc\n");
    keys(&fixture, ":?<CR>");
    keys(&fixture, "find_next");
    keys(&fixture, "<CR>");
    TEST_ASSERT(fixture.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fixture.ws->modal.pending != PENDING_NONE);
    keys(&fixture, "c");
    FX_SELS(&fixture, fwd(0, 3));
    fx_destroy(&fixture);
}

/**
 * run all keyhelp unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "action_descriptions", test_action_descriptions },
        { "screen_groups", test_screen_groups },
        { "user_remaps", test_user_remaps },
        { "filter_and_run", test_filter_and_run },
        { "ex_prefill", test_ex_prefill },
        { "command_binding", test_command_binding },
        { "tree_rows", test_tree_rows },
        { "pending_action", test_pending_action },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
