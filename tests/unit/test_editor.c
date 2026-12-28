/*
 * author: Walter Linhares
 * created: 2026-10-18
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/keymap.h"
#include "editor/registers.h"
#include "selection/selection.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <string.h>

static void test_hjkl_and_arrows(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc\ndef\nghi");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "l");
    FX_SELS(&fx, fwd(1, 2));
    keys(&fx, "j");
    FX_SELS(&fx, fwd(5, 6));
    keys(&fx, "h");
    FX_SELS(&fx, fwd(4, 5));
    keys(&fx, "k");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "<Right><Down><Left><Up>");
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

static void test_goal_column_survives_vertical_runs(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abcdef\nx\nabcdef");
    keys(&fx, "lllljj");
    FX_SELS(&fx, fwd(13, 14));
    keys(&fx, "kk");
    FX_SELS(&fx, fwd(4, 5));
    fx_destroy(&fx);
}

static void test_word_motions(void) {
    Fx fx = { 0 };
    fx_init(&fx, "foo bar.baz qux");
    keys(&fx, "w");
    FX_SELS(&fx, fwd(0, 4));
    keys(&fx, "e");
    FX_SELS(&fx, fwd(3, 7));
    keys(&fx, "b");
    FX_SELS(&fx, fwd(7, 4));
    keys(&fx, "W");
    FX_SELS(&fx, fwd(4, 12));
    keys(&fx, "E");
    FX_SELS(&fx, fwd(11, 15));
    keys(&fx, "B");
    FX_SELS(&fx, fwd(15, 12));
    fx_destroy(&fx);
}

static void test_find_and_till(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a,b,c,d");
    keys(&fx, "f,");
    FX_SELS(&fx, fwd(0, 2));
    keys(&fx, "t,");
    FX_SELS(&fx, fwd(1, 3));
    keys(&fx, "F,");
    FX_SELS(&fx, bwd(1, 3));
    keys(&fx, "T,");
    FX_SELS(&fx, bwd(1, 3));
    fx_destroy(&fx);

    fx_init(&fx, "a,b,c,d");
    keys(&fx, "2f,");
    FX_SELS(&fx, fwd(0, 4));
    keys(&fx, "fz");
    FX_SELS(&fx, fwd(0, 4));
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    fx_destroy(&fx);
}

static void test_find_pending_state_and_escape(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a,b,c");
    keys(&fx, "f");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_FIND_NEXT);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    keys(&fx, "t");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_TILL_NEXT);
    fx_key(&fx, KEY_LEFT, 0, 0);
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

static void test_counts(void) {
    Fx fx = { 0 };
    fx_init(&fx, "0123456789abcdef\nline two\nline three\nline four");
    keys(&fx, "3l");
    FX_SELS(&fx, fwd(3, 4));
    keys(&fx, "10l");
    FX_SELS(&fx, fwd(13, 14));
    keys(&fx, "0");
    FX_SELS(&fx, fwd(13, 14));
    TEST_ASSERT(fx.ws->modal.count == 0);
    keys(&fx, "2");
    TEST_ASSERT(fx.ws->modal.count == 2);
    keys(&fx, "0");
    TEST_ASSERT(fx.ws->modal.count == 20);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.count == 0);
    keys(&fx, "2j");
    FX_SELS(&fx, fwd(35, 36));
    keys(&fx, "2k");
    FX_SELS(&fx, fwd(13, 14));
    keys(&fx, "9999999999l");
    TEST_ASSERT(fx.ws->modal.count == 0);
    fx_destroy(&fx);
}

static void test_goto_prefix(void) {
    Fx fx = { 0 };
    fx_init(&fx, "  one\ntwo three\nfour");
    keys(&fx, "g");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_GOTO);
    keys(&fx, "e");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_SELS(&fx, fwd(16, 17));
    keys(&fx, "gg");
    FX_SELS(&fx, fwd(0, 1));
    keys(&fx, "2gg");
    FX_SELS(&fx, fwd(6, 7));
    keys(&fx, "gl");
    FX_SELS(&fx, fwd(14, 15));
    keys(&fx, "gh");
    FX_SELS(&fx, fwd(6, 7));
    keys(&fx, "ggl");
    keys(&fx, "gs");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "g<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "gz");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_SELS(&fx, fwd(2, 3));
    fx_destroy(&fx);
}

static void test_goto_visual_rows(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "aaaaaaaaaabbbbbbbbbbcc\nxyz", 6, 10);
    keys(&fx, "lllgj");
    FX_SELS(&fx, fwd(13, 14));
    keys(&fx, "gj");
    FX_SELS(&fx, fwd(21, 22));
    keys(&fx, "gj");
    FX_SELS(&fx, fwd(24, 25));
    keys(&fx, "gk");
    FX_SELS(&fx, fwd(21, 22));
    keys(&fx, "2gk");
    FX_SELS(&fx, fwd(1, 2));
    keys(&fx, "vgj");
    FX_SELS(&fx, fwd(1, 12));
    fx_destroy(&fx);
}

static void test_select_mode_extends_and_escapes(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello world");
    keys(&fx, "v");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    keys(&fx, "ll");
    FX_SELS(&fx, fwd(0, 3));
    keys(&fx, "h");
    FX_SELS(&fx, fwd(0, 2));
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fx, fwd(0, 2));
    keys(&fx, "l");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "vv");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    keys(&fx, "vwe");
    FX_SELS(&fx, fwd(2, 11));
    keys(&fx, "d");
    TEST_ASSERT(fx.ws->modal.mode == MODE_SELECT);
    FX_TEXT(&fx, "he");
    fx_destroy(&fx);
}

static void test_select_mode_prefixes_extend(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\ncd\nef");
    keys(&fx, "vge");
    FX_SELS(&fx, fwd(0, 7));
    keys(&fx, "<Esc>gg");
    keys(&fx, "vfb");
    FX_SELS(&fx, fwd(0, 2));
    fx_destroy(&fx);
}

static void test_select_line(void) {
    Fx fx = { 0 };
    fx_init(&fx, "one\ntwo\nthree\nfour");
    keys(&fx, "x");
    FX_SELS(&fx, fwd(0, 4));
    keys(&fx, "x");
    FX_SELS(&fx, fwd(0, 8));
    keys(&fx, "<Esc>");
    keys(&fx, "2x");
    FX_SELS(&fx, fwd(0, 18));
    keys(&fx, "vx");
    FX_SELS(&fx, fwd(0, 18));
    fx_destroy(&fx);
}

static void test_selection_commands(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab cd\nef gh");
    keys(&fx, "%");
    FX_SELS(&fx, fwd(0, 11));
    keys(&fx, ";");
    FX_SELS(&fx, fwd(10, 11));
    fx_destroy(&fx);

    fx_init(&fx, "ab cd\nef gh");
    FX_SET(&fx, 1, fwd(0, 2), fwd(3, 5), fwd(6, 8));
    keys(&fx, ",");
    FX_SELS(&fx, fwd(3, 5));
    keys(&fx, "<A-;>");
    FX_SELS(&fx, bwd(3, 5));
    fx_destroy(&fx);

    fx_init(&fx, "ab\ncd\nef\ngh");
    keys(&fx, "C");
    FX_SELS(&fx, fwd(0, 1), fwd(3, 4));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    keys(&fx, "2C");
    FX_SELS(&fx, fwd(0, 1), fwd(3, 4), fwd(6, 7), fwd(9, 10));
    fx_destroy(&fx);

    fx_init(&fx, "ab\ncd\nef");
    keys(&fx, "jj<A-C>");
    FX_SELS(&fx, fwd(3, 4), fwd(6, 7));
    keys(&fx, "<A-C>");
    FX_SELS(&fx, fwd(0, 1), fwd(3, 4), fwd(6, 7));
    fx_destroy(&fx);
}

static void test_multi_selection_motion(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\ncd\nef");
    keys(&fx, "CCl");
    FX_SELS(&fx, fwd(1, 2), fwd(4, 5), fwd(7, 8));
    keys(&fx, "h");
    FX_SELS(&fx, fwd(0, 1), fwd(3, 4), fwd(6, 7));
    keys(&fx, ",");
    FX_SELS(&fx, fwd(6, 7));
    fx_destroy(&fx);
}

static void test_delete_yank_paste(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello world");
    keys(&fx, "wd");
    FX_TEXT(&fx, "world");
    FX_SELS(&fx, fwd(0, 1));
    TEST_ASSERT(fx_reg_is(&fx, REG_DEFAULT, 0, "hello "));
    keys(&fx, "p");
    FX_TEXT(&fx, "whello orld");
    FX_SELS(&fx, fwd(1, 7));
    keys(&fx, "P");
    FX_TEXT(&fx, "whello hello orld");
    FX_SELS(&fx, fwd(1, 7));
    keys(&fx, "yu");
    FX_TEXT(&fx, "whello orld");
    fx_destroy(&fx);
}

static void test_delete_at_end_and_empty_buffer(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab");
    keys(&fx, "l");
    FX_SELS(&fx, fwd(1, 2));
    keys(&fx, "d");
    FX_TEXT(&fx, "a");
    FX_SELS(&fx, fwd(1, 1));
    keys(&fx, "d");
    FX_TEXT(&fx, "a");
    keys(&fx, "hd");
    FX_TEXT(&fx, "");
    keys(&fx, "p");
    FX_TEXT(&fx, "a");
    fx_destroy(&fx);
}

static void test_named_registers(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab cd ef");
    keys(&fx, "\"ay");
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('a'), 0, "a"));
    TEST_ASSERT(reg_count(&fx.ws->regs, REG_DEFAULT) == 0);
    keys(&fx, "l\"by");
    TEST_ASSERT(fx.ws->modal.reg_char == 0);
    keys(&fx, "\"ap");
    FX_TEXT(&fx, "aba cd ef");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "\"bP");
    FX_TEXT(&fx, "abba cd ef");
    keys(&fx, "p");
    FX_TEXT(&fx, "abba cd ef");
    TEST_ASSERT(fx_message_is(&fx, "register is empty"));
    keys(&fx, "y");
    TEST_ASSERT(fx_reg_is(&fx, REG_DEFAULT, 0, "b"));
    keys(&fx, "p");
    FX_TEXT(&fx, "abbba cd ef");
    fx_destroy(&fx);
}

static void test_register_prefix_state_and_errors(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    keys(&fx, "\"");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_REGISTER);
    keys(&fx, "a");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    TEST_ASSERT(fx.ws->modal.reg_char == 'a');
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.reg_char == 0 && reg_id_eq(fx.ws->modal.reg, REG_DEFAULT));
    keys(&fx, "\"1");
    TEST_ASSERT(fx_message_is(&fx, "invalid register"));
    TEST_ASSERT(fx.ws->modal.reg_char == 0);
    keys(&fx, "\"<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    keys(&fx, "\"\"y");
    TEST_ASSERT(fx_reg_is(&fx, REG_DEFAULT, 0, "a"));
    keys(&fx, "\"al");
    TEST_ASSERT(reg_id_eq(fx.ws->modal.reg, REG_DEFAULT));
    FX_SELS(&fx, fwd(1, 2));
    fx_destroy(&fx);
}

static void test_clipboard_register_and_fallback(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello");
    keys(&fx, "\"+y");
    TEST_ASSERT(slice_eq(ws_output(fx.ws), slice_from_cstr("\x1b]52;c;aA==\x07")));
    TEST_ASSERT(fx_reg_is(&fx, REG_CLIPBOARD, 0, "h"));
    ws_clear_output(fx.ws);
    keys(&fx, "ly");
    TEST_ASSERT(ws_output(fx.ws).len == 0);
    keys(&fx, "\"+p");
    FX_TEXT(&fx, "hehllo");
    keys(&fx, "u");
    fx_destroy(&fx);

    fx_init(&fx, "hello");
    keys(&fx, "y\"+p");
    FX_TEXT(&fx, "hhello");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb");
    keys(&fx, "C\"+y");
    TEST_ASSERT(slice_eq(ws_output(fx.ws), slice_from_cstr("\x1b]52;c;YQpi\x07")));
    fx_destroy(&fx);
}

static void test_multi_selection_paste_distribution(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCy");
    TEST_ASSERT(reg_count(&fx.ws->regs, REG_DEFAULT) == 3);
    keys(&fx, "p");
    FX_TEXT(&fx, "aa\nbb\ncc");
    FX_SELS(&fx, fwd(1, 2), fwd(4, 5), fwd(7, 8));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 2);
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCy,p");
    FX_TEXT(&fx, "a\nb\nca");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc\nd");
    keys(&fx, "CCy");
    FX_SET(&fx, 0, fwd(0, 1), fwd(6, 7));
    keys(&fx, "P");
    FX_TEXT(&fx, "aa\nb\nc\nad");
    FX_SELS(&fx, fwd(0, 1), fwd(7, 8));
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "CCy");
    FX_SET(&fx, 0, fwd(0, 1), fwd(2, 3));
    keys(&fx, "P");
    FX_TEXT(&fx, "aa\nab\nc");
    fx_destroy(&fx);
}

static void test_linewise_paste(void) {
    Fx fx = { 0 };
    fx_init(&fx, "one\ntwo\nthree");
    keys(&fx, "xy");
    keys(&fx, "jjp");
    FX_TEXT(&fx, "one\ntwo\nthree\none");
    FX_SELS(&fx, fwd(13, 17));
    keys(&fx, "P");
    FX_TEXT(&fx, "one\ntwo\none\nthree\none");
    FX_SELS(&fx, fwd(8, 12));
    fx_destroy(&fx);

    fx_init(&fx, "one\ntwo");
    keys(&fx, "xdp");
    FX_TEXT(&fx, "two\none");
    fx_destroy(&fx);

    fx_init(&fx, "one\ntwo");
    keys(&fx, "jxyp");
    FX_TEXT(&fx, "one\ntwotwo");
    fx_destroy(&fx);
}

/*
 * verifies the ex command toggles a line comment on the selected source line.
 * the fixture begins with an unconfigured c language and expects its stock prefix.
 */
static void test_toggle_comment_adds_prefix(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha");
    keys(&fx, ":set syntax c<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha");
    fx_destroy(&fx);
}

/*
 * keeps a blank CRLF line unchanged when toggling its comment state.
 * the raw fixture verifies that buffer line ranges preserve carriage returns.
 */
static void test_toggle_comment_blank_crlf_line(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\r\n\r\n    \r\nbeta");
    keys(&fx, ":set syntax c<CR>");
    FX_SET(&fx, 0, fwd(7, 11));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "alpha\r\n\r\n    \r\nbeta");
    fx_destroy(&fx);
}

/*
 * excludes a line when the selection ends at its first byte.
 * the endpoint is the start of the next logical line.
 */
static void test_toggle_comment_exclusive_next_line(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\nbeta\ngamma");
    keys(&fx, ":set syntax c<CR>");
    FX_SET(&fx, 0, fwd(0, 6));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha\nbeta\ngamma");
    fx_destroy(&fx);
}

/*
 * preserves a bare carriage return as content rather than treating it as a line ending.
 * only a carriage return immediately before line feed is excluded from comment handling.
 */
static void test_toggle_comment_preserves_bare_cr(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\rbeta");
    keys(&fx, ":set syntax c<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha\rbeta");
    fx_destroy(&fx);
}

/*
 * checks overlapping selections, backwards ranges, blank-line skipping, and one-step undo.
 * the two selections touch the same content line but it is edited only once.
 */
static void test_toggle_comment_multiselect_undo(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\n\n beta\ngamma");
    keys(&fx, ":set syntax c<CR>");
    FX_SET(&fx, 0, fwd(0, 13), bwd(12, 7));
    const uint32_t groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha\n\n // beta\ngamma");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 1U);
    keys(&fx, "u");
    FX_TEXT(&fx, "alpha\n\n beta\ngamma");
    keys(&fx, "U");
    FX_TEXT(&fx, "// alpha\n\n // beta\ngamma");
    fx_destroy(&fx);
}

/*
 * checks that custom prefixes override stock syntax and explicit empty prefixes disable it.
 */
static void test_toggle_comment_custom_and_disabled_prefix(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha");
    keys(&fx, ":set syntax c<CR>");
    LangEntry* entry = nullptr;
    TEST_ASSERT(langconf_entry(fx.ws->langconf, slice_from_cstr("c"), &entry) == STATUS_OK);
    langconf_entry_set_comment(entry, slice_from_cstr(";;"));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, ";; alpha");
    langconf_entry_set_comment(entry, slice_empty());
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, ";; alpha");
    fx_destroy(&fx);
}

/*
 * verifies unsupported formats remain unchanged and report the missing prefix.
 */
static void test_toggle_comment_without_prefix(void) {
    Fx fx = { 0 };
    fx_init(&fx, "{\"key\": true}");
    keys(&fx, ":set syntax json<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "{\"key\": true}");
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx.ws->msg_log->message, fx.ws->msg_log->message_len),
        slice_from_cstr("no line comment prefix for language")
    ));
    fx_destroy(&fx);
}

static void test_change_enters_insert_in_one_group(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello world");
    uint32_t groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "wc");
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    FX_TEXT(&fx, "world");
    FX_SELS(&fx, fwd(0, 0));
    keys(&fx, "Xyz");
    FX_TEXT(&fx, "Xyzworld");
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    FX_SELS(&fx, fwd(2, 3));
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 1U);
    TEST_ASSERT(fx_reg_is(&fx, REG_DEFAULT, 0, "hello "));
    keys(&fx, "u");
    FX_TEXT(&fx, "hello world");
    FX_SELS(&fx, fwd(0, 6));
    keys(&fx, "U");
    FX_TEXT(&fx, "Xyzworld");
    FX_SELS(&fx, fwd(2, 3));
    fx_destroy(&fx);
}

static void test_replace_keeps_line_endings(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\ncd");
    keys(&fx, "r");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_REPLACE);
    keys(&fx, "z");
    FX_TEXT(&fx, "zb\ncd");
    keys(&fx, "%rx");
    FX_TEXT(&fx, "xx\nxx");
    FX_SELS(&fx, fwd(0, 5));
    keys(&fx, "u");
    FX_TEXT(&fx, "zb\ncd");
    keys(&fx, "r<CR>");
    FX_TEXT(&fx, "\n\n\n\n\n");
    fx_destroy(&fx);

    fx_init(&fx, "e\xCC\x81x \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9");
    keys(&fx, "%r.");
    FX_TEXT(&fx, "....");
    fx_destroy(&fx);

    fx_init(&fx, "ab");
    keys(&fx, "r<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_TEXT(&fx, "ab");
    fx_destroy(&fx);
}

static void test_indent_and_dedent(void) {
    Fx fx = { 0 };
    fx_init(&fx, "a\n\nb");
    keys(&fx, "%>");
    FX_TEXT(&fx, "    a\n\n    b");
    FX_SELS(&fx, fwd(4, 12));
    keys(&fx, "<");
    FX_TEXT(&fx, "a\n\nb");
    FX_SELS(&fx, fwd(0, 4));
    keys(&fx, "2>");
    FX_TEXT(&fx, "        a\n\n        b");
    keys(&fx, "<");
    FX_TEXT(&fx, "    a\n\n    b");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb");
    fx.ws->options.expandtab = false;
    keys(&fx, "%>");
    FX_TEXT(&fx, "\ta\n\tb");
    keys(&fx, "<");
    FX_TEXT(&fx, "a\nb");
    fx_destroy(&fx);

    fx_init(&fx, "  a\n \tb\n      c");
    keys(&fx, "%<");
    FX_TEXT(&fx, "a\nb\n  c");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "x>");
    FX_TEXT(&fx, "    a\nb\nc");
    FX_SELS(&fx, fwd(4, 6));
    fx_destroy(&fx);

    fx_init(&fx, "a\nb\nc");
    keys(&fx, "jv<Esc>x>");
    FX_TEXT(&fx, "a\n    b\nc");
    fx_destroy(&fx);

    fx_init(&fx, "a\nb");
    FX_SET(&fx, 0, fwd(0, 1), fwd(1, 2), fwd(2, 3));
    keys(&fx, ">");
    FX_TEXT(&fx, "    a\n    b");
    fx_destroy(&fx);
}

static void test_undo_redo_restore_selection_sets(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abcdef ghijkl");
    FX_SET(&fx, 1, fwd(0, 2), bwd(3, 5), fwd(7, 9));
    keys(&fx, "d");
    FX_TEXT(&fx, "cf ijkl");
    FX_SELS(&fx, fwd(0, 1), fwd(1, 2), fwd(3, 4));
    keys(&fx, "u");
    FX_TEXT(&fx, "abcdef ghijkl");
    FX_SELS(&fx, fwd(0, 2), bwd(3, 5), fwd(7, 9));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    keys(&fx, "U");
    FX_TEXT(&fx, "cf ijkl");
    FX_SELS(&fx, fwd(0, 1), fwd(1, 2), fwd(3, 4));
    TEST_ASSERT(sel_set_primary_index(fx_view(&fx)->sel) == 1);
    keys(&fx, "uuu");
    TEST_ASSERT(fx_message_is(&fx, "already at oldest change"));
    keys(&fx, "UUU");
    TEST_ASSERT(fx_message_is(&fx, "already at newest change"));
    fx_destroy(&fx);
}

static void test_undo_counts_and_branches(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abcdef");
    keys(&fx, "ddd");
    FX_TEXT(&fx, "def");
    keys(&fx, "2u");
    FX_TEXT(&fx, "bcdef");
    keys(&fx, "u");
    FX_TEXT(&fx, "abcdef");
    keys(&fx, "3U");
    FX_TEXT(&fx, "def");
    keys(&fx, "u");
    FX_TEXT(&fx, "cdef");
    keys(&fx, "ld");
    FX_TEXT(&fx, "cef");
    keys(&fx, "uu");
    FX_TEXT(&fx, "bcdef");
    keys(&fx, "UU");
    FX_TEXT(&fx, "cef");
    fx_destroy(&fx);
}

static void test_each_normal_command_is_its_own_group(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abcdef");
    uint32_t groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "d");
    keys(&fx, "d");
    keys(&fx, "rx");
    keys(&fx, "yp");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 4U);
    keys(&fx, "y");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 4U);
    fx_destroy(&fx);
}

static void test_match_bracket_and_text_objects(void) {
    Fx fx = { 0 };
    fx_init(&fx, "f(a, [b c]) \"q\"");
    keys(&fx, "l");
    keys(&fx, "mm");
    FX_SELS(&fx, fwd(10, 11));
    keys(&fx, "mm");
    FX_SELS(&fx, fwd(1, 2));
    keys(&fx, "mi(");
    FX_SELS(&fx, fwd(2, 10));
    keys(&fx, "ma(");
    FX_SELS(&fx, fwd(1, 11));
    keys(&fx, "mi\"");
    FX_SELS(&fx, fwd(1, 11));
    fx_destroy(&fx);

    fx_init(&fx, "foo bar");
    keys(&fx, "miw");
    FX_SELS(&fx, fwd(0, 3));
    keys(&fx, "maw");
    FX_SELS(&fx, fwd(0, 4));
    keys(&fx, "m");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_MATCH);
    keys(&fx, "i");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_TEXTOBJ_INSIDE);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_SELS(&fx, fwd(0, 4));
    keys(&fx, "mz");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    keys(&fx, "mi!");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    TEST_ASSERT(fx_message_is(&fx, "unknown text object"));
    fx_destroy(&fx);
}

static void test_text_object_count_nests(void) {
    Fx fx = { 0 };
    fx_init(&fx, "((a) b)");
    keys(&fx, "ll");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "mi(");
    FX_SELS(&fx, fwd(2, 3));
    keys(&fx, "2mi(");
    FX_SELS(&fx, fwd(1, 6));
    keys(&fx, "ggma(");
    FX_SELS(&fx, fwd(0, 7));
    keys(&fx, "ggll2ma(");
    FX_SELS(&fx, fwd(0, 7));
    fx_destroy(&fx);
}

static void test_surround_commands_and_undo(void) {
    Fx fx = { 0 };
    fx_init(&fx, "f(a, [b c]) \"q\"");
    keys(&fx, "f[ma[");
    FX_SELS(&fx, fwd(5, 10));
    keys(&fx, "ms\"");
    FX_TEXT(&fx, "f(a, \"[b c]\") \"q\"");
    FX_SELS(&fx, fwd(5, 12));
    keys(&fx, "u");
    FX_TEXT(&fx, "f(a, [b c]) \"q\"");
    FX_SELS(&fx, fwd(5, 10));
    keys(&fx, "md[");
    FX_TEXT(&fx, "f(a, b c) \"q\"");
    FX_SELS(&fx, fwd(5, 8));
    keys(&fx, "mr(<");
    FX_TEXT(&fx, "f<a, b c> \"q\"");
    keys(&fx, "uu");
    FX_TEXT(&fx, "f(a, [b c]) \"q\"");
    FX_SELS(&fx, fwd(5, 10));
    keys(&fx, "mdz");
    FX_TEXT(&fx, "f(a, [b c]) \"q\"");
    TEST_ASSERT(fx_message_is(&fx, "no surrounding pair"));
    fx_destroy(&fx);
}

static void test_surround_pending_states(void) {
    Fx fx = { 0 };
    fx_init(&fx, "(ab)");
    keys(&fx, "mr");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_SURROUND_REPLACE_FROM);
    keys(&fx, "(");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_SURROUND_REPLACE_TO);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_TEXT(&fx, "(ab)");
    keys(&fx, "ms");
    TEST_ASSERT(fx.ws->modal.pending == PENDING_SURROUND_ADD);
    fx_key(&fx, KEY_UP, 0, 0);
    TEST_ASSERT(fx.ws->modal.pending == PENDING_NONE);
    FX_TEXT(&fx, "(ab)");
    fx_destroy(&fx);
}

static void test_paste_event_ignored_outside_insert(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    fx_paste(&fx, "xyz");
    FX_TEXT(&fx, "abc");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

static void test_unbound_key_clears_pending_count(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    keys(&fx, "3Z");
    TEST_ASSERT(fx.ws->modal.count == 0);
    keys(&fx, "\"aZ");
    TEST_ASSERT(fx.ws->modal.reg_char == 0);
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

static void test_keymap_is_rebindable(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    KeyChord z = { .code = KEY_CODEPOINT, .mods = 0, .codepoint = 'z' };
    uint64_t before = keymap_count(&fx.ws->keymap);
    TEST_ASSERT(keymap_lookup(&fx.ws->keymap, KEYMAP_NORMAL, z) == ACT_NONE);
    TEST_ASSERT(keymap_bind(&fx.ws->keymap, KEYMAP_NORMAL, z, ACT_MOVE_RIGHT) == STATUS_OK);
    TEST_ASSERT(keymap_count(&fx.ws->keymap) == before + 1U);
    keys(&fx, "z");
    FX_SELS(&fx, fwd(1, 2));
    KeyChord l = { .code = KEY_CODEPOINT, .mods = 0, .codepoint = 'l' };
    TEST_ASSERT(keymap_bind(&fx.ws->keymap, KEYMAP_NORMAL, l, ACT_DELETE) == STATUS_OK);
    TEST_ASSERT(keymap_count(&fx.ws->keymap) == before + 1U);
    keys(&fx, "l");
    FX_TEXT(&fx, "ac");
    TEST_ASSERT(keymap_unbind(&fx.ws->keymap, KEYMAP_NORMAL, z));
    TEST_ASSERT(!keymap_unbind(&fx.ws->keymap, KEYMAP_NORMAL, z));
    keys(&fx, "z");
    FX_TEXT(&fx, "ac");
    fx_destroy(&fx);
}

static void test_keymap_chord_normalization(void) {
    InputEvent shifted = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = KEY_CODEPOINT,
            .mods = KEY_MOD_SHIFT,
            .codepoint = 'W',
        },
    };
    KeyChord chord = keymap_chord_from_event(&shifted);
    TEST_ASSERT(chord.mods == 0 && chord.codepoint == 'W');
    InputEvent ctrl_upper = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = KEY_CODEPOINT,
            .mods = KEY_MOD_CTRL,
            .codepoint = 'S',
        },
    };
    chord = keymap_chord_from_event(&ctrl_upper);
    TEST_ASSERT(chord.mods == KEY_MOD_CTRL && chord.codepoint == 's');
    InputEvent arrow = {
        .kind = INPUT_EVENT_KEY,
        .as.key = { .code = KEY_LEFT, .codepoint = 'x' },
    };
    chord = keymap_chord_from_event(&arrow);
    TEST_ASSERT(chord.codepoint == 0);
}

static void test_register_store_and_resolution(void) {
    Registers regs = { 0 };
    reg_init(&regs, allocator_heap());
    RegId id = REG_DEFAULT;
    TEST_ASSERT(reg_from_char('a', &id) && id.raw == 1);
    TEST_ASSERT(reg_from_char('z', &id) && id.raw == 26);
    TEST_ASSERT(reg_from_char('"', &id) && reg_id_eq(id, REG_DEFAULT));
    TEST_ASSERT(reg_from_char('+', &id) && reg_id_eq(id, REG_CLIPBOARD));
    TEST_ASSERT(!reg_from_char('A', &id));
    TEST_ASSERT(!reg_from_char('1', &id));
    TEST_ASSERT(!reg_from_char(' ', &id));
    TEST_ASSERT(!reg_from_char(0x1F600, &id));

    RegSlot slot = { 0 };
    reg_slot_init(&slot, allocator_heap());
    TEST_ASSERT(reg_slot_push(&slot, slice_from_cstr("x")) == STATUS_OK);
    TEST_ASSERT(reg_slot_push(&slot, slice_empty()) == STATUS_OK);
    TEST_ASSERT(reg_slot_push(&slot, slice_from_cstr("yz")) == STATUS_OK);
    RegId named = fx_reg('b');
    reg_commit(&regs, named, &slot);
    TEST_ASSERT(reg_slot_count(&slot) == 0);
    reg_slot_destroy(&slot);
    TEST_ASSERT(reg_count(&regs, named) == 3);
    TEST_ASSERT(reg_value(&regs, named, 1).len == 0);
    TEST_ASSERT(slice_eq(reg_value(&regs, named, 2), slice_from_cstr("yz")));
    TEST_ASSERT(reg_count(&regs, REG_DEFAULT) == 0);
    TEST_ASSERT(reg_count(&regs, REG_CLIPBOARD) == 3);

    reg_slot_init(&slot, allocator_heap());
    TEST_ASSERT(reg_slot_push(&slot, slice_from_cstr("clip")) == STATUS_OK);
    reg_commit(&regs, REG_CLIPBOARD, &slot);
    reg_slot_destroy(&slot);
    reg_slot_init(&slot, allocator_heap());
    TEST_ASSERT(reg_slot_push(&slot, slice_from_cstr("d")) == STATUS_OK);
    reg_commit(&regs, REG_DEFAULT, &slot);
    reg_slot_destroy(&slot);
    TEST_ASSERT(reg_count(&regs, REG_CLIPBOARD) == 1);
    TEST_ASSERT(slice_eq(reg_value(&regs, REG_CLIPBOARD, 0), slice_from_cstr("clip")));
    TEST_ASSERT(reg_count(&regs, named) == 3);
    reg_destroy(&regs);
}

/**
 * verify allowed and rejected EditorMode FSM transitions preserve state on rejection.
 */
static void test_editor_mode_fsm(void) {
    TEST_ASSERT(editor_mode_transition(nullptr, MODE_EVENT_ESCAPE) == STATUS_ERR_INVALID);

    EditorMode mode = MODE_NORMAL;
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ESCAPE) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_NORMAL);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_RETURN_SELECT) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_NORMAL);

    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_INSERT) == STATUS_OK);
    TEST_ASSERT(mode == MODE_INSERT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_INSERT) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_INSERT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_PICKER) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_INSERT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_TOGGLE_SELECT) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_INSERT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ESCAPE) == STATUS_OK);
    TEST_ASSERT(mode == MODE_NORMAL);

    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_TOGGLE_SELECT) == STATUS_OK);
    TEST_ASSERT(mode == MODE_SELECT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_SELECT) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_SELECT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_COMMAND) == STATUS_OK);
    TEST_ASSERT(mode == MODE_COMMAND);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_COMMAND) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_COMMAND);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_RETURN_SELECT) == STATUS_OK);
    TEST_ASSERT(mode == MODE_SELECT);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_TOGGLE_SELECT) == STATUS_OK);
    TEST_ASSERT(mode == MODE_NORMAL);

    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_PICKER) == STATUS_OK);
    TEST_ASSERT(mode == MODE_PICKER);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ENTER_COMMAND) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(mode == MODE_PICKER);
    TEST_ASSERT(editor_mode_transition(&mode, MODE_EVENT_ESCAPE) == STATUS_OK);
    TEST_ASSERT(mode == MODE_NORMAL);
}

/**
 * verify allowed and rejected PendingKind FSM transitions preserve state on rejection.
 */
static void test_editor_pending_fsm(void) {
    TEST_ASSERT(editor_pending_transition(nullptr, PENDING_EVENT_CLEAR) == STATUS_ERR_INVALID);

    PendingKind pending = PENDING_NONE;
    TEST_ASSERT(
        editor_pending_transition(&pending, PENDING_EVENT_SURROUND_TO) == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(pending == PENDING_NONE);

    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_GOTO) == STATUS_OK);
    TEST_ASSERT(pending == PENDING_GOTO);
    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_WINDOW) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(pending == PENDING_GOTO);
    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_CLEAR) == STATUS_OK);
    TEST_ASSERT(pending == PENDING_NONE);

    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_SURROUND_FROM) == STATUS_OK);
    TEST_ASSERT(pending == PENDING_SURROUND_REPLACE_FROM);
    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_REPLACE) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(pending == PENDING_SURROUND_REPLACE_FROM);
    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_SURROUND_TO) == STATUS_OK);
    TEST_ASSERT(pending == PENDING_SURROUND_REPLACE_TO);
    TEST_ASSERT(
        editor_pending_transition(&pending, PENDING_EVENT_SURROUND_TO) == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(pending == PENDING_SURROUND_REPLACE_TO);
    TEST_ASSERT(editor_pending_transition(&pending, PENDING_EVENT_CLEAR) == STATUS_OK);
    TEST_ASSERT(pending == PENDING_NONE);
}

int main(void) {
    static const TestCase cases[] = {
        { "hjkl_and_arrows", test_hjkl_and_arrows },
        { "goal_column_survives_vertical_runs", test_goal_column_survives_vertical_runs },
        { "word_motions", test_word_motions },
        { "find_and_till", test_find_and_till },
        { "find_pending_state_and_escape", test_find_pending_state_and_escape },
        { "counts", test_counts },
        { "goto_prefix", test_goto_prefix },
        { "goto_visual_rows", test_goto_visual_rows },
        { "select_mode_extends_and_escapes", test_select_mode_extends_and_escapes },
        { "select_mode_prefixes_extend", test_select_mode_prefixes_extend },
        { "select_line", test_select_line },
        { "selection_commands", test_selection_commands },
        { "multi_selection_motion", test_multi_selection_motion },
        { "delete_yank_paste", test_delete_yank_paste },
        { "toggle_comment_adds_prefix", test_toggle_comment_adds_prefix },
        { "toggle_comment_blank_crlf_line", test_toggle_comment_blank_crlf_line },
        { "toggle_comment_exclusive_next_line", test_toggle_comment_exclusive_next_line },
        { "toggle_comment_preserves_bare_cr", test_toggle_comment_preserves_bare_cr },
        { "toggle_comment_multiselect_undo", test_toggle_comment_multiselect_undo },
        { "toggle_comment_custom_and_disabled_prefix",
          test_toggle_comment_custom_and_disabled_prefix },
        { "toggle_comment_without_prefix", test_toggle_comment_without_prefix },
        { "delete_at_end_and_empty_buffer", test_delete_at_end_and_empty_buffer },
        { "named_registers", test_named_registers },
        { "register_prefix_state_and_errors", test_register_prefix_state_and_errors },
        { "clipboard_register_and_fallback", test_clipboard_register_and_fallback },
        { "multi_selection_paste_distribution", test_multi_selection_paste_distribution },
        { "linewise_paste", test_linewise_paste },
        { "change_enters_insert_in_one_group", test_change_enters_insert_in_one_group },
        { "replace_keeps_line_endings", test_replace_keeps_line_endings },
        { "indent_and_dedent", test_indent_and_dedent },
        { "undo_redo_restore_selection_sets", test_undo_redo_restore_selection_sets },
        { "undo_counts_and_branches", test_undo_counts_and_branches },
        { "each_normal_command_is_its_own_group", test_each_normal_command_is_its_own_group },
        { "match_bracket_and_text_objects", test_match_bracket_and_text_objects },
        { "text_object_count_nests", test_text_object_count_nests },
        { "surround_commands_and_undo", test_surround_commands_and_undo },
        { "surround_pending_states", test_surround_pending_states },
        { "paste_event_ignored_outside_insert", test_paste_event_ignored_outside_insert },
        { "unbound_key_clears_pending_count", test_unbound_key_clears_pending_count },
        { "keymap_is_rebindable", test_keymap_is_rebindable },
        { "keymap_chord_normalization", test_keymap_chord_normalization },
        { "register_store_and_resolution", test_register_store_and_resolution },
        { "editor_mode_fsm", test_editor_mode_fsm },
        { "editor_pending_fsm", test_editor_pending_fsm },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
