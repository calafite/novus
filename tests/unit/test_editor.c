/*
 * author: Walter Linhares
 * created: 2026-10-18
 * modified: 2026-12-31
 */
#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "keymap.h"
#include "msgbuf.h"
#include "registers.h"
#include "selection/selection.h"
#include "term/input.h"
#include "words.h"
#include "ws_bus.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "test_harness.h"

#include <stdio.h>
#include <sys/stat.h>

/** retain the complete recovery filename in status and history. */
static void test_long_recovery_message(void) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    u8 name[220];
    for (u32 index = 0; index < sizeof(name); index += 1U) {
        name[index] = 'a';
    }
    MsgBuf message = { 0 };
    msgbuf_append(&message, SLICE_LIT("save failed; recovery copy: "));
    msgbuf_append(&message, slice_from_parts(name, sizeof(name)));
    msgbuf_publish_error(fx.ws, &message);
    TEST_ASSERT(fx.ws->msg_log->message_len == 28U + sizeof(name));
    MsgHistoryEntry* entry = &fx.ws->msg_log->history[fx.ws->msg_log->history_head];
    TEST_ASSERT(entry->len == fx.ws->msg_log->message_len);
    TEST_ASSERT(slice_ends_with(
        slice_from_parts(entry->text, entry->len), slice_from_parts(name, sizeof(name))
    ));
    fx_destroy(&fx);
}

/** checks directional motions and arrow aliases in normal mode. */
static void test_hjkl_arrows(void) {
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

/** checks the preferred column across short and long lines. */
static void test_goal_column(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abcdef\nx\nabcdef");
    keys(&fx, "lllljj");
    FX_SELS(&fx, fwd(13, 14));
    keys(&fx, "kk");
    FX_SELS(&fx, fwd(4, 5));
    fx_destroy(&fx);
}

/** checks word motions for small and big word classes. */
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

/** checks counted, forward, backward, find, and till motions. */
static void test_find_till(void) {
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

/** checks pending find state and cancellation by escape or motion. */
static void test_find_pending(void) {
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

/** checks motion counts, reset behavior, and overflow handling. */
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

/** checks goto prefixes, destinations, and invalid commands. */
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

/** checks visual row movement with wrapping and selection mode. */
static void test_goto_rows(void) {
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

/** checks selection extension, escape, and delete behavior. */
static void test_select_extend(void) {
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

/** checks selection extension through pending command prefixes. */
static void test_select_prefix(void) {
    Fx fx = { 0 };
    fx_init(&fx, "ab\ncd\nef");
    keys(&fx, "vge");
    FX_SELS(&fx, fwd(0, 7));
    keys(&fx, "<Esc>gg");
    keys(&fx, "vfb");
    FX_SELS(&fx, fwd(0, 2));
    fx_destroy(&fx);
}

/** checks line selection, repeated selection, and counted selection. */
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

/** checks selection commands and primary selection changes. */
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

/** checks motion and collapse behavior across multiple selections. */
static void test_multi_motion(void) {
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

/** checks delete, yank, paste, and register contents. */
static void test_delete_yank(void) {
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

/** checks deletion at buffer end and pasting back into the emptied buffer. */
static void test_delete_edges(void) {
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

/** checks named register selection, reads, and writes. */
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

/** checks register prefix state and invalid register handling. */
static void test_register_prefix(void) {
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

/** report a regular-file error for a forced write to a fifo. */
static void test_write_fifo_message(void) {
    Fx fx = { 0 };
    fx_init(&fx, "contents");
    TEST_ASSERT(
        buffer_apply_edit(fx_buf(&fx), (BufferApplySpec){ .text = SLICE_LIT("changed") }, nullptr)
        == STATUS_OK
    );
    ByteBuffer* directory = nullptr;
    ByteBuffer* path = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(fx.frame, directory) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(path, byte_buffer_slice(directory)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(path, SLICE_LIT("/pipe")) == STATUS_OK);
    const char* name = nullptr;
    TEST_ASSERT(arena_push_cstr(fx.frame, byte_buffer_slice(path), &name) == STATUS_OK);
    TEST_ASSERT(mkfifo(name, 0600) == 0);
    keys(&fx, ":w! ");
    for (u64 index = 0; index < byte_buffer_length(path); index += 1U) {
        fx_key(&fx, KEY_CODEPOINT, 0, byte_buffer_data(path)[index]);
    }
    keys(&fx, "<CR>");
    TEST_ASSERT(fx_message_is(&fx, "not a regular file"));
    TEST_ASSERT(buffer_is_dirty(fx_buf(&fx)));
    TEST_ASSERT(fs_unlink(fx.frame, byte_buffer_slice(path)) == STATUS_OK);
    TEST_ASSERT(fs_remove_dir(fx.frame, byte_buffer_slice(directory)) == STATUS_OK);
    byte_buffer_destroy(path);
    byte_buffer_destroy(directory);
    fx_destroy(&fx);
}

/** checks clipboard output, fallback, and newline-separated selections. */
static void test_clipboard(void) {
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

/** checks that the clipboard option shares plain yanks, but not deletes. */
static void test_clipboard_option(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello");
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, SLICE_LIT("set clipboard")) == STATUS_OK);
    keys(&fx, "y");
    TEST_ASSERT(slice_eq(ws_output(fx.ws), slice_from_cstr("\x1b]52;c;aA==\x07")));
    TEST_ASSERT(fx_reg_is(&fx, REG_DEFAULT, 0, "h"));
    ws_clear_output(fx.ws);
    keys(&fx, "\"ayd");
    TEST_ASSERT(ws_output(fx.ws).len == 0);
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, SLICE_LIT("set noclipboard")) == STATUS_OK);
    keys(&fx, "y");
    TEST_ASSERT(ws_output(fx.ws).len == 0);
    fx_destroy(&fx);
}

/** checks register distribution across multiple selections. */
static void test_multi_paste(void) {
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

/** checks linewise paste before and after the current line. */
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

/** checks the default C comment prefix without a custom prefix. */
static void test_comment_prefix(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha");
    keys(&fx, ":set syntax c<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha");
    fx_destroy(&fx);
}

/** checks the default Go comment prefix and undo. */
static void test_comment_go(void) {
    Fx fx = { 0 };
    fx_init(&fx, "package main");
    keys(&fx, ":set syntax go<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// package main");
    keys(&fx, "u");
    FX_TEXT(&fx, "package main");
    fx_destroy(&fx);
}

/** checks javascript line comments can be toggled in both directions. */
static void test_comment_javascript(void) {
    Fx fx = { 0 };
    fx_init(&fx, "const value = 1;");
    keys(&fx, ":set syntax javascript<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// const value = 1;");
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "const value = 1;");
    fx_destroy(&fx);
}

/** checks typescript line comments are available without configuration. */
static void test_comment_typescript(void) {
    Fx fx = { 0 };
    fx_init(&fx, "let value: number = 1;");
    keys(&fx, ":set syntax typescript<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// let value: number = 1;");
    fx_destroy(&fx);
}

/** checks lua comments can be toggled without configuration. */
static void test_comment_lua(void) {
    Fx fx = { 0 };
    fx_init(&fx, "local value = 1");
    keys(&fx, ":set syntax lua<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "-- local value = 1");
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "local value = 1");
    fx_destroy(&fx);
}

/** checks lua double-hyphen comments without a separator toggle normally. */
static void test_comment_lua_todo(void) {
    Fx fx = { 0 };
    fx_init(&fx, "--TODO");
    keys(&fx, ":set syntax lua<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "TODO");
    fx_destroy(&fx);
}

/** preserves a mysql unary-minus expression while toggling a selected sql line. */
static void test_sql_dash(void) {
    Fx fx = { 0 };
    fx_init(&fx, "--balance AS n");
    keys(&fx, ":set syntax sql<CR>");
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "-- --balance AS n");
    keys(&fx, "u");
    FX_TEXT(&fx, "--balance AS n");
    fx_destroy(&fx);
    fx_init(&fx, "--");
    keys(&fx, ":set syntax sql<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "");
    fx_destroy(&fx);
}

/** keeps the mysql spacing rule when the sql prefix is configured explicitly. */
static void test_sql_custom_dash(void) {
    Fx fx = { 0 };
    fx_init(&fx, "--TODO");
    keys(&fx, ":set syntax sql<CR>");
    LangEntry* entry = nullptr;
    TEST_ASSERT(langconf_entry(fx.ws->langconf, SLICE_LIT("sql"), &entry) == STATUS_OK);
    langconf_entry_set_comment(entry, SLICE_LIT("--"));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "-- --TODO");
    fx_destroy(&fx);
}

/** leaves markup text visible when a wrapped comment would close at its start. */
static void test_html_comment_arrow(void) {
    Fx fx = { 0 };
    fx_init(&fx, "->visible");
    ws_set_buffer_language(ws_buffer(fx.ws, fx_view(&fx)->buffer), SLICE_LIT("html"));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "->visible");
    TEST_ASSERT(fx_message_is(&fx, "markup comment would close inside selected line"));
    fx_destroy(&fx);
}

/** preserves an existing Julia block opener when toggled. */
static void test_julia_block_toggle(void) {
    Fx fx = { 0 };
    fx_init(&fx, "#= note =#");
    keys(&fx, ":set syntax julia<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "#= note =#");
    fx_destroy(&fx);
}

/** preserves a complete CMake bracket comment opener when toggled. */
static void test_cmake_block_toggle(void) {
    Fx fx = { 0 };
    fx_init(&fx, "#[=[ note ]=]");
    keys(&fx, ":set syntax cmake<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "#[=[ note ]=]");
    fx_destroy(&fx);
}

/** leaves a fixed-form Fortran continuation untouched when toggling comments. */
static void test_fortran_column_six(void) {
    Fx fx = { 0 };
    fx_init(&fx, "     !+2");
    TEST_ASSERT(
        buffer_set_path(ws_buffer(fx.ws, fx_view(&fx)->buffer)->buf, SLICE_LIT("main.f"))
        == STATUS_OK
    );
    keys(&fx, ":set syntax fortran<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "     !+2");
    fx_destroy(&fx);
    fx_init(&fx, "      ! PRINT *, 2");
    TEST_ASSERT(
        buffer_set_path(ws_buffer(fx.ws, fx_view(&fx)->buffer)->buf, SLICE_LIT("main.f"))
        == STATUS_OK
    );
    keys(&fx, ":set syntax fortran<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "      PRINT *, 2");
    fx_destroy(&fx);
    fx_init(&fx, "     code");
    TEST_ASSERT(
        buffer_set_path(ws_buffer(fx.ws, fx_view(&fx)->buffer)->buf, SLICE_LIT("main.f90"))
        == STATUS_OK
    );
    keys(&fx, ":set syntax fortran<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "     ! code");
    fx_destroy(&fx);
}

/** uncomment fixed form comments without editing a continuation record. */
static void test_fortran_mixed(void) {
    Fx fx = { 0 };
    fx_init(&fx, "     + PRINT *, 1\n      ! PRINT *, 2");
    TEST_ASSERT(
        buffer_set_path(ws_buffer(fx.ws, fx_view(&fx)->buffer)->buf, SLICE_LIT("main.f"))
        == STATUS_OK
    );
    keys(&fx, ":set syntax fortran<CR>%:toggle-comment<CR>");
    FX_TEXT(&fx, "     + PRINT *, 1\n      PRINT *, 2");
    fx_destroy(&fx);
}

/** distinguishes ordinary bracket text from real long block openers. */
static void test_long_comment_openers(void) {
    Fx fx = { 0 };
    fx_init(&fx, "--[= note");
    keys(&fx, ":set syntax lua<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "[= note");
    fx_destroy(&fx);
    fx_init(&fx, "--[=[ note\nbody\n]=]");
    keys(&fx, ":set syntax lua<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "--[=[ note\nbody\n]=]");
    fx_destroy(&fx);
    fx_init(&fx, "#[= note");
    keys(&fx, ":set syntax cmake<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "[= note");
    fx_destroy(&fx);
    fx_init(&fx, "#[=[ note\nbody\n]=]");
    keys(&fx, ":set syntax cmake<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "#[=[ note\nbody\n]=]");
    fx_destroy(&fx);
}

/** preserves compiler directives and multiline comment openers while toggling. */
static void test_comment_directives(void) {
    static const struct {
        const char* language;
        const char* source;
    } cases[] = {
        { "pascal", "{$mode objfpc}" },
        { "pascal", "(*$define X*)" },
        { "agda", "{-# OPTIONS --safe #-}" },
        { "julia", "#= note" },
        { "cmake", "#[[ note ]]" },
        { "cmake", "#[=[ note ]=]" },
        { "lua", "--[[ note" },
        { "lua", "--[==[ note" },
        { "fortran", "!$omp parallel" },
    };
    for (u32 index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1U) {
        Fx fx = { 0 };
        char command[64] = { 0 };
        int length = snprintf(
            command, sizeof(command), ":set syntax %s<CR>:toggle-comment<CR>", cases[index].language
        );
        TEST_ASSERT(length > 0 && static_cast(usize, length) < sizeof(command));
        fx_init(&fx, cases[index].source);
        keys(&fx, command);
        FX_TEXT(&fx, cases[index].source);
        fx_destroy(&fx);
    }
}

/** skips a directive but still toggles the other selected lines. */
static void test_directive_mixed(void) {
    Fx fx = { 0 };
    fx_init(&fx, "{$mode objfpc}\ncode");
    keys(&fx, ":set syntax pascal<CR>%:toggle-comment<CR>");
    FX_TEXT(&fx, "{$mode objfpc}\n// code");
    keys(&fx, "%:toggle-comment<CR>");
    FX_TEXT(&fx, "{$mode objfpc}\ncode");
    fx_destroy(&fx);
}

/** keeps Agda names that start with dashes when toggling. */
static void test_agda_names(void) {
    static const char* const NAMES[] = { "--+ : Set", "--\u2295 : Set", "--> : Set" };
    for (u32 index = 0; index < sizeof(NAMES) / sizeof(NAMES[0]); index += 1U) {
        Fx fx = { 0 };
        fx_init(&fx, NAMES[index]);
        keys(&fx, ":set syntax agda<CR>:toggle-comment<CR>:toggle-comment<CR>");
        FX_TEXT(&fx, NAMES[index]);
        fx_destroy(&fx);
    }
}

/** verifies each newly supported language inserts its built-in comment form. */
static void test_comment_added_languages(void) {
    static const struct {
        const char* name;
        const char* marker;
    } cases[] = {
        { "zig", "//" },    { "odin", "//" },   { "cmake", "#" }, { "gleam", "//" },
        { "julia", "#" },   { "pascal", "//" }, { "agda", "--" }, { "ada", "--" },
        { "fortran", "!" }, { "scheme", ";" },
    };
    for (u32 index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1U) {
        Fx fx = { 0 };
        char command[64] = { 0 };
        char expected[32] = { 0 };
        int length = snprintf(command, sizeof(command), ":set syntax %s<CR>", cases[index].name);
        TEST_ASSERT(length > 0 && static_cast(usize, length) < sizeof(command));
        length = snprintf(expected, sizeof(expected), "%s sample", cases[index].marker);
        TEST_ASSERT(length > 0 && static_cast(usize, length) < sizeof(expected));
        fx_init(&fx, "sample");
        keys(&fx, command);
        keys(&fx, ":toggle-comment<CR>");
        fx_expect_text_at(static_cast(u32, __LINE__), &fx, expected);
        fx_destroy(&fx);
    }
}

/** checks blank CRLF lines remain unchanged during comment toggling. */
static void test_comment_blank_crlf(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\r\n\r\n    \r\nbeta");
    keys(&fx, ":set syntax c<CR>");
    FX_SET(&fx, 0, fwd(7, 11));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "alpha\r\n\r\n    \r\nbeta");
    fx_destroy(&fx);
}

/** checks an exclusive endpoint does not include the next line. */
static void test_comment_endpoint(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\nbeta\ngamma");
    keys(&fx, ":set syntax c<CR>");
    FX_SET(&fx, 0, fwd(0, 6));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha\nbeta\ngamma");
    fx_destroy(&fx);
}

/** checks a bare carriage return remains line content. */
static void test_comment_bare_cr(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\rbeta");
    keys(&fx, ":set syntax c<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha\rbeta");
    fx_destroy(&fx);
}

/** checks overlapping selections, blank lines, and one-step undo. */
static void test_comment_multi_undo(void) {
    Fx fx = { 0 };
    fx_init(&fx, "alpha\n\n beta\ngamma");
    keys(&fx, ":set syntax c<CR>");
    FX_SET(&fx, 0, fwd(0, 13), bwd(12, 7));
    const u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "// alpha\n\n // beta\ngamma");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 1U);
    keys(&fx, "u");
    FX_TEXT(&fx, "alpha\n\n beta\ngamma");
    keys(&fx, "U");
    FX_TEXT(&fx, "// alpha\n\n // beta\ngamma");
    fx_destroy(&fx);
}

/** checks custom comment prefixes and explicit prefix disabling. */
static void test_comment_custom(void) {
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

/** checks unsupported formats remain unchanged and report the missing prefix. */
static void test_comment_missing(void) {
    Fx fx = { 0 };
    fx_init(&fx, "{\"key\": true}");
    keys(&fx, ":set syntax json<CR>:toggle-comment<CR>");
    FX_TEXT(&fx, "{\"key\": true}");
    TEST_ASSERT(slice_eq(
        slice_from_parts(fx.ws->msg_log->message, fx.ws->msg_log->message_len),
        slice_from_cstr("no comment form for language")
    ));
    fx_destroy(&fx);
}

/** checks change enters insert mode and commits as one undo group. */
static void test_change_group(void) {
    Fx fx = { 0 };
    fx_init(&fx, "hello world");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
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

/** checks replacement preserves line endings and grapheme boundaries. */
static void test_replace_lines(void) {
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

/** checks indent and dedent across blank, selected, and tabbed lines. */
static void test_indent(void) {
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

/** checks undo and redo restore selection direction and primary index. */
static void test_undo_selections(void) {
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

/** checks counted undo, redo, and edits on a changed branch. */
static void test_undo_branches(void) {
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

/** checks normal commands create groups only when they edit. */
static void test_command_groups(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abcdef");
    u32 groups = undo_tree_group_count(buffer_undo_tree(fx_buf(&fx)));
    keys(&fx, "d");
    keys(&fx, "d");
    keys(&fx, "rx");
    keys(&fx, "yp");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 4U);
    keys(&fx, "y");
    TEST_ASSERT(undo_tree_group_count(buffer_undo_tree(fx_buf(&fx))) == groups + 4U);
    fx_destroy(&fx);
}

/** checks bracket matching and inside or around text objects. */
static void test_match_objects(void) {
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

/** checks counted text objects through nested delimiters. */
static void test_nested_objects(void) {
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

/** checks surround add, delete, replace, and undo commands. */
static void test_surround_commands(void) {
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

/** checks surround pending states and cancellation. */
static void test_surround_pending(void) {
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

/** checks paste events outside insert mode leave the buffer unchanged. */
static void test_paste_outside(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    fx_paste(&fx, "xyz");
    FX_TEXT(&fx, "abc");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

/** checks unbound keys clear pending register and count state. */
static void test_unbound_pending(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    keys(&fx, "3Z");
    TEST_ASSERT(fx.ws->modal.count == 0);
    keys(&fx, "\"aZ");
    TEST_ASSERT(fx.ws->modal.reg_char == 0);
    FX_SELS(&fx, fwd(0, 1));
    fx_destroy(&fx);
}

/** checks keymap bindings can be added, replaced, and removed. */
static void test_keymap_binding(void) {
    Fx fx = { 0 };
    fx_init(&fx, "abc");
    KeyChord z = { .code = KEY_CODEPOINT, .mods = 0, .codepoint = 'z' };
    u64 before = keymap_count(&fx.ws->keymap);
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

/** checks shifted, control, and non-character chord normalization. */
static void test_keymap_chords(void) {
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

/** checks register ids, slot transfer, and clipboard resolution. */
static void test_register_store(void) {
    Registers regs = { 0 };
    Allocator allocator = test_allocator();
    reg_init(&regs, allocator);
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
    reg_slot_init(&slot, allocator);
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

    reg_slot_init(&slot, allocator);
    TEST_ASSERT(reg_slot_push(&slot, slice_from_cstr("clip")) == STATUS_OK);
    reg_commit(&regs, REG_CLIPBOARD, &slot);
    reg_slot_destroy(&slot);
    reg_slot_init(&slot, allocator);
    TEST_ASSERT(reg_slot_push(&slot, slice_from_cstr("d")) == STATUS_OK);
    reg_commit(&regs, REG_DEFAULT, &slot);
    reg_slot_destroy(&slot);
    TEST_ASSERT(reg_count(&regs, REG_CLIPBOARD) == 1);
    TEST_ASSERT(slice_eq(reg_value(&regs, REG_CLIPBOARD, 0), slice_from_cstr("clip")));
    TEST_ASSERT(reg_count(&regs, named) == 3);
    reg_destroy(&regs);
}

/** checks valid and rejected mode transitions preserve state on rejection. */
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

/** checks valid and rejected pending transitions preserve state on rejection. */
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

/**
 * count notifications that a buffer changed between saved and unsaved.
 *
 * @param context count to increase
 * @param event delivered workspace event
 */
static void count_dirty(void* context, const WsEvent* event) {
    if (event->kind == WS_EVT_DIRTY_CHANGED) {
        *static_cast(u64*, context) += 1U;
    }
}

/**
 * verify surrounding text in a saved buffer reports it unsaved, once.
 */
static void test_surround_dirty(void) {
    Fx fx;
    fx_init(&fx, "abc\n");
    u64 seen = 0;
    u32 id = 0;
    const WsObserver observer = { &seen, count_dirty, "count" };
    TEST_ASSERT(ws_bus_subscribe(fx.ws->bus, observer, &id) == STATUS_OK);
    keys(&fx, "ms(");
    FX_TEXT(&fx, "(a)bc\n");
    TEST_ASSERT(seen == 1U);
    keys(&fx, "ms[");
    TEST_ASSERT(seen == 1U);
    fx_destroy(&fx);
}

constexpr u64 OOM_POINTS = 400U;

typedef struct {
    const char* setup;
    KeyCode code;
    u32 codepoint;
} OomKey;

/**
 * build a fixture on a failing allocator with one indexed buffer shown in two splits.
 *
 * @param fx destination fixture, focused on the second split with two selections
 * @param fault initialized and disarmed fault allocator owning the workspace
 */
static void oom_fx(Fx* fx, FaultAllocator* fault) {
    *fx = (Fx){ .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx->frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = FX_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(fault), fx->frame, spec, &fx->ws) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(test_allocator(), FX_ROWS, FX_COLS, &fx->grid) == STATUS_OK);
    fx_pin_classic_look(fx->ws);
    const BufferApplySpec fill = { .text = slice_from_cstr("\t(ab) cd\n(ef)\n") };
    TEST_ASSERT(buffer_apply_edit(fx_buf(fx), fill, nullptr) == STATUS_OK);
    buffer_mark_saved(fx_buf(fx));
    FX_SET(fx, 0, fwd(13, 14));
    keys(fx, "<C-w>v");
    TEST_ASSERT(ws_view_count(fx->ws) == 2U);
    FX_SET(fx, 0, fwd(2, 3), fwd(10, 11));
    fx->ws->timing.job_immediate_ns = UINT64_MAX;
    TEST_ASSERT(words_ensure(&fx_slot(fx)->words, fx_buf(fx)) == STATUS_OK);
}

/**
 * check that no edit group outlives its command and every split points inside the text.
 *
 * @param fx fixture whose last command may have run out of memory
 */
static void expect_settled(Fx* fx) {
    if (fx->ws->modal.mode != MODE_INSERT) {
        TEST_ASSERT(!fx_slot(fx)->group_open);
        TEST_ASSERT(buffer_open_gen(fx_buf(fx)) == 0U);
    }
    const u64 total = buffer_total_bytes(fx_buf(fx));
    for (ViewId id = ws_next_view(fx->ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(fx->ws, id)) {
        const SelectionSet* set = ws_view_const(fx->ws, id)->sel;
        TEST_ASSERT(sel_set_is_normalized(set));
        TEST_ASSERT(sel_end(sel_set_items(set)[sel_set_count(set) - 1U]) <= total);
    }
}

/**
 * run one key with memory failing at a chosen point, then keep editing with memory restored.
 *
 * @param key keys to send first and the key that may fail
 * @param point number of allocations to allow before failing
 * @return execution status of the key under test
 */
static ExecStatus oom_key(const OomKey* key, u64 point) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx;
    oom_fx(&fx, &fault);
    keys(&fx, key->setup);
    arena_reset(fx.frame);
    const InputEvent event = {
        .kind = INPUT_EVENT_KEY,
        .as.key = { .code = key->code, .codepoint = key->codepoint },
    };
    fault_allocator_arm(&fault, point);
    const ExecStatus status = editor_handle_event(fx.ws, &event, fx.now, fx.frame);
    fault_allocator_disarm(&fault);
    expect_settled(&fx);
    keys(&fx, "<Esc>jkdu");
    expect_settled(&fx);
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    return status;
}

/**
 * verify an editing key that runs out of memory leaves the editor ready for the next key.
 */
static void test_edit_oom(void) {
    static const OomKey KEYS[] = {
        { "", KEY_CODEPOINT, 'd' },      { "", KEY_CODEPOINT, 'c' },
        { "y", KEY_CODEPOINT, 'p' },     { "y", KEY_CODEPOINT, 'P' },
        { "r", KEY_CODEPOINT, 'x' },     { "", KEY_CODEPOINT, '>' },
        { "", KEY_CODEPOINT, '<' },      { "", KEY_CODEPOINT, 'i' },
        { "", KEY_CODEPOINT, 'a' },      { "", KEY_CODEPOINT, 'I' },
        { "", KEY_CODEPOINT, 'A' },      { "", KEY_CODEPOINT, 'o' },
        { "", KEY_CODEPOINT, 'O' },      { "ms", KEY_CODEPOINT, '(' },
        { "md", KEY_CODEPOINT, '(' },    { "mr(", KEY_CODEPOINT, '[' },
        { "iz", KEY_CODEPOINT, 'y' },    { "iz", KEY_ESC, 0 },
        { "d", KEY_CODEPOINT, 'u' },     { "du", KEY_CODEPOINT, 'U' },
        { ":s/[ae]/xy/", KEY_ENTER, 0 },
    };
    for (u64 index = 0; index < sizeof(KEYS) / sizeof(KEYS[0]); index += 1U) {
        u64 point = 0;
        while (oom_key(&KEYS[index], point) != STATUS_OK) {
            point += 1U;
            TEST_ASSERT(point < OOM_POINTS);
        }
        TEST_ASSERT(point > 0U);
    }
}

static const TestCase CASES[] = {
    { "long_recovery_message", test_long_recovery_message },
    { "hjkl_and_arrows", test_hjkl_arrows },
    { "goal_column_survives_vertical_runs", test_goal_column },
    { "word_motions", test_word_motions },
    { "find_and_till", test_find_till },
    { "find_pending_state_and_escape", test_find_pending },
    { "counts", test_counts },
    { "goto_prefix", test_goto_prefix },
    { "goto_visual_rows", test_goto_rows },
    { "select_mode_extends_and_escapes", test_select_extend },
    { "select_mode_prefixes_extend", test_select_prefix },
    { "select_line", test_select_line },
    { "selection_commands", test_selection_commands },
    { "multi_selection_motion", test_multi_motion },
    { "delete_yank_paste", test_delete_yank },
    { "toggle_comment_adds_prefix", test_comment_prefix },
    { "toggle_comment_go", test_comment_go },
    { "toggle_comment_javascript", test_comment_javascript },
    { "toggle_comment_typescript", test_comment_typescript },
    { "toggle_comment_lua", test_comment_lua },
    { "toggle_comment_lua_todo", test_comment_lua_todo },
    { "toggle_comment_sql_dash", test_sql_dash },
    { "toggle_comment_sql_custom_dash", test_sql_custom_dash },
    { "toggle_comment_html_arrow", test_html_comment_arrow },
    { "toggle_comment_julia_block", test_julia_block_toggle },
    { "toggle_comment_cmake_block", test_cmake_block_toggle },
    { "toggle_comment_fortran_column_six", test_fortran_column_six },
    { "toggle_comment_long_openers", test_long_comment_openers },
    { "toggle_comment_fortran_mixed", test_fortran_mixed },
    { "toggle_comment_directives", test_comment_directives },
    { "comment_directive_mixed", test_directive_mixed },
    { "comment_agda_names", test_agda_names },
    { "toggle_comment_added_languages", test_comment_added_languages },
    { "toggle_comment_blank_crlf_line", test_comment_blank_crlf },
    { "toggle_comment_exclusive_next_line", test_comment_endpoint },
    { "toggle_comment_preserves_bare_cr", test_comment_bare_cr },
    { "toggle_comment_multiselect_undo", test_comment_multi_undo },
    { "toggle_comment_custom_and_disabled_prefix", test_comment_custom },
    { "toggle_comment_without_prefix", test_comment_missing },
    { "delete_at_end_and_empty_buffer", test_delete_edges },
    { "named_registers", test_named_registers },
    { "register_prefix_state_and_errors", test_register_prefix },
    { "write_fifo_reports_regular_file_error", test_write_fifo_message },
    { "clipboard_register_and_fallback", test_clipboard },
    { "clipboard_option", test_clipboard_option },
    { "multi_selection_paste_distribution", test_multi_paste },
    { "linewise_paste", test_linewise_paste },
    { "change_enters_insert_in_one_group", test_change_group },
    { "replace_keeps_line_endings", test_replace_lines },
    { "indent_and_dedent", test_indent },
    { "undo_redo_restore_selection_sets", test_undo_selections },
    { "undo_counts_and_branches", test_undo_branches },
    { "each_normal_command_is_its_own_group", test_command_groups },
    { "match_bracket_and_text_objects", test_match_objects },
    { "text_object_count_nests", test_nested_objects },
    { "surround_commands_and_undo", test_surround_commands },
    { "surround_pending_states", test_surround_pending },
    { "paste_event_ignored_outside_insert", test_paste_outside },
    { "unbound_key_clears_pending_count", test_unbound_pending },
    { "keymap_is_rebindable", test_keymap_binding },
    { "keymap_chord_normalization", test_keymap_chords },
    { "register_store_and_resolution", test_register_store },
    { "editor_mode_fsm", test_editor_mode_fsm },
    { "editor_pending_fsm", test_editor_pending_fsm },
    { "surround_dirty", test_surround_dirty },
    { "edit_oom", test_edit_oom },
};

/** runs every registered editor conformance case. */
int main(void) {
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
