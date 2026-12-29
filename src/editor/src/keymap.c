/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#include "keymap.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"
#include "text/utf8.h"

#include <assert.h>

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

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
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, 'o' }, ACT_AST_EXPAND, 0, 0 },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, 'i' }, ACT_AST_SHRINK, 0, 0 },

    { KEYMAP_SELECT, { KEY_CODEPOINT, KEY_MOD_ALT, 'o' }, ACT_AST_EXPAND, 0, 0 },
    { KEYMAP_SELECT, { KEY_CODEPOINT, KEY_MOD_ALT, 'i' }, ACT_AST_SHRINK, 0, 0 },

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
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, '/' }, ACT_PICKER_GREP, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'd' }, ACT_PICKER_DIAGNOSTICS, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'e' }, ACT_TREE_FOCUS, 0, 0 },
    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'g' }, ACT_PREFIX_GIT, 0, 0 },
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
    { KEYMAP_NEXT, { KEY_CODEPOINT, 0, 'f' }, ACT_NEXT_FUNC, 0, 0 },
    { KEYMAP_NEXT, { KEY_CODEPOINT, 0, 'c' }, ACT_NEXT_CLASS, 0, 0 },

    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'b' }, ACT_BUFFER_PREV, 0, 0 },
    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'd' }, ACT_DIAG_PREV, 0, 0 },
    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'g' }, ACT_GIT_HUNK_PREV, 0, 0 },
    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'f' }, ACT_PREV_FUNC, 0, 0 },
    { KEYMAP_PREV, { KEY_CODEPOINT, 0, 'c' }, ACT_PREV_CLASS, 0, 0 },

    { KEYMAP_GIT, { KEY_CODEPOINT, 0, 'p' }, ACT_GIT_PREVIEW, 0, 0 },
    { KEYMAP_GIT, { KEY_CODEPOINT, 0, 's' }, ACT_GIT_STAGE, 0, 0 },
    { KEYMAP_GIT, { KEY_CODEPOINT, 0, 'r' }, ACT_GIT_REVERT, 0, 0 },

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

static constexpr u64 DEFAULT_BINDING_COUNT = sizeof(DEFAULT_BINDINGS) / sizeof(DEFAULT_BINDINGS[0]);

typedef struct {
    const char* name;
    KeymapId id;
} KeymapIdEntry;

static const KeymapIdEntry KEYMAP_ID_TABLE[] = {
    { "git", KEYMAP_GIT },       { "goto", KEYMAP_GOTO },     { "insert", KEYMAP_INSERT },
    { "match", KEYMAP_MATCH },   { "next", KEYMAP_NEXT },     { "normal", KEYMAP_NORMAL },
    { "prev", KEYMAP_PREV },     { "select", KEYMAP_SELECT }, { "space", KEYMAP_SPACE },
    { "window", KEYMAP_WINDOW },
};

static constexpr u32 KEYMAP_ID_COUNT =
    static_cast(u32, sizeof(KEYMAP_ID_TABLE) / sizeof(KEYMAP_ID_TABLE[0]));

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
    { "prefix_git", ACT_PREFIX_GIT, "Open the git hunk menu" },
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
    { "picker_grep", ACT_PICKER_GREP, "Open live workspace grep" },
    { "picker_diagnostics", ACT_PICKER_DIAGNOSTICS, "Open the diagnostics picker" },
    { "diag_next", ACT_DIAG_NEXT, "Go to the next diagnostic" },
    { "diag_prev", ACT_DIAG_PREV, "Go to the previous diagnostic" },
    { "git_hunk_next", ACT_GIT_HUNK_NEXT, "Go to the next changed hunk" },
    { "git_hunk_prev", ACT_GIT_HUNK_PREV, "Go to the previous changed hunk" },
    { "git_preview", ACT_GIT_PREVIEW, "Preview the git hunk at the cursor" },
    { "git_stage", ACT_GIT_STAGE, "Stage the git hunk at the cursor" },
    { "git_revert", ACT_GIT_REVERT, "Revert the git hunk at the cursor" },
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
    { "ast_expand", ACT_AST_EXPAND, "Expand selection to enclosing syntax node" },
    { "ast_shrink", ACT_AST_SHRINK, "Shrink selection to previous or inner syntax node" },
    { "next_func", ACT_NEXT_FUNC, "Go to the next function" },
    { "prev_func", ACT_PREV_FUNC, "Go to the previous function" },
    { "next_class", ACT_NEXT_CLASS, "Go to the next class or type" },
    { "prev_class", ACT_PREV_CLASS, "Go to the previous class or type" },
};

static constexpr u64 ACTION_NAME_COUNT = sizeof(ACTION_NAME_TABLE) / sizeof(ACTION_NAME_TABLE[0]);

typedef struct {
    const char* name;
    KeyCode code;
    u32 codepoint;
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

static constexpr u64 NAMED_KEY_COUNT = sizeof(NAMED_KEY_TABLE) / sizeof(NAMED_KEY_TABLE[0]);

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

static constexpr u64 KEY_DISPLAY_COUNT = sizeof(KEY_DISPLAY_TABLE) / sizeof(KEY_DISPLAY_TABLE[0]);

typedef struct {
    u8 flag;
    const char* prefix;
} ModDisplay;

static const ModDisplay MOD_DISPLAY_TABLE[] = {
    { KEY_MOD_CTRL, "Ctrl-" },
    { KEY_MOD_ALT, "Alt-" },
    { KEY_MOD_SHIFT, "Shift-" },
    { KEY_MOD_SUPER, "Super-" },
};

static constexpr u64 MOD_DISPLAY_COUNT = sizeof(MOD_DISPLAY_TABLE) / sizeof(MOD_DISPLAY_TABLE[0]);

typedef struct {
    KeyChord chord;
    KeymapId map;
} PrefixMapEntry;

static const PrefixMapEntry PREFIX_MAP_TABLE[] = {
    { { KEY_CODEPOINT, 0, ' ' }, KEYMAP_SPACE },
    { { KEY_CODEPOINT, 0, 'g' }, KEYMAP_GOTO },
    { { KEY_CODEPOINT, 0, 'm' }, KEYMAP_MATCH },
    { { KEY_CODEPOINT, KEY_MOD_CTRL, 'w' }, KEYMAP_WINDOW },
    { { KEY_CODEPOINT, 0, ']' }, KEYMAP_NEXT },
    { { KEY_CODEPOINT, 0, '[' }, KEYMAP_PREV },
};

static constexpr u64 PREFIX_MAP_COUNT = sizeof(PREFIX_MAP_TABLE) / sizeof(PREFIX_MAP_TABLE[0]);

/**
 * reports whether two key chords have identical key codes, modifier masks, and
 * codepoints.
 *
 * @param first first key chord to compare.
 * @param second second key chord to compare.
 * @return true when all chord fields match.
 */
[[nodiscard]] static bool chord_eq(KeyChord first, KeyChord second) {
    return first.code == second.code && first.mods == second.mods
           && first.codepoint == second.codepoint;
}

/**
 * returns a mutable pointer to the contiguous array of key bindings stored in
 * the keymap.
 *
 * @param keymap keymap instance to access, must not be null.
 * @return mutable pointer to the first binding entry.
 */
[[nodiscard]] static KeyBinding* bindings_mut(Keymap* keymap) {
    assert(keymap != nullptr);

    return reinterpret_cast(
        KeyBinding*, reinterpret_cast(void*, byte_buffer_mutable_data(keymap->bindings))
    );
}

/**
 * finds an existing binding matching the given map and key chord.
 *
 * @param keymap keymap to search, must not be null.
 * @param map keymap mode or prefix table to match.
 * @param chord normalized key chord to match.
 * @return pointer to the matching binding, or null when not present.
 */
[[nodiscard]] static const KeyBinding* find_binding(
    const Keymap* keymap,
    KeymapId map,
    KeyChord chord
) {
    assert(keymap != nullptr);

    const KeyBinding* items = reinterpret_cast(
        const KeyBinding*, reinterpret_cast(const void*, byte_buffer_data(keymap->bindings))
    );
    const u64 count = keymap_count(keymap);
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].map == map && chord_eq(items[index].chord, chord)) {
            return &items[index];
        }
    }
    return nullptr;
}

/**
 * canonicalizes a key chord by folding control uppercase ASCII letters to
 * lowercase and dropping redundant shift modifiers from printable codepoints.
 *
 * @param chord raw key chord to normalize.
 * @param uppercase_shifted true when shift should also uppercase lowercase ASCII letters.
 * @return canonicalized key chord.
 */
[[nodiscard]] static KeyChord normalize_chord(KeyChord chord, bool uppercase_shifted) {
    if (chord.code != KEY_CODEPOINT) {
        return chord;
    }

    constexpr u8 OTHER_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    const bool ctrl_upper =
        (chord.mods & KEY_MOD_CTRL) != 0 && chord.codepoint >= 'A' && chord.codepoint <= 'Z';
    if (ctrl_upper) {
        chord.codepoint += 'a' - 'A';
    }

    const bool strip_shift = (chord.mods & OTHER_MODS) == 0 && chord.codepoint > ' ';
    if (strip_shift) {
        const bool lower_shifted = uppercase_shifted && (chord.mods & KEY_MOD_SHIFT) != 0
                                   && chord.codepoint >= 'a' && chord.codepoint <= 'z';
        if (lower_shifted) {
            chord.codepoint -= 'a' - 'A';
        }
        chord.mods = u8_from_u32(static_cast(u32, chord.mods) & ~static_cast(u32, KEY_MOD_SHIFT));
    }
    return chord;
}

/**
 * inserts or updates a binding entry in the keymap table.
 *
 * @param keymap keymap to update, must not be null.
 * @param entry binding entry to insert or update in place.
 * @return success on update or append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus upsert_binding(Keymap* keymap, KeyBinding entry) {
    assert(keymap != nullptr);

    const KeyBinding* found = find_binding(keymap, entry.map, entry.chord);
    if (found != nullptr) {
        KeyBinding* items = bindings_mut(keymap);
        const u64 index = static_cast(u64, found - items);
        items[index].action = entry.action;
        items[index].cmd_off = entry.cmd_off;
        items[index].cmd_len = entry.cmd_len;
        return STATUS_OK;
    }

    TRY(ensure_buf(&keymap->bindings, keymap->allocator));
    return byte_buffer_append(
        keymap->bindings, slice_from_parts(reinterpret_cast(const u8*, &entry), sizeof(entry))
    );
}

/**
 * locates the metadata entry for a named editor action.
 *
 * @param action action identifier to look up.
 * @return matching action table entry, or null when the action has no table entry.
 */
[[nodiscard]] static const ActionNameEntry* find_action_entry(Action action) {
    for (u64 index = 0; index < ACTION_NAME_COUNT; index += 1U) {
        if (ACTION_NAME_TABLE[index].action == action) {
            return &ACTION_NAME_TABLE[index];
        }
    }
    return nullptr;
}

/**
 * appends a slice into a fixed-capacity destination buffer without overflowing.
 *
 * @param output destination buffer, must not be null.
 * @param capacity total byte capacity of the destination buffer.
 * @param length current byte offset in the destination buffer.
 * @param text source slice to copy.
 * @return updated byte length written to the destination buffer.
 */
[[nodiscard]] static u32 put_text(u8* output, u32 capacity, u32 length, ByteSlice text) {
    assert(output != nullptr);
    assert(text.len == 0 || text.ptr != nullptr);

    for (u64 index = 0; index < text.len && length < capacity; index += 1U) {
        output[length] = text.ptr[index];
        length += 1U;
    }
    return length;
}

/**
 * converts an uppercase ASCII byte to lowercase and leaves other bytes
 * unchanged.
 *
 * @param byte input byte to convert.
 * @return lowercase ASCII byte when uppercase, otherwise the original byte.
 */
[[nodiscard]] static u8 ascii_lower(u8 byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return u8_from_u32(static_cast(u32, byte) + ('a' - 'A'));
    }
    return byte;
}

/**
 * compares a byte slice against an ASCII string literal case-insensitively.
 *
 * @param slice input byte slice to compare.
 * @param literal zero-terminated ASCII string literal, must not be null.
 * @return true when both strings have equal length and ASCII case-folded bytes.
 */
[[nodiscard]] static bool ascii_ieq(ByteSlice slice, const char* literal) {
    assert(literal != nullptr);

    const ByteSlice other = slice_from_cstr(literal);
    if (slice.len != other.len) {
        return false;
    }
    for (u64 index = 0; index < slice.len; index += 1U) {
        if (ascii_lower(slice.ptr[index]) != ascii_lower(other.ptr[index])) {
            return false;
        }
    }
    return true;
}

/**
 * parses the contents inside an angle-bracket key specification into a
 * normalized key chord.
 *
 * @param inner slice between the opening and closing angle brackets.
 * @param out_chord destination for the parsed key chord, must not be null.
 * @return true when the modifiers and key name or scalar are valid.
 */
[[nodiscard]] static bool parse_bracketed_chord(ByteSlice inner, KeyChord* out_chord) {
    assert(out_chord != nullptr);

    u8 mods = 0;
    while (inner.len >= 2U && inner.ptr[1] == '-') {
        const u8 mod_char = ascii_lower(inner.ptr[0]);
        switch (mod_char) {
        case 'c':
            mods = u8_from_u32(static_cast(u32, mods) | KEY_MOD_CTRL);
            break;
        case 'a':
            mods = u8_from_u32(static_cast(u32, mods) | KEY_MOD_ALT);
            break;
        case 's':
            mods = u8_from_u32(static_cast(u32, mods) | KEY_MOD_SHIFT);
            break;
        default:
            return false;
        }
        inner = slice_drop(inner, 2);
    }
    if (inner.len == 0) {
        return false;
    }

    for (u64 index = 0; index < NAMED_KEY_COUNT; index += 1U) {
        if (ascii_ieq(inner, NAMED_KEY_TABLE[index].name)) {
            const KeyChord raw = {
                .code = NAMED_KEY_TABLE[index].code,
                .mods = mods,
                .codepoint = NAMED_KEY_TABLE[index].codepoint,
            };
            *out_chord = normalize_chord(raw, true);
            return true;
        }
    }

    TextToken token = { 0 };
    const bool decoded =
        utf8_decode_next(inner, 0, &token) && !token.is_raw_byte && token.byte_len == inner.len;
    if (!decoded) {
        return false;
    }
    const KeyChord raw = {
        .code = KEY_CODEPOINT,
        .mods = mods,
        .codepoint = token.codepoint,
    };
    *out_chord = normalize_chord(raw, true);
    return true;
}

/**
 * parses one key chord from a specification string starting at the current
 * byte offset and advances that offset past the parsed token.
 *
 * @param spec full key specification slice.
 * @param offset current byte offset into the specification, must not be null.
 * @param out_chord destination for the parsed key chord, must not be null.
 * @return true when a valid chord was parsed at the current offset.
 */
[[nodiscard]] static bool parse_one_chord(ByteSlice spec, u64* offset, KeyChord* out_chord) {
    assert(offset != nullptr);
    assert(out_chord != nullptr);

    if (*offset >= spec.len) {
        return false;
    }
    if (spec.ptr[*offset] == '<') {
        u64 close = *offset + 1U;
        while (close < spec.len && spec.ptr[close] != '>') {
            close += 1U;
        }
        if (close >= spec.len || close == *offset + 1U) {
            return false;
        }
        const ByteSlice inner = slice_sub(spec, *offset + 1U, close);
        if (!parse_bracketed_chord(inner, out_chord)) {
            return false;
        }
        *offset = close + 1U;
        return true;
    }

    TextToken token = { 0 };
    if (!utf8_decode_next(spec, *offset, &token) || token.is_raw_byte) {
        return false;
    }
    const KeyChord raw = {
        .code = KEY_CODEPOINT,
        .mods = 0,
        .codepoint = token.codepoint,
    };
    *out_chord = normalize_chord(raw, true);
    *offset += token.byte_len;
    return true;
}

/**
 * resolves a leading prefix key chord to the corresponding submenu keymap.
 *
 * @param prefix normalized first key chord in a two-key sequence.
 * @param out_map destination for the resolved submenu keymap, must not be null.
 * @return true when the prefix chord corresponds to a known prefix keymap.
 */
[[nodiscard]] static bool resolve_prefix_map(KeyChord prefix, KeymapId* out_map) {
    assert(out_map != nullptr);

    for (u64 index = 0; index < PREFIX_MAP_COUNT; index += 1U) {
        if (chord_eq(prefix, PREFIX_MAP_TABLE[index].chord)) {
            *out_map = PREFIX_MAP_TABLE[index].map;
            return true;
        }
    }
    return false;
}

/**
 * returns the total number of bindings currently stored in a keymap.
 *
 * @param keymap keymap to inspect, must not be null.
 * @return number of stored key bindings.
 */
[[nodiscard]] u64 keymap_count(const Keymap* keymap) {
    assert(keymap != nullptr);

    return byte_buffer_length(keymap->bindings) / static_cast(u64, sizeof(KeyBinding));
}

/**
 * converts an input event into a canonical key chord by dropping shift from
 * printable codepoints whose case already encodes it and folding control
 * uppercase ASCII letters to lowercase.
 *
 * @param event input key event to convert, must not be null.
 * @return normalized key chord for lookup and binding.
 */
[[nodiscard]] KeyChord keymap_chord_from_event(const InputEvent* event) {
    assert(event != nullptr);

    u32 codepoint = 0U;
    if (event->as.key.code == KEY_CODEPOINT) {
        codepoint = event->as.key.codepoint;
    }
    const KeyChord raw = {
        .code = event->as.key.code,
        .mods = event->as.key.mods,
        .codepoint = codepoint,
    };
    return normalize_chord(raw, false);
}

/**
 * initializes a keymap with the built-in default bindings across all modes.
 *
 * @param keymap keymap instance to initialize, must not be null.
 * @param allocator allocator used for binding and command storage.
 * @return success on initialization, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus keymap_init_default(Keymap* keymap, Allocator allocator) {
    assert(keymap != nullptr);

    *keymap = (Keymap){ .allocator = allocator };
    ExecStatus status = ensure_buf(&keymap->bindings, keymap->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            keymap->bindings, slice_from_parts(
                                  reinterpret_cast(const u8*, DEFAULT_BINDINGS),
                                  DEFAULT_BINDING_COUNT * static_cast(u64, sizeof(KeyBinding))
                              )
        );
    }
    if (status != STATUS_OK) {
        keymap_destroy(keymap);
    }
    return status;
}

/**
 * releases all heap storage owned by a keymap.
 *
 * @param keymap keymap instance to destroy, must not be null.
 */
void keymap_destroy(Keymap* keymap) {
    assert(keymap != nullptr);

    byte_buffer_destroy(keymap->bindings);
    byte_buffer_destroy(keymap->cmd_pool);
    keymap->bindings = nullptr;
    keymap->cmd_pool = nullptr;
}

/**
 * binds or replaces a key chord in the target map with a built-in action.
 *
 * @param keymap active keymap to update, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to bind.
 * @param action built-in action to associate with the chord.
 * @return success on update or append, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus keymap_bind(Keymap* keymap, KeymapId map, KeyChord chord, Action action) {
    assert(keymap != nullptr);

    return upsert_binding(
        keymap,
        (KeyBinding){ .map = map, .chord = chord, .action = action, .cmd_off = 0U, .cmd_len = 0U }
    );
}

/**
 * binds or replaces a key chord in the target map with an ex command string.
 *
 * @param keymap active keymap to update, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to bind.
 * @param command ex command text copied into the keymap command pool.
 * @return success on update or append, overflow if the pool exceeds range, or
 * an out-of-memory error.
 */
[[nodiscard]] ExecStatus keymap_bind_command(
    Keymap* keymap,
    KeymapId map,
    KeyChord chord,
    ByteSlice command
) {
    assert(keymap != nullptr);
    assert(command.len == 0 || command.ptr != nullptr);

    if (command.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    const u64 pool_len = byte_buffer_length(keymap->cmd_pool);
    if (pool_len > static_cast(u64, UINT32_MAX) - command.len) {
        return STATUS_ERR_OVERFLOW;
    }
    const u32 cmd_off = u32_from_u64(pool_len);
    const u32 cmd_len = u32_from_u64(command.len);
    if (command.len > 0) {
        TRY(ensure_buf(&keymap->cmd_pool, keymap->allocator));
        TRY(byte_buffer_append(keymap->cmd_pool, command));
    }
    return upsert_binding(
        keymap, (KeyBinding){
                    .map = map,
                    .chord = chord,
                    .action = ACT_EX_COMMAND,
                    .cmd_off = cmd_off,
                    .cmd_len = cmd_len,
                }
    );
}

/**
 * removes an existing binding from the target keymap if present.
 *
 * @param keymap active keymap to update, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to unbind.
 * @return true when a matching binding was found and removed.
 */
[[nodiscard]] bool keymap_unbind(Keymap* keymap, KeymapId map, KeyChord chord) {
    assert(keymap != nullptr);

    const KeyBinding* found = find_binding(keymap, map, chord);
    if (found == nullptr) {
        return false;
    }
    KeyBinding* items = bindings_mut(keymap);
    const u64 index = static_cast(u64, found - items);
    const u64 count = keymap_count(keymap);
    const u64 tail_bytes = (count - index - 1U) * static_cast(u64, sizeof(KeyBinding));
    if (tail_bytes > 0) {
        core_memmove(&items[index], &items[index + 1U], tail_bytes);
    }
    const ExecStatus status =
        byte_buffer_resize(keymap->bindings, (count - 1U) * static_cast(u64, sizeof(KeyBinding)));
    assert(status == STATUS_OK);
    static_cast(void, status);
    return true;
}

/**
 * looks up the action bound to a key chord in the given keymap.
 *
 * @param keymap keymap to search, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to look up.
 * @return bound action, or the none action when unbound.
 */
[[nodiscard]] Action keymap_lookup(const Keymap* keymap, KeymapId map, KeyChord chord) {
    assert(keymap != nullptr);

    const KeyBinding* found = find_binding(keymap, map, chord);
    if (found == nullptr) {
        return ACT_NONE;
    }
    return found->action;
}

/**
 * looks up both the action and any pooled ex command bound to a key chord.
 *
 * @param keymap keymap to search, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to look up.
 * @return lookup result containing the action and any bound command slice.
 */
[[nodiscard]] KeyLookupResult keymap_lookup_binding(
    const Keymap* keymap,
    KeymapId map,
    KeyChord chord
) {
    assert(keymap != nullptr);

    const KeyBinding* found = find_binding(keymap, map, chord);
    if (found == nullptr) {
        return (KeyLookupResult){ .action = ACT_NONE, .command = slice_empty() };
    }
    return (KeyLookupResult){
        .action = found->action,
        .command = keymap_binding_command(keymap, found),
    };
}

/**
 * returns the canonical name of an action, an ex command label for command
 * bindings, or an empty slice for the none action.
 *
 * @param action action value to inspect.
 * @return canonical action name slice.
 */
[[nodiscard]] ByteSlice keymap_action_name(Action action) {
    const ActionNameEntry* entry = find_action_entry(action);
    if (entry != nullptr) {
        return slice_from_cstr(entry->name);
    }
    if (action == ACT_EX_COMMAND) {
        return slice_from_cstr("ex_command");
    }
    return slice_empty();
}

/**
 * returns the one-line help description for an action, or an empty slice when
 * the action has no entry.
 *
 * @param action action value to describe.
 * @return human-readable description slice.
 */
[[nodiscard]] ByteSlice keymap_action_desc(Action action) {
    const ActionNameEntry* entry = find_action_entry(action);
    if (entry != nullptr) {
        return slice_from_cstr(entry->desc);
    }
    if (action == ACT_EX_COMMAND) {
        return slice_from_cstr("Run a command");
    }
    return slice_empty();
}

/**
 * returns the number of named actions exposed for completion and configuration.
 *
 * @return number of entries in the named action table.
 */
[[nodiscard]] u32 keymap_action_count(void) {
    return static_cast(u32, ACTION_NAME_COUNT);
}

/**
 * returns the action name at a given index in the named action table.
 *
 * @param index zero-based index into the named action table.
 * @return action name slice at the requested index.
 */
[[nodiscard]] ByteSlice keymap_table_name(u32 index) {
    assert(index < ACTION_NAME_COUNT);

    return slice_from_cstr(ACTION_NAME_TABLE[index].name);
}

/**
 * returns the number of entries in the named action table.
 *
 * @return count of entries in the named action table.
 */
[[nodiscard]] u32 keymap_table_count(void) {
    return static_cast(u32, ACTION_NAME_COUNT);
}

/**
 * returns the action enum value at a given index in the named action table.
 *
 * @param index zero-based index into the named action table.
 * @return action value at the requested index.
 */
[[nodiscard]] Action keymap_table_at(u32 index) {
    assert(index < ACTION_NAME_COUNT);

    return ACTION_NAME_TABLE[index].action;
}

/**
 * copies the binding at a given table index in insertion order.
 *
 * @param keymap keymap to inspect, must not be null.
 * @param index zero-based binding index.
 * @param out_binding destination for the copied binding, must not be null.
 * @return true when the index is within range.
 */
[[nodiscard]] bool keymap_binding_at(const Keymap* keymap, u64 index, KeyBinding* out_binding) {
    assert(keymap != nullptr);
    assert(out_binding != nullptr);

    if (index >= keymap_count(keymap)) {
        return false;
    }
    *out_binding = reinterpret_cast(
        const KeyBinding*, reinterpret_cast(const void*, byte_buffer_data(keymap->bindings))
    )[index];
    return true;
}

/**
 * returns the ex command slice associated with a binding, or an empty slice if
 * the binding targets a built-in action.
 *
 * @param keymap keymap owning the command pool, must not be null.
 * @param binding binding entry to inspect, must not be null.
 * @return command text slice from the keymap pool.
 */
[[nodiscard]] ByteSlice keymap_binding_command(const Keymap* keymap, const KeyBinding* binding) {
    assert(keymap != nullptr);
    assert(binding != nullptr);

    if (binding->action != ACT_EX_COMMAND || binding->cmd_len == 0) {
        return slice_empty();
    }
    assert(
        static_cast(u64, binding->cmd_off) + binding->cmd_len
        <= byte_buffer_length(keymap->cmd_pool)
    );
    return slice_from_parts(
        byte_buffer_data(keymap->cmd_pool) + binding->cmd_off, binding->cmd_len
    );
}

/**
 * formats a key chord in display notation for help screens and menus,
 * truncating output at the destination capacity.
 *
 * @param chord key chord to format.
 * @param output destination byte buffer, must not be null.
 * @param capacity maximum number of bytes to write into output.
 * @return number of bytes written to the destination buffer.
 */
[[nodiscard]] u32 keymap_format_chord(KeyChord chord, u8* output, u32 capacity) {
    assert(output != nullptr);

    u32 length = 0;
    for (u64 index = 0; index < MOD_DISPLAY_COUNT; index += 1U) {
        if ((chord.mods & MOD_DISPLAY_TABLE[index].flag) != 0) {
            length = put_text(
                output, capacity, length, slice_from_cstr(MOD_DISPLAY_TABLE[index].prefix)
            );
        }
    }
    if (chord.code == KEY_CODEPOINT) {
        if (chord.codepoint == ' ') {
            return put_text(output, capacity, length, slice_from_cstr("Space"));
        }
        u8 bytes[4];
        const u8 byte_count = utf8_encode(chord.codepoint, bytes);
        return put_text(output, capacity, length, slice_from_parts(bytes, byte_count));
    }
    for (u64 index = 0; index < KEY_DISPLAY_COUNT; index += 1U) {
        if (KEY_DISPLAY_TABLE[index].code == chord.code) {
            return put_text(
                output, capacity, length, slice_from_cstr(KEY_DISPLAY_TABLE[index].name)
            );
        }
    }
    return length;
}

/**
 * resolves a lowercase keymap mode name to its keymap identifier.
 *
 * @param name candidate keymap mode name.
 * @param out_id destination for the matched identifier, must not be null.
 * @return true when the name matches a known keymap mode.
 */
[[nodiscard]] bool keymap_id_from_name(ByteSlice name, KeymapId* out_id) {
    assert(out_id != nullptr);

    for (u32 index = 0; index < KEYMAP_ID_COUNT; index += 1U) {
        if (slice_eq(name, slice_from_cstr(KEYMAP_ID_TABLE[index].name))) {
            *out_id = KEYMAP_ID_TABLE[index].id;
            return true;
        }
    }
    return false;
}

/**
 * returns the number of named keymap modes in the mode table.
 *
 * @return count of named keymap modes.
 */
[[nodiscard]] u32 keymap_id_count(void) {
    return KEYMAP_ID_COUNT;
}

/**
 * returns the name of the keymap mode at a given table index.
 *
 * @param index zero-based index into the keymap mode table.
 * @return keymap mode name as a byte slice.
 */
[[nodiscard]] ByteSlice keymap_id_name(u32 index) {
    assert(index < KEYMAP_ID_COUNT);

    return slice_from_cstr(KEYMAP_ID_TABLE[index].name);
}

/**
 * resolves a named editor action to its action enum value.
 *
 * @param name candidate action name.
 * @param out_action destination for the matched action, must not be null.
 * @return true when the name matches a known action.
 */
[[nodiscard]] bool keymap_action_from_name(ByteSlice name, Action* out_action) {
    assert(out_action != nullptr);

    for (u64 index = 0; index < ACTION_NAME_COUNT; index += 1U) {
        if (slice_eq(name, slice_from_cstr(ACTION_NAME_TABLE[index].name))) {
            *out_action = ACTION_NAME_TABLE[index].action;
            return true;
        }
    }
    return false;
}

/**
 * parses a one-chord or prefix-plus-chord key binding specification into a
 * target keymap and normalized key chord.
 *
 * @param base_map starting keymap mode for the binding specification.
 * @param spec key specification text to parse.
 * @param out_map destination for the resolved target keymap, must not be null.
 * @param out_chord destination for the resolved key chord, must not be null.
 * @return true when the specification is valid and fully consumed.
 */
[[nodiscard]] bool keymap_parse_lhs(
    KeymapId base_map,
    ByteSlice spec,
    KeymapId* out_map,
    KeyChord* out_chord
) {
    assert(out_map != nullptr);
    assert(out_chord != nullptr);

    u64 offset = 0;
    KeyChord first = { 0 };
    if (!parse_one_chord(spec, &offset, &first)) {
        return false;
    }
    if (offset == spec.len) {
        *out_map = base_map;
        *out_chord = first;
        return true;
    }

    const bool allows_prefix = base_map == KEYMAP_NORMAL || base_map == KEYMAP_SELECT;
    if (!allows_prefix) {
        return false;
    }
    KeyChord second = { 0 };
    if (!parse_one_chord(spec, &offset, &second) || offset != spec.len) {
        return false;
    }
    KeymapId resolved_map = base_map;
    if (!resolve_prefix_map(first, &resolved_map)) {
        return false;
    }
    *out_map = resolved_map;
    *out_chord = second;
    return true;
}
