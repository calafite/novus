/*
 * author: Walter Linhares
 * created: 2026-10-18
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "selection/selection.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "workspace_internal.h"
#include "test_harness.h"

static constexpr u32 TYPING_OOM_ROUNDS = 300U;
static constexpr u64 TYPING_OOM_LINES = 3000U;
static constexpr u64 TYPING_OOM_CURSORS = 40U;
static constexpr u64 TYPING_OOM_STRIDE = 100U;
static constexpr u32 TYPING_OOM_POINTS = 50U;

/** checks insert entry points, mode changes, and cursor placement. */
static void test_insert_entry_points(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello world");
    keys(&fx, "iX");
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    FX_TEXT(&fx, "Xhello world");
    FX_SELS(&fx, bwd(1, 2));
    keys(&fx, "Y");
    FX_TEXT(&fx, "XYhello world");
    FX_SELS(&fx, bwd(2, 3));
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fx, bwd(2, 3));
    fx_destroy(&fx);

    fx_init(&fx, "hello world");
    keys(&fx, "wiX<Esc>");
    FX_TEXT(&fx, "Xhello world");
    FX_SELS(&fx, bwd(1, 7));
    fx_destroy(&fx);

    fx_init(&fx, "hello world");
    keys(&fx, "waX");
    FX_TEXT(&fx, "hello Xworld");
    FX_SELS(&fx, fwd(7, 7));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(6, 7));
    fx_destroy(&fx);

    fx_init(&fx, "  hello\nworld");
    keys(&fx, "lllIX");
    FX_TEXT(&fx, "  Xhello\nworld");
    keys(&fx, "<Esc>jAZ");
    FX_TEXT(&fx, "  Xhello\nworldZ");
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(14, 15));
    fx_destroy(&fx);

    fx_init(&fx, "ab\ncd");
    keys(&fx, "oX<Esc>");
    FX_TEXT(&fx, "ab\nX\ncd");
    FX_SELS(&fx, fwd(3, 4));
    keys(&fx, "OY<Esc>");
    FX_TEXT(&fx, "ab\nY\nX\ncd");
    FX_SELS(&fx, fwd(3, 4));
    keys(&fx, "ggo<Esc>");
    FX_TEXT(&fx, "ab\n\nY\nX\ncd");
    FX_SELS(&fx, fwd(3, 4));
    fx_destroy(&fx);
}

/** checks open-line behavior at boundaries and with multiple cursors. */
static void test_open_lines(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\ncd");
    keys(&fx, "jo");
    FX_TEXT(&fx, "ab\ncd\n");
    FX_SELS(&fx, fwd(6, 6));
    keys(&fx, "<Esc>");
    FX_SELS(&fx, fwd(6, 6));
    fx_destroy(&fx);

    fx_init(&fx, "ab\ncd");
    keys(&fx, "O");
    FX_TEXT(&fx, "\nab\ncd");
    FX_SELS(&fx, fwd(0, 0));
    fx_destroy(&fx);

    fx_init(&fx, "x\ny");
    keys(&fx, "xo");
    FX_TEXT(&fx, "x\n\ny");
    FX_SELS(&fx, fwd(2, 2));
    fx_destroy(&fx);

    fx_init(&fx, "a\r\nb\r\n");
    keys(&fx, "oZ");
    FX_TEXT(&fx, "a\r\nZ\r\nb\r\n");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "x");
    FX_SET(&fx, 0, fwd(0, 1), bwd(2, 3));
    keys(&fx, "o<Esc>");
    FX_TEXT(&fx, "a\n\nb\n\nc");
    fx_destroy(&fx);

    fx_init(&fx, "a b\nc");
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3));
    keys(&fx, "oX<Esc>");
    FX_TEXT(&fx, "a b\nX\nc");
    FX_SELS(&fx, fwd(4, 5));
    fx_destroy(&fx);
}

/** checks insert, append, open, change, and undo across cursors. */
static void test_multi_insert(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCiX");
    FX_TEXT(&fx, "Xa\nXb\nXc");
    FX_SELS(&fx, bwd(1, 2), bwd(4, 5), bwd(7, 8));
    keys(&fx, "<Esc>aY<Esc>");
    FX_TEXT(&fx, "XaY\nXbY\nXcY");
    FX_SELS(&fx, fwd(2, 3), fwd(6, 7), fwd(10, 11));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 2);
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCoX<Esc>");
    FX_TEXT(&fx, "a\nX\nb\nX\nc\nX");
    FX_SELS(&fx, fwd(2, 3), fwd(6, 7), fwd(10, 11));
    fx_destroy(&fx);

    fx_init(&fx, "ab\ncd\nef");
    keys(&fx, "CCA!<Esc>");
    FX_TEXT(&fx, "ab!\ncd!\nef!");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCcQ<Esc>");
    FX_TEXT(&fx, "Q\nQ\nQ");
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(4, 5));
    keys(&fx, "u");
    FX_TEXT(&fx, "a\nb\nc");
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(4, 5));
    fx_destroy(&fx);
}

/** checks enter, tab, backspace, delete, and grapheme editing. */
static void test_editing_keys(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab");
    keys(&fx, "A<CR>x<Tab>y");
    FX_TEXT(&fx, "ab\nx   y");
    keys(&fx, "<BS><BS>");
    FX_TEXT(&fx, "ab\nx  ");
    keys(&fx, "<Del>");
    FX_TEXT(&fx, "ab\nx  ");
    keys(&fx, "<Left><Del>");
    FX_TEXT(&fx, "ab\nx ");
    keys(&fx, "<BS><BS><BS>");
    FX_TEXT(&fx, "ab");
    fx_destroy(&fx);

    fx_init(&fx, "abc");
    fx.ws->options.expandtab = false;
    keys(&fx, "i<Tab>");
    FX_TEXT(&fx, "\tabc");
    fx_destroy(&fx);

    fx_init(&fx, "e\xCC\x81z");
    keys(&fx, "aX<Left><Left>");
    keys(&fx, "<Del>");
    FX_TEXT(&fx, "Xz");
    fx_destroy(&fx);

    fx_init(&fx, "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9z");
    keys(&fx, "a<BS>");
    FX_TEXT(&fx, "z");
    fx_destroy(&fx);
}

/** checks backspace and delete behavior across multiple cursors. */
static void test_multi_delete(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc\ndef\nghi");
    keys(&fx, "llCCa");
    FX_SELS(&fx, fwd(3, 3), fwd(7, 7), fwd(11, 11));
    keys(&fx, "<BS>");
    FX_TEXT(&fx, "ab\nde\ngh");
    FX_SELS(&fx, fwd(2, 2), fwd(5, 5), fwd(8, 8));
    keys(&fx, "<Left><Del>");
    FX_TEXT(&fx, "a\nd\ng");
    fx_destroy(&fx);

    fx_init(&fx, "ab");
    FX_SET(&fx, 0, fwd(0, 1), fwd(1, 2));
    keys(&fx, "i<BS><BS>");
    FX_TEXT(&fx, "b");
    keys(&fx, "<Del>");
    FX_TEXT(&fx, "");
    fx_destroy(&fx);
}

/** checks tab alignment uses each cursor's visual column. */
static void test_tab_alignment(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a\nabc\nabcde");
    keys(&fx, "CCA<Tab>");
    FX_TEXT(&fx, "a   \nabc \nabcde   ");
    fx_destroy(&fx);
}

/** checks bracketed paste at each cursor and its undo group. */
static void test_multi_paste(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCi");
    fx_paste(&fx, "xy\nz");
    FX_TEXT(&fx, "xy\nza\nxy\nzb\nxy\nzc");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "<Esc>");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 1U);
    keys(&fx, "u");
    FX_TEXT(&fx, "a\nb\nc");
    fx_destroy(&fx);

    fx_init(&fx, "abc");
    keys(&fx, "a");
    fx_paste(&fx, "");
    FX_TEXT(&fx, "abc");
    fx_destroy(&fx);
}

/** checks an insert session commits as one undo group. */
static void test_insert_group(void) {
    Fx fx = { 0 };
    fx_init(&fx, "base");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "ihello");
    TEST_ASSERT(fx_slot(&fx)->group_open);
    TEST_ASSERT(ws_focused_dirty(fx.ws));
    keys(&fx, "<CR>world<BS>");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups);
    keys(&fx, "<Esc>");
    TEST_ASSERT(!fx_slot(&fx)->group_open);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 1U);
    FX_TEXT(&fx, "hello\nworlbase");
    keys(&fx, "u");
    FX_TEXT(&fx, "base");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "U");
    FX_TEXT(&fx, "hello\nworlbase");
    fx_destroy(&fx);
}

/** checks empty insert and append sessions leave no undo group. */
static void test_empty_group(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "l");
    keys(&fx, "i<Esc>");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups);
    FX_SELS(&fx, bwd(1, 2));
    TEST_ASSERT(!ws_focused_dirty(fx.ws));
    keys(&fx, "a<Esc>");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups);
    fx_destroy(&fx);
}

/** checks idle timeout commits a group and later edits restart it. */
static void test_idle_groups(void) {
    Fx fx = { 0 };
    fx_init(&fx, "x");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    TEST_ASSERT(editor_idle_timeout_ms(fx.ws, fx.now) == -1);
    keys(&fx, "iab");
    TEST_ASSERT(editor_idle_timeout_ms(fx.ws, fx.now) == 1000);
    TEST_ASSERT(editor_idle_timeout_ms(fx.ws, fx.now + 400U * 1000000ULL) == 600);
    TEST_ASSERT(editor_tick(fx.ws, fx.now + 999U * 1000000ULL) == STATUS_OK);
    TEST_ASSERT(fx_slot(&fx)->group_open);
    TEST_ASSERT(editor_tick(fx.ws, fx.now + FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(!fx_slot(&fx)->group_open);
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 1U);
    TEST_ASSERT(editor_idle_timeout_ms(fx.ws, fx.now + 5U * FX_SECOND_NS) == -1);

    fx.now += 5U * FX_SECOND_NS;
    keys(&fx, "cd");
    TEST_ASSERT(fx_slot(&fx)->group_open);
    TEST_ASSERT(editor_tick(fx.ws, fx.now + 2U * FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 2U);
    keys(&fx, "<Esc>");
    FX_TEXT(&fx, "abcdx");
    keys(&fx, "u");
    FX_TEXT(&fx, "abx");
    keys(&fx, "u");
    FX_TEXT(&fx, "x");
    fx_destroy(&fx);
}

/** checks ticks in normal mode do not create insert state. */
static void test_normal_tick(void) {
    Fx fx = { 0 };
    fx_init(&fx, "x");
    TEST_ASSERT(editor_tick(fx.ws, fx.now + 10U * FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(editor_idle_timeout_ms(fx.ws, fx.now) == -1);
    fx_destroy(&fx);
}

/** checks cursor movement splits insert undo groups. */
static void test_cursor_groups(void) {
    Fx fx = { 0 };
    fx_init(&fx, "base");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "iab<Right>cd<Esc>");
    FX_TEXT(&fx, "abbcdase");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 2U);
    keys(&fx, "u");
    FX_TEXT(&fx, "abbase");
    keys(&fx, "u");
    FX_TEXT(&fx, "base");
    fx_destroy(&fx);
}

/** checks vertical, home, and end keys while inserting. */
static void test_insert_motion(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\ncd");
    keys(&fx, "AX<Down>Y");
    FX_TEXT(&fx, "abX\ncdY");
    fx_destroy(&fx);

    fx_init(&fx, "abc\nd");
    keys(&fx, "A<Home>Z<End>W<Up><Down>Q");
    FX_TEXT(&fx, "ZabcW\ndQ");
    fx_destroy(&fx);

    fx_init(&fx, "abcdef\nx\nabcdef");
    keys(&fx, "llIl<Down><Down>Q");
    FX_TEXT(&fx, "labcdef\nx\naQbcdef");
    fx_destroy(&fx);
}

/** checks control, alt, invalid, and special input is ignored. */
static void test_insert_chords(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    keys(&fx, "i");
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'x');
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_ALT, 'x');
    fx_key(&fx, KEY_CODEPOINT, 0, 0x07);
    fx_key(&fx, KEY_CODEPOINT, 0, 0xD800);
    fx_key(&fx, KEY_INSERT, 0, 0);
    FX_TEXT(&fx, "abc");
    keys(&fx, "\xC3\xA9");
    FX_TEXT(
        &fx, "\xC3\xA9"
             "abc"
    );
    fx_destroy(&fx);
}

/** checks insert from selection mode returns to normal mode. */
static void test_select_insert(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello");
    keys(&fx, "vlliX<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_TEXT(&fx, "Xhello");
    fx_destroy(&fx);
}

/** requires every cursor to stand at the end of a line. */
static void expect_line_ends(Fx* fx) {
    const SelectionSet* set = fx_view(fx)->sel;
    TEST_ASSERT(sel_set_count(set) == TYPING_OOM_CURSORS);
    for (u64 index = 0U; index < TYPING_OOM_CURSORS; index += 1U) {
        u8 next = 0U;
        const u64 head = sel_set_items(set)[index].head;
        TEST_ASSERT(buffer_read(fx_buf(fx), head, 1U, &next) == STATUS_OK);
        TEST_ASSERT(next == '\n');
    }
}

/** checks typing and deleting at several cursors keeps each on its line when memory runs out. */
static void test_typing_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = FX_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, spec, &fx.ws) == STATUS_OK);
    fx.ws->options.auto_completion = false;
    for (u64 line = 0U; line < TYPING_OOM_LINES; line += 1U) {
        const BufferApplySpec fill = { .text = SLICE_LIT("a\n") };
        TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    }
    const u64 total = buffer_total_bytes(fx_buf(&fx));
    SelectionSet* set = fx_view(&fx)->sel;
    TEST_ASSERT(sel_set_assign_single(set, fwd(0U, 1U)) == STATUS_OK);
    for (u64 index = 1U; index < TYPING_OOM_CURSORS; index += 1U) {
        const u64 start = index * TYPING_OOM_STRIDE;
        TEST_ASSERT(sel_set_push(set, fwd(start, start + 1U)) == STATUS_OK);
    }
    TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
    keys(&fx, "A");

    u32 failed = 0U;
    for (u32 round = 0U; round < TYPING_OOM_ROUNDS; round += 1U) {
        keys(&fx, "<Left><Right>");
        InputEvent event = {
            .kind = INPUT_EVENT_KEY,
            .as.key = { .code = KEY_CODEPOINT, .codepoint = 'x' },
        };
        if (round % 4U == 3U) {
            event.as.key = (InputKeyEvent){ .code = KEY_BACKSPACE };
        }
        ExecStatus status = STATUS_ERR_OOM;
        for (u64 point = 0U; status != STATUS_OK; point += 1U) {
            TEST_ASSERT(point < TYPING_OOM_POINTS);
            fault_allocator_arm(&fault, point);
            status = editor_handle_event(fx.ws, &event, fx.now, fx.frame);
            fault_allocator_disarm(&fault);
            failed += status != STATUS_OK;
            expect_line_ends(&fx);
        }
    }
    TEST_ASSERT(failed > 0U);
    keys(&fx, "<Esc>300u");
    TEST_ASSERT(buffer_total_bytes(fx_buf(&fx)) == total);
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/** checks undo and redo restore multiple selection ranges. */
static void test_insert_undo(void) {
    Fx fx = { 0 };
    fx_init(&fx, "one two three");
    FX_SET(&fx, 1, fwd(0, 3), bwd(4, 7), fwd(8, 13));
    keys(&fx, "cX<Esc>");
    FX_TEXT(&fx, "X X X");
    keys(&fx, "u");
    FX_TEXT(&fx, "one two three");
    FX_SELS(&fx, fwd(0, 3), bwd(4, 7), fwd(8, 13));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    keys(&fx, "U");
    FX_TEXT(&fx, "X X X");
    FX_SELS(&fx, fwd(0, 1), fwd(2, 3), fwd(4, 5));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    fx_destroy(&fx);
}

/** runs every registered insert conformance case. */
int main(void) {
    static const TestCase cases[] = {
        { "insert_entry_points", test_insert_entry_points },
        { "open_line_edge_cases", test_open_lines },
        { "multi_cursor_insert", test_multi_insert },
        { "editing_keys", test_editing_keys },
        { "multi_cursor_backspace_and_delete", test_multi_delete },
        { "tab_aligns_each_cursor", test_tab_alignment },
        { "bracketed_paste_at_every_cursor", test_multi_paste },
        { "insert_session_is_one_undo_group", test_insert_group },
        { "empty_insert_session_leaves_no_group", test_empty_group },
        { "idle_timeout_commits_and_restarts_group", test_idle_groups },
        { "tick_ignores_normal_mode", test_normal_tick },
        { "cursor_movement_splits_groups", test_cursor_groups },
        { "insert_vertical_and_line_keys", test_insert_motion },
        { "insert_ignores_control_and_alt_chords", test_insert_chords },
        { "insert_from_select_returns_to_normal", test_select_insert },
        { "typing_oom", test_typing_oom },
        { "insert_undo_restores_multi_selections", test_insert_undo },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
