/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"

/**
 * identifies which modal or prefix binding table a key binding belongs to.
 */
typedef enum : u8 {
    KEYMAP_NORMAL = 0,
    KEYMAP_SELECT,
    KEYMAP_GOTO,
    KEYMAP_MATCH,
    KEYMAP_SPACE,
    KEYMAP_WINDOW,
    KEYMAP_NEXT,
    KEYMAP_PREV,
    KEYMAP_GIT,
    KEYMAP_INSERT,
} KeymapId;

/**
 * identifies the editor command or motion triggered by a key binding.
 */
typedef enum : u8 {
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
    ACT_PREFIX_GIT,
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
    ACT_PICKER_GREP,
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
    ACT_GIT_PREVIEW,
    ACT_GIT_STAGE,
    ACT_GIT_REVERT,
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
    ACT_AST_EXPAND,
    ACT_AST_SHRINK,
    ACT_NEXT_FUNC,
    ACT_PREV_FUNC,
    ACT_NEXT_CLASS,
    ACT_PREV_CLASS,
} Action;

/**
 * represents a normalized single key press with modifier flags and optional
 * unicode scalar value for printable keys.
 */
typedef struct {
    KeyCode code;
    u8 mods;
    u32 codepoint;
} KeyChord;

/**
 * associates a keymap identifier and chord with either a built-in action or
 * an ex command stored in the keymap command pool.
 */
typedef struct {
    KeymapId map;
    KeyChord chord;
    Action action;
    u32 cmd_off;
    u32 cmd_len;
} KeyBinding;

/**
 * stores the active bindings table and pooled command strings for ex bindings.
 */
typedef struct {
    Allocator allocator;
    ByteBuffer* bindings;
    ByteBuffer* cmd_pool;
} Keymap;

/**
 * holds the resolved action and optional command slice from a keymap lookup.
 */
typedef struct {
    Action action;
    ByteSlice command;
} KeyLookupResult;

/**
 * converts an input event into a canonical key chord by dropping shift from
 * printable codepoints whose case already encodes it and folding control
 * uppercase ASCII letters to lowercase.
 *
 * @param event input key event to convert, must not be null.
 * @return normalized key chord for lookup and binding.
 */
[[nodiscard]] KeyChord keymap_chord_from_event(const InputEvent* event);

/**
 * initializes a keymap with the built-in default bindings across all modes.
 *
 * @param keymap keymap instance to initialize, must not be null.
 * @param allocator allocator used for binding and command storage.
 * @return success on initialization, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus keymap_init_default(Keymap* keymap, Allocator allocator);

/**
 * releases all heap storage owned by a keymap.
 *
 * @param keymap keymap instance to destroy, must not be null.
 */
void keymap_destroy(Keymap* keymap);

/**
 * binds or replaces a key chord in the target map with a built-in action.
 *
 * @param keymap active keymap to update, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to bind.
 * @param action built-in action to associate with the chord.
 * @return success on update or append, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus keymap_bind(Keymap* keymap, KeymapId map, KeyChord chord, Action action);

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
);

/**
 * removes an existing binding from the target keymap if present.
 *
 * @param keymap active keymap to update, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to unbind.
 * @return true when a matching binding was found and removed.
 */
[[nodiscard]] bool keymap_unbind(Keymap* keymap, KeymapId map, KeyChord chord);

/**
 * looks up the action bound to a key chord in the given keymap.
 *
 * @param keymap keymap to search, must not be null.
 * @param map target keymap mode or prefix table.
 * @param chord normalized key chord to look up.
 * @return bound action, or the none action when unbound.
 */
[[nodiscard]] Action keymap_lookup(const Keymap* keymap, KeymapId map, KeyChord chord);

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
);

/**
 * returns the total number of bindings currently stored in a keymap.
 *
 * @param keymap keymap to inspect, must not be null.
 * @return number of stored key bindings.
 */
[[nodiscard]] u64 keymap_count(const Keymap* keymap);

/**
 * resolves a lowercase keymap mode name to its keymap identifier.
 *
 * @param name candidate keymap mode name.
 * @param out_id destination for the matched identifier, must not be null.
 * @return true when the name matches a known keymap mode.
 */
[[nodiscard]] bool keymap_id_from_name(ByteSlice name, KeymapId* out_id);

/**
 * returns the number of named keymap modes in the mode table.
 *
 * @return count of named keymap modes.
 */
[[nodiscard]] u32 keymap_id_count(void);

/**
 * returns the name of the keymap mode at a given table index.
 *
 * @param index zero-based index into the keymap mode table.
 * @return keymap mode name as a byte slice.
 */
[[nodiscard]] ByteSlice keymap_id_name(u32 index);

/**
 * resolves a named editor action to its action enum value.
 *
 * @param name candidate action name.
 * @param out_action destination for the matched action, must not be null.
 * @return true when the name matches a known action.
 */
[[nodiscard]] bool keymap_action_from_name(ByteSlice name, Action* out_action);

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
);

/**
 * returns the canonical name of an action, an ex command label for command
 * bindings, or an empty slice for the none action.
 *
 * @param action action value to inspect.
 * @return canonical action name slice.
 */
[[nodiscard]] ByteSlice keymap_action_name(Action action);

/**
 * returns the one-line help description for an action, or an empty slice when
 * the action has no entry.
 *
 * @param action action value to describe.
 * @return human-readable description slice.
 */
[[nodiscard]] ByteSlice keymap_action_desc(Action action);

/**
 * returns the number of named actions exposed for completion and configuration.
 *
 * @return number of entries in the named action table.
 */
[[nodiscard]] u32 keymap_action_count(void);

/**
 * returns the action name at a given index in the named action table.
 *
 * @param index zero-based index into the named action table.
 * @return action name slice at the requested index.
 */
[[nodiscard]] ByteSlice keymap_table_name(u32 index);

/**
 * returns the number of entries in the named action table.
 *
 * @return count of entries in the named action table.
 */
[[nodiscard]] u32 keymap_table_count(void);

/**
 * returns the action enum value at a given index in the named action table.
 *
 * @param index zero-based index into the named action table.
 * @return action value at the requested index.
 */
[[nodiscard]] Action keymap_table_at(u32 index);

/**
 * copies the binding at a given table index in insertion order.
 *
 * @param keymap keymap to inspect, must not be null.
 * @param index zero-based binding index.
 * @param out_binding destination for the copied binding, must not be null.
 * @return true when the index is within range.
 */
[[nodiscard]] bool keymap_binding_at(const Keymap* keymap, u64 index, KeyBinding* out_binding);

/**
 * returns the ex command slice associated with a binding, or an empty slice if
 * the binding targets a built-in action.
 *
 * @param keymap keymap owning the command pool, must not be null.
 * @param binding binding entry to inspect, must not be null.
 * @return command text slice from the keymap pool.
 */
[[nodiscard]] ByteSlice keymap_binding_command(const Keymap* keymap, const KeyBinding* binding);

/**
 * formats a key chord in display notation for help screens and menus,
 * truncating output at the destination capacity.
 *
 * @param chord key chord to format.
 * @param output destination byte buffer, must not be null.
 * @param capacity maximum number of bytes to write into output.
 * @return number of bytes written to the destination buffer.
 */
[[nodiscard]] u32 keymap_format_chord(KeyChord chord, u8* output, u32 capacity);
