/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-10
 */
#include "editor/keymap.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

static const KeyBinding DEFAULT_BINDINGS[] = {
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'h' }, ACT_MOVE_LEFT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'j' }, ACT_MOVE_DOWN, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'k' }, ACT_MOVE_UP, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'l' }, ACT_MOVE_RIGHT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_LEFT, 0, 0 }, ACT_MOVE_LEFT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_DOWN, 0, 0 }, ACT_MOVE_DOWN, 0, 0 },
    { KEYMAP_NORMAL, { KEY_UP, 0, 0 }, ACT_MOVE_UP, 0, 0 },
    { KEYMAP_NORMAL, { KEY_RIGHT, 0, 0 }, ACT_MOVE_RIGHT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_PAGE_UP, 0, 0 }, ACT_PAGE_UP, 0, 0 },
    { KEYMAP_NORMAL, { KEY_PAGE_DOWN, 0, 0 }, ACT_PAGE_DOWN, 0, 0 },
    { KEYMAP_NORMAL, { KEY_HOME, 0, 0 }, ACT_GOTO_LINE_START, 0, 0 },
    { KEYMAP_NORMAL, { KEY_END, 0, 0 }, ACT_GOTO_LINE_END, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'w' }, ACT_WORD_NEXT_START, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'e' }, ACT_WORD_NEXT_END, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'b' }, ACT_WORD_PREV_START, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'W' }, ACT_LONG_WORD_NEXT_START, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'E' }, ACT_LONG_WORD_NEXT_END, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'B' }, ACT_LONG_WORD_PREV_START, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'f' }, ACT_FIND_NEXT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 't' }, ACT_TILL_NEXT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'F' }, ACT_FIND_PREV, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'T' }, ACT_TILL_PREV, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'x' }, ACT_SELECT_LINE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '%' }, ACT_SELECT_ALL, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ';' }, ACT_COLLAPSE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, ';' }, ACT_FLIP, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ',' }, ACT_KEEP_PRIMARY, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'C' }, ACT_COPY_DOWN, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, 'C' }, ACT_COPY_UP, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'd' }, ACT_DELETE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'c' }, ACT_CHANGE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'y' }, ACT_YANK, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'p' }, ACT_PASTE_AFTER, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'P' }, ACT_PASTE_BEFORE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'u' }, ACT_UNDO, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'U' }, ACT_REDO, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'r' }, ACT_REPLACE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '>' }, ACT_INDENT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '<' }, ACT_DEDENT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'i' }, ACT_INSERT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'a' }, ACT_APPEND, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'I' }, ACT_INSERT_LINE_START, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'A' }, ACT_APPEND_LINE_END, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'o' }, ACT_OPEN_BELOW, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'O' }, ACT_OPEN_ABOVE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'v' }, ACT_TOGGLE_SELECT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'g' }, ACT_PREFIX_GOTO, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'm' }, ACT_PREFIX_MATCH, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '"' }, ACT_SELECT_REGISTER, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ' ' }, ACT_PREFIX_SPACE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'w' }, ACT_PREFIX_WINDOW, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ']' }, ACT_PREFIX_NEXT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '[' }, ACT_PREFIX_PREV, 0, 0 },
    { KEYMAP_NORMAL, { KEY_ESC, 0, 0 }, ACT_ESCAPE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 's' }, ACT_SAVE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'q' }, ACT_QUIT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_F2, 0, 0 }, ACT_TOGGLE_WRAP, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ':' }, ACT_ENTER_COMMAND, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '/' }, ACT_SEARCH_FORWARD, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '?' }, ACT_SEARCH_BACKWARD, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'n' }, ACT_SEARCH_NEXT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'N' }, ACT_SEARCH_PREV, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '*' }, ACT_SEARCH_SELECTION, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 's' }, ACT_SELECT_REGEX, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'S' }, ACT_SPLIT_REGEX, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'K' }, ACT_KEEP_MATCHING, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, 'K' }, ACT_REMOVE_MATCHING, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'c' }, ACT_CANCEL, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'o' }, ACT_JUMP_BACK, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'i' }, ACT_JUMP_FORWARD, 0, 0 },
    { KEYMAP_NORMAL, { KEY_TAB, 0, 0 }, ACT_JUMP_FORWARD, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '|' }, ACT_PIPE, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '!' }, ACT_INSERT_OUTPUT, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, '!' }, ACT_APPEND_OUTPUT, 0, 0 },

    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'g' }, ACT_GOTO_LINE, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'e' }, ACT_GOTO_LAST_LINE, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'h' }, ACT_GOTO_LINE_START, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'l' }, ACT_GOTO_LINE_END, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 's' }, ACT_GOTO_FIRST_NONBLANK, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'j' }, ACT_VISUAL_DOWN, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'k' }, ACT_VISUAL_UP, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'n' }, ACT_DIAG_NEXT, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'p' }, ACT_DIAG_PREV, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'd' }, ACT_LSP_DEFINITION, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'D' }, ACT_LSP_DECLARATION, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'y' }, ACT_LSP_TYPE_DEFINITION, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'r' }, ACT_LSP_REFERENCES, 0, 0 },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'i' }, ACT_LSP_IMPLEMENTATION, 0, 0 },

    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'm' }, ACT_MATCH_BRACKET, 0, 0 },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'i' }, ACT_TEXTOBJ_INSIDE, 0, 0 },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'a' }, ACT_TEXTOBJ_AROUND, 0, 0 },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 's' }, ACT_SURROUND_ADD, 0, 0 },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'd' }, ACT_SURROUND_DELETE, 0, 0 },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'r' }, ACT_SURROUND_REPLACE, 0, 0 },

    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'f' }, ACT_PICKER_FILES, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'b' }, ACT_PICKER_BUFFERS, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'd' }, ACT_PICKER_DIAGNOSTICS, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'e' }, ACT_TREE_FOCUS, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'w' }, ACT_PREFIX_WINDOW, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'k' }, ACT_LSP_HOVER, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'K' }, ACT_LSP_SIGNATURE, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'r' }, ACT_LSP_RENAME, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'a' }, ACT_LSP_CODE_ACTION, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, '=' }, ACT_LSP_FORMAT, 0, 0 },

    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'v' }, ACT_WIN_VSPLIT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'v' }, ACT_WIN_VSPLIT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 's' }, ACT_WIN_HSPLIT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 's' }, ACT_WIN_HSPLIT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'h' }, ACT_WIN_LEFT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'h' }, ACT_WIN_LEFT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'j' }, ACT_WIN_DOWN, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'j' }, ACT_WIN_DOWN, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'k' }, ACT_WIN_UP, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'k' }, ACT_WIN_UP, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'l' }, ACT_WIN_RIGHT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'l' }, ACT_WIN_RIGHT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'w' }, ACT_WIN_NEXT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'w' }, ACT_WIN_NEXT, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'q' }, ACT_WIN_CLOSE, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'q' }, ACT_WIN_CLOSE, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'o' }, ACT_WIN_ONLY, 0, 0 },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'o' }, ACT_WIN_ONLY, 0, 0 },

    { KEYMAP_NEXT, { KEY_CODEPOINT, 0, 'b' }, ACT_BUFFER_NEXT, 0, 0 },
    { KEYMAP_NEXT, { KEY_CODEPOINT, 0, 'd' }, ACT_DIAG_NEXT, 0, 0 },
    { KEYMAP_NEXT, { KEY_CODEPOINT, 0, 'g' }, ACT_GIT_HUNK_NEXT, 0, 0 },

    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'b' }, ACT_BUFFER_PREV, 0, 0 },
    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'd' }, ACT_DIAG_PREV, 0, 0 },
    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'g' }, ACT_GIT_HUNK_PREV, 0, 0 },

    { KEYMAP_INSERT, { KEY_ESC, 0, 0 }, ACT_ESCAPE, 0, 0 },
    { KEYMAP_INSERT, { KEY_ENTER, 0, 0 }, ACT_INSERT_NEWLINE, 0, 0 },
    { KEYMAP_INSERT, { KEY_TAB, 0, 0 }, ACT_INSERT_TAB, 0, 0 },
    { KEYMAP_INSERT, { KEY_BACKSPACE, 0, 0 }, ACT_DELETE_BACKWARD, 0, 0 },
    { KEYMAP_INSERT, { KEY_DELETE, 0, 0 }, ACT_DELETE_FORWARD, 0, 0 },
    { KEYMAP_INSERT, { KEY_LEFT, 0, 0 }, ACT_MOVE_LEFT, 0, 0 },
    { KEYMAP_INSERT, { KEY_RIGHT, 0, 0 }, ACT_MOVE_RIGHT, 0, 0 },
    { KEYMAP_INSERT, { KEY_UP, 0, 0 }, ACT_MOVE_UP, 0, 0 },
    { KEYMAP_INSERT, { KEY_DOWN, 0, 0 }, ACT_MOVE_DOWN, 0, 0 },
    { KEYMAP_INSERT, { KEY_HOME, 0, 0 }, ACT_GOTO_LINE_START, 0, 0 },
    { KEYMAP_INSERT, { KEY_END, 0, 0 }, ACT_GOTO_LINE_END, 0, 0 },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, 's' }, ACT_SAVE, 0, 0 },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, 'q' }, ACT_QUIT, 0, 0 },
    { KEYMAP_INSERT, { KEY_F2, 0, 0 }, ACT_TOGGLE_WRAP, 0, 0 },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, 'x' }, ACT_LSP_COMPLETE, 0, 0 },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, ' ' }, ACT_LSP_COMPLETE, 0, 0 },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, 'k' }, ACT_LSP_SIGNATURE, 0, 0 },
};

constexpr uint64_t DEFAULT_BINDING_COUNT = sizeof(DEFAULT_BINDINGS) / sizeof(DEFAULT_BINDINGS[0]);

typedef struct {
    const char* name;
    KeymapId id;
} KeymapIdEntry;

static const KeymapIdEntry KEYMAP_ID_TABLE[] = {
    { "goto", KEYMAP_GOTO },     { "insert", KEYMAP_INSERT }, { "match", KEYMAP_MATCH },
    { "next", KEYMAP_NEXT },     { "normal", KEYMAP_NORMAL }, { "prev", KEYMAP_PREV },
    { "select", KEYMAP_SELECT }, { "space", KEYMAP_SPACE },   { "window", KEYMAP_WINDOW },
};

constexpr uint32_t KEYMAP_ID_COUNT =
    (uint32_t)(sizeof(KEYMAP_ID_TABLE) / sizeof(KEYMAP_ID_TABLE[0]));

typedef struct {
    const char* name;
    Action action;
    const char* desc;
} ActionNameEntry;

static const ActionNameEntry ACTION_NAME_TABLE[] = {
    { "move_left", ACT_MOVE_LEFT, "Move each cursor one grapheme left" },
    { "move_right", ACT_MOVE_RIGHT, "Move each cursor one grapheme right" },
    { "move_up", ACT_MOVE_UP, "Move each cursor one line up" },
    { "move_down", ACT_MOVE_DOWN, "Move each cursor one line down" },
    { "page_up", ACT_PAGE_UP, "Scroll the cursor up by a page" },
    { "page_down", ACT_PAGE_DOWN, "Scroll the cursor down by a page" },
    { "word_next_start", ACT_WORD_NEXT_START, "Select to the start of the next word" },
    { "word_next_end", ACT_WORD_NEXT_END, "Select to the end of the next word" },
    { "word_prev_start", ACT_WORD_PREV_START, "Select back to the start of the previous word" },
    { "long_word_next_start", ACT_LONG_WORD_NEXT_START, "Select to the start of the next WORD" },
    { "long_word_next_end", ACT_LONG_WORD_NEXT_END, "Select to the end of the next WORD" },
    { "long_word_prev_start", ACT_LONG_WORD_PREV_START,
      "Select back to the start of the previous WORD" },
    { "find_next", ACT_FIND_NEXT, "Select up to and including the next typed character" },
    { "till_next", ACT_TILL_NEXT, "Select up to the next typed character" },
    { "find_prev", ACT_FIND_PREV, "Select back to and including the previous typed character" },
    { "till_prev", ACT_TILL_PREV, "Select back to the previous typed character" },
    { "select_line", ACT_SELECT_LINE, "Select the whole line, extending down on repeat" },
    { "goto_line", ACT_GOTO_LINE, "Go to the first line, or to line N with a count" },
    { "goto_last_line", ACT_GOTO_LAST_LINE, "Go to the last line" },
    { "goto_line_start", ACT_GOTO_LINE_START, "Go to the start of the line" },
    { "goto_line_end", ACT_GOTO_LINE_END, "Go to the end of the line" },
    { "goto_first_nonblank", ACT_GOTO_FIRST_NONBLANK,
      "Go to the first non-blank character of the line" },
    { "visual_down", ACT_VISUAL_DOWN, "Move down by one visual row" },
    { "visual_up", ACT_VISUAL_UP, "Move up by one visual row" },
    { "select_all", ACT_SELECT_ALL, "Select the whole buffer" },
    { "collapse", ACT_COLLAPSE, "Collapse each selection to its cursor" },
    { "keep_primary", ACT_KEEP_PRIMARY, "Keep only the primary selection" },
    { "flip", ACT_FLIP, "Swap the anchor and head of each selection" },
    { "copy_down", ACT_COPY_DOWN, "Copy the selection to the line below" },
    { "copy_up", ACT_COPY_UP, "Copy the selection to the line above" },
    { "match_bracket", ACT_MATCH_BRACKET, "Jump to the matching bracket" },
    { "textobj_inside", ACT_TEXTOBJ_INSIDE, "Select inside a text object" },
    { "textobj_around", ACT_TEXTOBJ_AROUND, "Select around a text object" },
    { "surround_add", ACT_SURROUND_ADD, "Surround the selection with a pair" },
    { "surround_delete", ACT_SURROUND_DELETE, "Delete the surrounding pair" },
    { "surround_replace", ACT_SURROUND_REPLACE, "Replace the surrounding pair" },
    { "delete", ACT_DELETE, "Delete the selection" },
    { "change", ACT_CHANGE, "Delete the selection and enter Insert mode" },
    { "yank", ACT_YANK, "Copy the selection to the register" },
    { "paste_after", ACT_PASTE_AFTER, "Paste after the selection" },
    { "paste_before", ACT_PASTE_BEFORE, "Paste before the selection" },
    { "undo", ACT_UNDO, "Undo the last change" },
    { "redo", ACT_REDO, "Redo the last undone change" },
    { "replace", ACT_REPLACE, "Replace each selected character with a typed one" },
    { "indent", ACT_INDENT, "Indent the selected lines" },
    { "dedent", ACT_DEDENT, "Dedent the selected lines" },
    { "insert", ACT_INSERT, "Insert before the selection" },
    { "append", ACT_APPEND, "Insert after the selection" },
    { "insert_line_start", ACT_INSERT_LINE_START, "Insert at the start of the line" },
    { "append_line_end", ACT_APPEND_LINE_END, "Insert at the end of the line" },
    { "open_below", ACT_OPEN_BELOW, "Open a new line below and insert" },
    { "open_above", ACT_OPEN_ABOVE, "Open a new line above and insert" },
    { "toggle_select", ACT_TOGGLE_SELECT, "Toggle sticky Select mode" },
    { "escape", ACT_ESCAPE, "Leave the current mode or cancel a pending key" },
    { "prefix_goto", ACT_PREFIX_GOTO, "Open the goto menu" },
    { "prefix_match", ACT_PREFIX_MATCH, "Open the match menu" },
    { "prefix_space", ACT_PREFIX_SPACE, "Open the space menu" },
    { "prefix_window", ACT_PREFIX_WINDOW, "Open the window menu" },
    { "prefix_next", ACT_PREFIX_NEXT, "Open the next menu" },
    { "prefix_prev", ACT_PREFIX_PREV, "Open the previous menu" },
    { "buffer_next", ACT_BUFFER_NEXT, "Go to the next buffer" },
    { "buffer_prev", ACT_BUFFER_PREV, "Go to the previous buffer" },
    { "win_vsplit", ACT_WIN_VSPLIT, "Split the window vertically" },
    { "win_hsplit", ACT_WIN_HSPLIT, "Split the window horizontally" },
    { "win_left", ACT_WIN_LEFT, "Focus the window to the left" },
    { "win_down", ACT_WIN_DOWN, "Focus the window below" },
    { "win_up", ACT_WIN_UP, "Focus the window above" },
    { "win_right", ACT_WIN_RIGHT, "Focus the window to the right" },
    { "win_next", ACT_WIN_NEXT, "Focus the next window" },
    { "win_close", ACT_WIN_CLOSE, "Close the window" },
    { "win_only", ACT_WIN_ONLY, "Close every other window" },
    { "select_register", ACT_SELECT_REGISTER, "Choose the register for the next command" },
    { "insert_newline", ACT_INSERT_NEWLINE, "Insert a line break" },
    { "insert_tab", ACT_INSERT_TAB, "Insert a tab or indentation" },
    { "delete_backward", ACT_DELETE_BACKWARD, "Delete the character before the cursor" },
    { "delete_forward", ACT_DELETE_FORWARD, "Delete the character after the cursor" },
    { "save", ACT_SAVE, "Save the buffer" },
    { "quit", ACT_QUIT, "Quit the editor, asking about unsaved changes" },
    { "toggle_wrap", ACT_TOGGLE_WRAP, "Toggle soft wrapping in this view" },
    { "enter_command", ACT_ENTER_COMMAND, "Open the command prompt" },
    { "picker_files", ACT_PICKER_FILES, "Open the file picker" },
    { "picker_buffers", ACT_PICKER_BUFFERS, "Open the buffer picker" },
    { "picker_diagnostics", ACT_PICKER_DIAGNOSTICS, "Open the diagnostics picker" },
    { "diag_next", ACT_DIAG_NEXT, "Go to the next diagnostic" },
    { "diag_prev", ACT_DIAG_PREV, "Go to the previous diagnostic" },
    { "git_hunk_next", ACT_GIT_HUNK_NEXT, "Go to the next changed hunk" },
    { "git_hunk_prev", ACT_GIT_HUNK_PREV, "Go to the previous changed hunk" },
    { "lsp_hover", ACT_LSP_HOVER, "Show hover information" },
    { "lsp_definition", ACT_LSP_DEFINITION, "Go to the definition" },
    { "lsp_declaration", ACT_LSP_DECLARATION, "Go to the declaration" },
    { "lsp_type_definition", ACT_LSP_TYPE_DEFINITION, "Go to the type definition" },
    { "lsp_references", ACT_LSP_REFERENCES, "List the references" },
    { "lsp_implementation", ACT_LSP_IMPLEMENTATION, "Go to the implementation" },
    { "lsp_complete", ACT_LSP_COMPLETE, "Open the completion popup" },
    { "lsp_signature", ACT_LSP_SIGNATURE, "Show the signature help" },
    { "lsp_format", ACT_LSP_FORMAT, "Format the buffer" },
    { "lsp_rename", ACT_LSP_RENAME, "Rename the symbol" },
    { "lsp_code_action", ACT_LSP_CODE_ACTION, "List the code actions" },
    { "jump_back", ACT_JUMP_BACK, "Jump back in the jump list" },
    { "jump_forward", ACT_JUMP_FORWARD, "Jump forward in the jump list" },
    { "tree_focus", ACT_TREE_FOCUS, "Show and focus the file tree, or return focus" },
    { "search_forward", ACT_SEARCH_FORWARD, "Search forward" },
    { "search_backward", ACT_SEARCH_BACKWARD, "Search backward" },
    { "search_next", ACT_SEARCH_NEXT, "Go to the next search match" },
    { "search_prev", ACT_SEARCH_PREV, "Go to the previous search match" },
    { "search_selection", ACT_SEARCH_SELECTION, "Search for the selected text" },
    { "select_regex", ACT_SELECT_REGEX, "Select the matches of a regex within the selection" },
    { "split_regex", ACT_SPLIT_REGEX, "Split the selection on a regex" },
    { "keep_matching", ACT_KEEP_MATCHING, "Keep selections that match a regex" },
    { "remove_matching", ACT_REMOVE_MATCHING, "Remove selections that match a regex" },
    { "cancel", ACT_CANCEL, "Cancel the running search, filter or job" },
    { "pipe", ACT_PIPE, "Replace the selection with a shell command's output" },
    { "insert_output", ACT_INSERT_OUTPUT, "Insert a shell command's output before the selection" },
    { "append_output", ACT_APPEND_OUTPUT, "Insert a shell command's output after the selection" },
};

constexpr uint64_t ACTION_NAME_COUNT = sizeof(ACTION_NAME_TABLE) / sizeof(ACTION_NAME_TABLE[0]);

typedef struct {
    const char* name;
    KeyCode code;
    uint32_t codepoint;
} NamedKeySpec;

static const NamedKeySpec NAMED_KEY_TABLE[] = {
    { "space", KEY_CODEPOINT, ' ' },
    { "esc", KEY_ESC, 0 },
    { "escape", KEY_ESC, 0 },
    { "cr", KEY_ENTER, 0 },
    { "enter", KEY_ENTER, 0 },
    { "tab", KEY_TAB, 0 },
    { "bs", KEY_BACKSPACE, 0 },
    { "backspace", KEY_BACKSPACE, 0 },
    { "del", KEY_DELETE, 0 },
    { "delete", KEY_DELETE, 0 },
    { "ins", KEY_INSERT, 0 },
    { "insert", KEY_INSERT, 0 },
    { "up", KEY_UP, 0 },
    { "down", KEY_DOWN, 0 },
    { "left", KEY_LEFT, 0 },
    { "right", KEY_RIGHT, 0 },
    { "home", KEY_HOME, 0 },
    { "end", KEY_END, 0 },
    { "pgup", KEY_PAGE_UP, 0 },
    { "pageup", KEY_PAGE_UP, 0 },
    { "pgdn", KEY_PAGE_DOWN, 0 },
    { "pagedown", KEY_PAGE_DOWN, 0 },
    { "f1", KEY_F1, 0 },
    { "f2", KEY_F2, 0 },
    { "f3", KEY_F3, 0 },
    { "f4", KEY_F4, 0 },
    { "f5", KEY_F5, 0 },
    { "f6", KEY_F6, 0 },
    { "f7", KEY_F7, 0 },
    { "f8", KEY_F8, 0 },
    { "f9", KEY_F9, 0 },
    { "f10", KEY_F10, 0 },
    { "f11", KEY_F11, 0 },
    { "f12", KEY_F12, 0 },
    { "lt", KEY_CODEPOINT, '<' },
};

constexpr uint64_t NAMED_KEY_COUNT = sizeof(NAMED_KEY_TABLE) / sizeof(NAMED_KEY_TABLE[0]);

static bool chord_eq(KeyChord a, KeyChord b) {
    return a.code == b.code && a.mods == b.mods && a.codepoint == b.codepoint;
}

static KeyBinding* bindings_mut(Keymap* km) {
    return (KeyBinding*)km->bindings.data;
}

uint64_t keymap_count(const Keymap* km) {
    assert(km != nullptr);
    return km->bindings.len / (uint64_t)sizeof(KeyBinding);
}

static const KeyBinding* find_binding(const Keymap* km, KeymapId map, KeyChord chord) {
    const KeyBinding* items = (const KeyBinding*)km->bindings.data;
    uint64_t count = keymap_count(km);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].map == map && chord_eq(items[i].chord, chord)) {
            return &items[i];
        }
    }
    return nullptr;
}

static KeyChord normalize_chord(KeyChord chord) {
    if (chord.code != KEY_CODEPOINT) {
        return chord;
    }
    constexpr uint8_t OTHER_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if ((chord.mods & KEY_MOD_CTRL) != 0 && chord.codepoint >= 'A' && chord.codepoint <= 'Z') {
        chord.codepoint += 'a' - 'A';
    }
    if ((chord.mods & OTHER_MODS) == 0 && chord.codepoint > ' ') {
        if ((chord.mods & KEY_MOD_SHIFT) != 0 && chord.codepoint >= 'a' && chord.codepoint <= 'z') {
            chord.codepoint -= 'a' - 'A';
        }
        chord.mods = u8_from_u32((uint32_t)chord.mods & ~(uint32_t)KEY_MOD_SHIFT);
    }
    return chord;
}

KeyChord keymap_chord_from_event(const InputEvent* ev) {
    assert(ev != nullptr);
    KeyChord chord = { .code = ev->code, .mods = ev->mods };
    if (ev->code != KEY_CODEPOINT) {
        return chord;
    }
    chord.codepoint = ev->codepoint;
    constexpr uint8_t OTHER_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if ((chord.mods & OTHER_MODS) == 0 && ev->codepoint > ' ') {
        chord.mods = u8_from_u32((uint32_t)chord.mods & ~(uint32_t)KEY_MOD_SHIFT);
    }
    if ((chord.mods & KEY_MOD_CTRL) != 0 && chord.codepoint >= 'A' && chord.codepoint <= 'Z') {
        chord.codepoint += 'a' - 'A';
    }
    return chord;
}

[[nodiscard]] ExecStatus keymap_init_default(Keymap* km) {
    assert(km != nullptr);
    heap_buf_init(&km->bindings);
    heap_buf_init(&km->cmd_pool);
    ExecStatus st = heap_buf_append(
        &km->bindings, DEFAULT_BINDINGS, DEFAULT_BINDING_COUNT * (uint64_t)sizeof(KeyBinding)
    );
    if (st != STATUS_OK) {
        heap_buf_destroy(&km->bindings);
        heap_buf_destroy(&km->cmd_pool);
    }
    return st;
}

void keymap_destroy(Keymap* km) {
    assert(km != nullptr);
    heap_buf_destroy(&km->bindings);
    heap_buf_destroy(&km->cmd_pool);
}

[[nodiscard]] ExecStatus keymap_bind(Keymap* km, KeymapId map, KeyChord chord, Action action) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    if (found != nullptr) {
        KeyBinding* items = bindings_mut(km);
        uint64_t idx = (uint64_t)(found - items);
        items[idx].action = action;
        items[idx].cmd_off = 0;
        items[idx].cmd_len = 0;
        return STATUS_OK;
    }
    KeyBinding binding = { .map = map, .chord = chord, .action = action };
    return heap_buf_append(&km->bindings, &binding, (uint64_t)sizeof(binding));
}

[[nodiscard]] ExecStatus keymap_bind_command(
    Keymap* km,
    KeymapId map,
    KeyChord chord,
    ByteSlice command
) {
    assert(km != nullptr);
    if (command.len > UINT32_MAX || km->cmd_pool.len > (uint64_t)UINT32_MAX - command.len) {
        return STATUS_ERR_OVERFLOW;
    }
    uint32_t off = u32_from_u64(km->cmd_pool.len);
    uint32_t len = u32_from_u64(command.len);
    if (command.len > 0) {
        ExecStatus st = heap_buf_append(&km->cmd_pool, command.ptr, command.len);
        if (st != STATUS_OK) {
            return st;
        }
    }
    const KeyBinding* found = find_binding(km, map, chord);
    if (found != nullptr) {
        KeyBinding* items = bindings_mut(km);
        uint64_t idx = (uint64_t)(found - items);
        items[idx].action = ACT_EX_COMMAND;
        items[idx].cmd_off = off;
        items[idx].cmd_len = len;
        return STATUS_OK;
    }
    KeyBinding binding = {
        .map = map,
        .chord = chord,
        .action = ACT_EX_COMMAND,
        .cmd_off = off,
        .cmd_len = len,
    };
    return heap_buf_append(&km->bindings, &binding, (uint64_t)sizeof(binding));
}

bool keymap_unbind(Keymap* km, KeymapId map, KeyChord chord) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    if (found == nullptr) {
        return false;
    }
    KeyBinding* items = bindings_mut(km);
    uint64_t idx = (uint64_t)(found - items);
    uint64_t count = keymap_count(km);
    core_memmove(&items[idx], &items[idx + 1U], (count - idx - 1U) * (uint64_t)sizeof(KeyBinding));
    km->bindings.len -= (uint64_t)sizeof(KeyBinding);
    return true;
}

Action keymap_lookup(const Keymap* km, KeymapId map, KeyChord chord) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    return found != nullptr ? found->action : ACT_NONE;
}

KeyLookupResult keymap_lookup_binding(const Keymap* km, KeymapId map, KeyChord chord) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    if (found == nullptr) {
        return (KeyLookupResult){ .action = ACT_NONE, .command = slice_empty() };
    }
    if (found->action == ACT_EX_COMMAND) {
        ByteSlice cmd = slice_from_parts(km->cmd_pool.data + found->cmd_off, found->cmd_len);
        return (KeyLookupResult){ .action = ACT_EX_COMMAND, .command = cmd };
    }
    return (KeyLookupResult){ .action = found->action, .command = slice_empty() };
}

ByteSlice keymap_action_name(Action action) {
    for (uint64_t i = 0; i < ACTION_NAME_COUNT; i += 1U) {
        if (ACTION_NAME_TABLE[i].action == action) {
            return slice_from_cstr(ACTION_NAME_TABLE[i].name);
        }
    }
    return action == ACT_EX_COMMAND ? slice_from_cstr("ex_command") : slice_empty();
}

ByteSlice keymap_action_desc(Action action) {
    for (uint64_t i = 0; i < ACTION_NAME_COUNT; i += 1U) {
        if (ACTION_NAME_TABLE[i].action == action) {
            return slice_from_cstr(ACTION_NAME_TABLE[i].desc);
        }
    }
    return action == ACT_EX_COMMAND ? slice_from_cstr("Run a command") : slice_empty();
}

uint32_t keymap_action_count(void) {
    return (uint32_t)ACTION_NAME_COUNT;
}

ByteSlice keymap_action_name_at(uint32_t index) {
    assert(index < ACTION_NAME_COUNT);
    return slice_from_cstr(ACTION_NAME_TABLE[index].name);
}

uint32_t keymap_action_table_count(void) {
    return (uint32_t)ACTION_NAME_COUNT;
}

Action keymap_action_table_at(uint32_t index) {
    assert(index < ACTION_NAME_COUNT);
    return ACTION_NAME_TABLE[index].action;
}

bool keymap_binding_at(const Keymap* km, uint64_t index, KeyBinding* out) {
    assert(km != nullptr);
    assert(out != nullptr);
    if (index >= keymap_count(km)) {
        return false;
    }
    *out = ((const KeyBinding*)km->bindings.data)[index];
    return true;
}

ByteSlice keymap_binding_command(const Keymap* km, const KeyBinding* binding) {
    assert(km != nullptr);
    if (binding->action != ACT_EX_COMMAND) {
        return slice_empty();
    }
    return slice_from_parts(km->cmd_pool.data + binding->cmd_off, binding->cmd_len);
}

typedef struct {
    KeyCode code;
    const char* name;
} KeyDisplay;

static const KeyDisplay KEY_DISPLAY_TABLE[] = {
    { KEY_ESC, "Esc" },      { KEY_ENTER, "Enter" },    { KEY_TAB, "Tab" },
    { KEY_BACKSPACE, "BS" }, { KEY_DELETE, "Del" },     { KEY_INSERT, "Ins" },
    { KEY_UP, "Up" },        { KEY_DOWN, "Down" },      { KEY_LEFT, "Left" },
    { KEY_RIGHT, "Right" },  { KEY_HOME, "Home" },      { KEY_END, "End" },
    { KEY_PAGE_UP, "PgUp" }, { KEY_PAGE_DOWN, "PgDn" }, { KEY_F1, "F1" },
    { KEY_F2, "F2" },        { KEY_F3, "F3" },          { KEY_F4, "F4" },
    { KEY_F5, "F5" },        { KEY_F6, "F6" },          { KEY_F7, "F7" },
    { KEY_F8, "F8" },        { KEY_F9, "F9" },          { KEY_F10, "F10" },
    { KEY_F11, "F11" },      { KEY_F12, "F12" },
};

static uint32_t put_text(uint8_t* out, uint32_t cap, uint32_t len, ByteSlice text) {
    for (uint64_t i = 0; i < text.len && len < cap; i += 1U) {
        out[len] = text.ptr[i];
        len += 1U;
    }
    return len;
}

uint32_t keymap_format_chord(KeyChord chord, uint8_t* out, uint32_t cap) {
    assert(out != nullptr);
    uint32_t len = 0;
    if ((chord.mods & KEY_MOD_CTRL) != 0) {
        len = put_text(out, cap, len, slice_from_cstr("Ctrl-"));
    }
    if ((chord.mods & KEY_MOD_ALT) != 0) {
        len = put_text(out, cap, len, slice_from_cstr("Alt-"));
    }
    if ((chord.mods & KEY_MOD_SHIFT) != 0) {
        len = put_text(out, cap, len, slice_from_cstr("Shift-"));
    }
    if ((chord.mods & KEY_MOD_SUPER) != 0) {
        len = put_text(out, cap, len, slice_from_cstr("Super-"));
    }
    if (chord.code == KEY_CODEPOINT) {
        if (chord.codepoint == ' ') {
            return put_text(out, cap, len, slice_from_cstr("Space"));
        }
        uint8_t bytes[4];
        uint8_t n = utf8_encode(chord.codepoint, bytes);
        return put_text(out, cap, len, slice_from_parts(bytes, n));
    }
    for (uint64_t i = 0; i < sizeof(KEY_DISPLAY_TABLE) / sizeof(KEY_DISPLAY_TABLE[0]); i += 1U) {
        if (KEY_DISPLAY_TABLE[i].code == chord.code) {
            return put_text(out, cap, len, slice_from_cstr(KEY_DISPLAY_TABLE[i].name));
        }
    }
    return len;
}

bool keymap_id_from_name(ByteSlice name, KeymapId* out) {
    assert(out != nullptr);
    for (uint32_t i = 0; i < KEYMAP_ID_COUNT; i += 1U) {
        if (slice_eq(name, slice_from_cstr(KEYMAP_ID_TABLE[i].name))) {
            *out = KEYMAP_ID_TABLE[i].id;
            return true;
        }
    }
    return false;
}

uint32_t keymap_id_count(void) {
    return KEYMAP_ID_COUNT;
}

ByteSlice keymap_id_name(uint32_t index) {
    assert(index < KEYMAP_ID_COUNT);
    return slice_from_cstr(KEYMAP_ID_TABLE[index].name);
}

bool keymap_action_from_name(ByteSlice name, Action* out) {
    assert(out != nullptr);
    for (uint64_t i = 0; i < ACTION_NAME_COUNT; i += 1U) {
        if (slice_eq(name, slice_from_cstr(ACTION_NAME_TABLE[i].name))) {
            *out = ACTION_NAME_TABLE[i].action;
            return true;
        }
    }
    return false;
}

static uint8_t ascii_lower(uint8_t ch) {
    if (ch >= 'A' && ch <= 'Z') {
        return u8_from_u32((uint32_t)ch + ('a' - 'A'));
    }
    return ch;
}

static bool ascii_ieq(ByteSlice a, const char* b) {
    ByteSlice sb = slice_from_cstr(b);
    if (a.len != sb.len) {
        return false;
    }
    for (uint64_t i = 0; i < a.len; i += 1U) {
        if (ascii_lower(a.ptr[i]) != ascii_lower(sb.ptr[i])) {
            return false;
        }
    }
    return true;
}

static bool parse_bracketed_chord(ByteSlice inner, KeyChord* out) {
    uint8_t mods = 0;
    while (inner.len >= 2U && inner.ptr[1] == '-') {
        uint8_t m = ascii_lower(inner.ptr[0]);
        if (m == 'c') {
            mods = u8_from_u32((uint32_t)mods | KEY_MOD_CTRL);
        } else if (m == 'a') {
            mods = u8_from_u32((uint32_t)mods | KEY_MOD_ALT);
        } else if (m == 's') {
            mods = u8_from_u32((uint32_t)mods | KEY_MOD_SHIFT);
        } else {
            return false;
        }
        inner = slice_drop(inner, 2);
    }
    if (inner.len == 0) {
        return false;
    }
    for (uint64_t i = 0; i < NAMED_KEY_COUNT; i += 1U) {
        if (ascii_ieq(inner, NAMED_KEY_TABLE[i].name)) {
            *out = normalize_chord((KeyChord){
                .code = NAMED_KEY_TABLE[i].code,
                .mods = mods,
                .codepoint = NAMED_KEY_TABLE[i].codepoint,
            });
            return true;
        }
    }
    TextToken tok = { 0 };
    if (!utf8_decode_next(inner, 0, &tok) || tok.is_raw_byte || tok.byte_len != inner.len) {
        return false;
    }
    *out = normalize_chord((KeyChord){
        .code = KEY_CODEPOINT,
        .mods = mods,
        .codepoint = tok.codepoint,
    });
    return true;
}

static bool parse_one_chord(ByteSlice spec, uint64_t* pos, KeyChord* out) {
    if (*pos >= spec.len) {
        return false;
    }
    if (spec.ptr[*pos] == '<') {
        uint64_t close = *pos + 1U;
        while (close < spec.len && spec.ptr[close] != '>') {
            close += 1U;
        }
        if (close >= spec.len || close == *pos + 1U) {
            return false;
        }
        ByteSlice inner = slice_sub(spec, *pos + 1U, close);
        if (!parse_bracketed_chord(inner, out)) {
            return false;
        }
        *pos = close + 1U;
        return true;
    }
    TextToken tok = { 0 };
    if (!utf8_decode_next(spec, *pos, &tok) || tok.is_raw_byte) {
        return false;
    }
    *out = normalize_chord((KeyChord){
        .code = KEY_CODEPOINT,
        .mods = 0,
        .codepoint = tok.codepoint,
    });
    *pos += tok.byte_len;
    return true;
}

bool keymap_parse_lhs(KeymapId base_map, ByteSlice spec, KeymapId* out_map, KeyChord* out_chord) {
    assert(out_map != nullptr);
    assert(out_chord != nullptr);
    uint64_t pos = 0;
    KeyChord first = { 0 };
    if (!parse_one_chord(spec, &pos, &first)) {
        return false;
    }
    if (pos == spec.len) {
        *out_map = base_map;
        *out_chord = first;
        return true;
    }
    if (base_map != KEYMAP_NORMAL && base_map != KEYMAP_SELECT) {
        return false;
    }
    KeyChord second = { 0 };
    if (!parse_one_chord(spec, &pos, &second) || pos != spec.len) {
        return false;
    }
    if (chord_eq(first, (KeyChord){ KEY_CODEPOINT, 0, ' ' })) {
        *out_map = KEYMAP_SPACE;
    } else if (chord_eq(first, (KeyChord){ KEY_CODEPOINT, 0, 'g' })) {
        *out_map = KEYMAP_GOTO;
    } else if (chord_eq(first, (KeyChord){ KEY_CODEPOINT, 0, 'm' })) {
        *out_map = KEYMAP_MATCH;
    } else if (chord_eq(first, (KeyChord){ KEY_CODEPOINT, KEY_MOD_CTRL, 'w' })) {
        *out_map = KEYMAP_WINDOW;
    } else if (chord_eq(first, (KeyChord){ KEY_CODEPOINT, 0, ']' })) {
        *out_map = KEYMAP_NEXT;
    } else if (chord_eq(first, (KeyChord){ KEY_CODEPOINT, 0, '[' })) {
        *out_map = KEYMAP_PREV;
    } else {
        return false;
    }
    *out_chord = second;
    return true;
}
