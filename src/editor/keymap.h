/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-10
 */
#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"

#include <stdint.h>

typedef enum : uint8_t {
    KEYMAP_NORMAL = 0,
    KEYMAP_SELECT,
    KEYMAP_GOTO,
    KEYMAP_MATCH,
    KEYMAP_SPACE,
    KEYMAP_WINDOW,
    KEYMAP_NEXT,
    KEYMAP_PREV,
    KEYMAP_INSERT,
} KeymapId;

typedef enum : uint8_t {
    ACT_NONE = 0,
    ACT_MOVE_LEFT,
    ACT_MOVE_RIGHT,
    ACT_MOVE_UP,
    ACT_MOVE_DOWN,
    ACT_PAGE_UP,
    ACT_PAGE_DOWN,
    ACT_WORD_NEXT_START,
    ACT_WORD_NEXT_END,
    ACT_WORD_PREV_START,
    ACT_LONG_WORD_NEXT_START,
    ACT_LONG_WORD_NEXT_END,
    ACT_LONG_WORD_PREV_START,
    ACT_FIND_NEXT,
    ACT_TILL_NEXT,
    ACT_FIND_PREV,
    ACT_TILL_PREV,
    ACT_SELECT_LINE,
    ACT_GOTO_LINE,
    ACT_GOTO_LAST_LINE,
    ACT_GOTO_LINE_START,
    ACT_GOTO_LINE_END,
    ACT_GOTO_FIRST_NONBLANK,
    ACT_VISUAL_DOWN,
    ACT_VISUAL_UP,
    ACT_SELECT_ALL,
    ACT_COLLAPSE,
    ACT_KEEP_PRIMARY,
    ACT_FLIP,
    ACT_COPY_DOWN,
    ACT_COPY_UP,
    ACT_MATCH_BRACKET,
    ACT_TEXTOBJ_INSIDE,
    ACT_TEXTOBJ_AROUND,
    ACT_SURROUND_ADD,
    ACT_SURROUND_DELETE,
    ACT_SURROUND_REPLACE,
    ACT_DELETE,
    ACT_CHANGE,
    ACT_YANK,
    ACT_PASTE_AFTER,
    ACT_PASTE_BEFORE,
    ACT_UNDO,
    ACT_REDO,
    ACT_REPLACE,
    ACT_INDENT,
    ACT_DEDENT,
    ACT_INSERT,
    ACT_APPEND,
    ACT_INSERT_LINE_START,
    ACT_APPEND_LINE_END,
    ACT_OPEN_BELOW,
    ACT_OPEN_ABOVE,
    ACT_TOGGLE_SELECT,
    ACT_ESCAPE,
    ACT_PREFIX_GOTO,
    ACT_PREFIX_MATCH,
    ACT_PREFIX_SPACE,
    ACT_PREFIX_WINDOW,
    ACT_PREFIX_NEXT,
    ACT_PREFIX_PREV,
    ACT_BUFFER_NEXT,
    ACT_BUFFER_PREV,
    ACT_WIN_VSPLIT,
    ACT_WIN_HSPLIT,
    ACT_WIN_LEFT,
    ACT_WIN_DOWN,
    ACT_WIN_UP,
    ACT_WIN_RIGHT,
    ACT_WIN_NEXT,
    ACT_WIN_CLOSE,
    ACT_WIN_ONLY,
    ACT_SELECT_REGISTER,
    ACT_INSERT_NEWLINE,
    ACT_INSERT_TAB,
    ACT_DELETE_BACKWARD,
    ACT_DELETE_FORWARD,
    ACT_SAVE,
    ACT_QUIT,
    ACT_TOGGLE_WRAP,
    ACT_ENTER_COMMAND,
    ACT_EX_COMMAND,
    ACT_PICKER_FILES,
    ACT_PICKER_BUFFERS,
    ACT_SEARCH_FORWARD,
    ACT_SEARCH_BACKWARD,
    ACT_SEARCH_NEXT,
    ACT_SEARCH_PREV,
    ACT_SEARCH_SELECTION,
    ACT_SELECT_REGEX,
    ACT_SPLIT_REGEX,
    ACT_KEEP_MATCHING,
    ACT_REMOVE_MATCHING,
    ACT_CANCEL,
    ACT_PIPE,
    ACT_INSERT_OUTPUT,
    ACT_APPEND_OUTPUT,
    ACT_DIAG_NEXT,
    ACT_DIAG_PREV,
    ACT_GIT_HUNK_NEXT,
    ACT_GIT_HUNK_PREV,
    ACT_PICKER_DIAGNOSTICS,
    ACT_LSP_HOVER,
    ACT_LSP_DEFINITION,
    ACT_LSP_DECLARATION,
    ACT_LSP_TYPE_DEFINITION,
    ACT_LSP_REFERENCES,
    ACT_LSP_IMPLEMENTATION,
    ACT_LSP_COMPLETE,
    ACT_LSP_SIGNATURE,
    ACT_LSP_FORMAT,
    ACT_LSP_RENAME,
    ACT_LSP_CODE_ACTION,
    ACT_JUMP_BACK,
    ACT_JUMP_FORWARD,
    ACT_TREE_FOCUS,
} Action;

typedef struct {
    KeyCode code;
    uint8_t mods;
    uint32_t codepoint;
} KeyChord;

typedef struct {
    KeymapId map;
    KeyChord chord;
    Action action;
    uint32_t cmd_off;
    uint32_t cmd_len;
} KeyBinding;

typedef struct {
    HeapBuf bindings;
    HeapBuf cmd_pool;
} Keymap;

typedef struct {
    Action action;
    ByteSlice command;
} KeyLookupResult;

/*
 * drops shift from printable codepoint keys (the codepoint already carries the case) and folds
 * ctrl+letter to lower case, so tables are written once per physical binding.
 */
KeyChord keymap_chord_from_event(const InputEvent* ev);

[[nodiscard]] ExecStatus keymap_init_default(Keymap* km);
void keymap_destroy(Keymap* km);
[[nodiscard]] ExecStatus keymap_bind(Keymap* km, KeymapId map, KeyChord chord, Action action);
[[nodiscard]] ExecStatus keymap_bind_command(
    Keymap* km,
    KeymapId map,
    KeyChord chord,
    ByteSlice command
);
bool keymap_unbind(Keymap* km, KeymapId map, KeyChord chord);
Action keymap_lookup(const Keymap* km, KeymapId map, KeyChord chord);
KeyLookupResult keymap_lookup_binding(const Keymap* km, KeymapId map, KeyChord chord);
uint64_t keymap_count(const Keymap* km);

bool keymap_id_from_name(ByteSlice name, KeymapId* out);
uint32_t keymap_id_count(void);
ByteSlice keymap_id_name(uint32_t index);
bool keymap_action_from_name(ByteSlice name, Action* out);
bool keymap_parse_lhs(KeymapId base_map, ByteSlice spec, KeymapId* out_map, KeyChord* out_chord);

/*
 * the name and one-line description of an action, from the table :map resolves names with. the
 * name is empty for ACT_NONE and "ex_command" for a binding to a `:` command.
 */
ByteSlice keymap_action_name(Action action);
ByteSlice keymap_action_desc(Action action);
uint32_t keymap_action_count(void);
ByteSlice keymap_action_name_at(uint32_t index);
uint32_t keymap_action_table_count(void);
Action keymap_action_table_at(uint32_t index);

/* the binding at index in table order (defaults first, then additions and rebinds). */
bool keymap_binding_at(const Keymap* km, uint64_t index, KeyBinding* out);
ByteSlice keymap_binding_command(const Keymap* km, const KeyBinding* binding);

/*
 * writes a chord the way the help screen shows it ("h", "space", "ctrl-w", "alt-;", "esc")
 * and returns the byte count; the text is cut at cap.
 */
uint32_t keymap_format_chord(KeyChord chord, uint8_t* out, uint32_t cap);
