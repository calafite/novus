/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "editor.h"
#include "editor_internal.h"

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "autopair.h"
#include "command.h"
#include "complete.h"
#include "githunk.h"
#include "gitsigns.h"
#include "insert.h"
#include "keymap.h"
#include "mouse.h"
#include "overlay.h"
#include "picker.h"
#include "registers.h"
#include "search.h"
#include "tree.h"
#include "grammar/parse.h"
#include "lsp/feature.h"
#include "selection/motion.h"
#include "term/input.h"
#include "text/utf8.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 MAX_SCALAR = 0x10FFFFU;

/**
 * map a prefix or single-character action to the pending transition event it
 * initiates.
 *
 * @param action prefix or character-taking action.
 * @return corresponding pending transition event.
 */
[[nodiscard]] static PendingEvent pending_event_for(Action action) {
    typedef struct {
        Action action;
        PendingEvent event;
    } PendingEntry;
    constexpr PendingEntry TABLE[] = {
        { ACT_FIND_NEXT, PENDING_EVENT_FIND_NEXT },
        { ACT_TILL_NEXT, PENDING_EVENT_TILL_NEXT },
        { ACT_FIND_PREV, PENDING_EVENT_FIND_PREV },
        { ACT_TILL_PREV, PENDING_EVENT_TILL_PREV },
        { ACT_TEXTOBJ_INSIDE, PENDING_EVENT_TEXTOBJ_INSIDE },
        { ACT_TEXTOBJ_AROUND, PENDING_EVENT_TEXTOBJ_AROUND },
        { ACT_SURROUND_ADD, PENDING_EVENT_SURROUND_ADD },
        { ACT_SURROUND_DELETE, PENDING_EVENT_SURROUND_DELETE },
        { ACT_SURROUND_REPLACE, PENDING_EVENT_SURROUND_FROM },
        { ACT_REPLACE, PENDING_EVENT_REPLACE },
        { ACT_PREFIX_GOTO, PENDING_EVENT_GOTO },
        { ACT_PREFIX_MATCH, PENDING_EVENT_MATCH },
        { ACT_PREFIX_SPACE, PENDING_EVENT_SPACE },
        { ACT_PREFIX_WINDOW, PENDING_EVENT_WINDOW },
        { ACT_PREFIX_NEXT, PENDING_EVENT_NEXT },
        { ACT_PREFIX_PREV, PENDING_EVENT_PREV },
        { ACT_PREFIX_GIT, PENDING_EVENT_GIT },
        { ACT_SELECT_REGISTER, PENDING_EVENT_REGISTER },
    };
    constexpr u64 ENTRY_COUNT = sizeof(TABLE) / sizeof(TABLE[0]);
    for (u64 index = 0U; index < ENTRY_COUNT; index += 1U) {
        if (TABLE[index].action == action) {
            return TABLE[index].event;
        }
    }
    assert(false);
    return PENDING_EVENT_CLEAR;
}

/**
 * map a pending character-search state to its corresponding motion kind.
 *
 * @param kind pending find or till state.
 * @return motion kind matching the pending search.
 */
[[nodiscard]] static MotionKind motion_for_pending(PendingKind kind) {
    constexpr MotionKind TABLE[] = {
        [PENDING_FIND_NEXT - PENDING_FIND_NEXT] = MOTION_FIND_NEXT,
        [PENDING_TILL_NEXT - PENDING_FIND_NEXT] = MOTION_TILL_NEXT,
        [PENDING_FIND_PREV - PENDING_FIND_NEXT] = MOTION_FIND_PREV,
        [PENDING_TILL_PREV - PENDING_FIND_NEXT] = MOTION_TILL_PREV,
    };
    assert(kind >= PENDING_FIND_NEXT && kind <= PENDING_TILL_PREV);
    return TABLE[kind - PENDING_FIND_NEXT];
}

/**
 * map a pending prefix-key state to its corresponding sub-keymap identifier.
 *
 * @param kind pending prefix key state.
 * @return keymap identifier for the prefix layer.
 */
[[nodiscard]] static KeymapId keymap_for_pending(PendingKind kind) {
    constexpr KeymapId TABLE[] = {
        [PENDING_GOTO - PENDING_GOTO] = KEYMAP_GOTO,
        [PENDING_MATCH - PENDING_GOTO] = KEYMAP_MATCH,
        [PENDING_SPACE - PENDING_GOTO] = KEYMAP_SPACE,
        [PENDING_WINDOW - PENDING_GOTO] = KEYMAP_WINDOW,
        [PENDING_NEXT - PENDING_GOTO] = KEYMAP_NEXT,
        [PENDING_PREV - PENDING_GOTO] = KEYMAP_PREV,
        [PENDING_GIT - PENDING_GOTO] = KEYMAP_GIT,
    };
    assert(kind >= PENDING_GOTO && kind <= PENDING_GIT);
    return TABLE[kind - PENDING_GOTO];
}

/**
 * dispatch a motion action from the declarative motion binding table.
 *
 * @param context active edit context.
 * @param action action identifier to inspect.
 * @param out_handled output set to true when action matched a motion entry.
 * @return execution status of the dispatched motion action.
 */
[[nodiscard]] static ExecStatus run_motion_action(
    EditCtx* context,
    Action action,
    bool* out_handled
) {
    typedef struct {
        Action action;
        MotionKind motion;
    } MotionEntry;
    constexpr MotionEntry MOTION_TABLE[] = {
        { ACT_MOVE_LEFT, MOTION_LEFT },
        { ACT_MOVE_RIGHT, MOTION_RIGHT },
        { ACT_MOVE_UP, MOTION_UP },
        { ACT_MOVE_DOWN, MOTION_DOWN },
        { ACT_WORD_NEXT_START, MOTION_WORD_NEXT_START },
        { ACT_WORD_NEXT_END, MOTION_WORD_NEXT_END },
        { ACT_WORD_PREV_START, MOTION_WORD_PREV_START },
        { ACT_LONG_WORD_NEXT_START, MOTION_LONG_WORD_NEXT_START },
        { ACT_LONG_WORD_NEXT_END, MOTION_LONG_WORD_NEXT_END },
        { ACT_LONG_WORD_PREV_START, MOTION_LONG_WORD_PREV_START },
        { ACT_SELECT_LINE, MOTION_SELECT_LINE },
        { ACT_GOTO_LINE, MOTION_GOTO_LINE },
        { ACT_GOTO_LAST_LINE, MOTION_GOTO_LAST_LINE },
        { ACT_GOTO_LINE_START, MOTION_GOTO_LINE_START },
        { ACT_GOTO_LINE_END, MOTION_GOTO_LINE_END },
        { ACT_GOTO_FIRST_NONBLANK, MOTION_GOTO_FIRST_NONBLANK },
    };
    constexpr u64 MOTION_COUNT = sizeof(MOTION_TABLE) / sizeof(MOTION_TABLE[0]);
    for (u64 index = 0U; index < MOTION_COUNT; index += 1U) {
        if (MOTION_TABLE[index].action == action) {
            *out_handled = true;
            return editor_act_motion(context, MOTION_TABLE[index].motion);
        }
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch a commit-guarded workspace operation from the declarative table.
 *
 * @param context active edit context.
 * @param action action identifier to inspect.
 * @param out_handled output set to true when action matched a table entry.
 * @return execution status of the dispatched commit operation.
 */
[[nodiscard]] static ExecStatus run_commit_table(
    EditCtx* context,
    Action action,
    bool* out_handled
) {
    typedef struct {
        Action action;
        EditorCommitOp operation;
    } CommitEntry;
    constexpr CommitEntry COMMIT_TABLE[] = {
        { ACT_ENTER_COMMAND, COMMIT_CMD_PROMPT },
        { ACT_PICKER_BUFFERS, COMMIT_PICKER_BUFFERS },
        { ACT_PICKER_DIAGNOSTICS, COMMIT_PICKER_DIAGNOSTICS },
        { ACT_DIAG_NEXT, COMMIT_DIAG_NEXT },
        { ACT_DIAG_PREV, COMMIT_DIAG_PREV },
        { ACT_GIT_HUNK_NEXT, COMMIT_GIT_NEXT },
        { ACT_GIT_HUNK_PREV, COMMIT_GIT_PREV },
        { ACT_LSP_HOVER, COMMIT_LSP_HOVER },
        { ACT_LSP_SIGNATURE, COMMIT_LSP_SIGNATURE },
        { ACT_LSP_FORMAT, COMMIT_LSP_FORMAT },
        { ACT_LSP_RENAME, COMMIT_LSP_RENAME },
        { ACT_LSP_CODE_ACTION, COMMIT_LSP_CODE_ACTION },
        { ACT_JUMP_BACK, COMMIT_JUMP_BACK },
        { ACT_JUMP_FORWARD, COMMIT_JUMP_FORWARD },
    };
    constexpr u64 COMMIT_COUNT = sizeof(COMMIT_TABLE) / sizeof(COMMIT_TABLE[0]);
    for (u64 index = 0U; index < COMMIT_COUNT; index += 1U) {
        if (COMMIT_TABLE[index].action == action) {
            *out_handled = true;
            return editor_commit_op(context, COMMIT_TABLE[index].operation);
        }
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch insert-mode entry and LSP navigation actions from lookup tables.
 *
 * @param context active edit context.
 * @param action action identifier to inspect.
 * @param frame frame scratch arena used for insert entry line opening.
 * @param out_handled output set to true when action matched an entry.
 * @return execution status of the dispatched action.
 */
[[nodiscard]] static ExecStatus run_entry_table(
    EditCtx* context,
    Action action,
    Arena* frame,
    bool* out_handled
) {
    typedef struct {
        Action action;
        InsertEntry entry;
    } InsertMap;
    constexpr InsertMap INSERT_TABLE[] = {
        { ACT_INSERT, INSERT_AT_START },
        { ACT_APPEND, INSERT_AT_END },
        { ACT_INSERT_LINE_START, INSERT_LINE_START },
        { ACT_APPEND_LINE_END, INSERT_LINE_END },
        { ACT_OPEN_BELOW, INSERT_OPEN_BELOW },
        { ACT_OPEN_ABOVE, INSERT_OPEN_ABOVE },
    };
    constexpr u64 INSERT_COUNT = sizeof(INSERT_TABLE) / sizeof(INSERT_TABLE[0]);
    for (u64 index = 0U; index < INSERT_COUNT; index += 1U) {
        if (INSERT_TABLE[index].action == action) {
            *out_handled = true;
            return ins_enter(context, INSERT_TABLE[index].entry, frame);
        }
    }

    typedef struct {
        Action action;
        LfeatNav nav;
    } NavMap;
    constexpr NavMap NAV_TABLE[] = {
        { ACT_LSP_DEFINITION, LFEAT_NAV_DEFINITION },
        { ACT_LSP_DECLARATION, LFEAT_NAV_DECLARATION },
        { ACT_LSP_TYPE_DEFINITION, LFEAT_NAV_TYPE_DEFINITION },
        { ACT_LSP_REFERENCES, LFEAT_NAV_REFERENCES },
        { ACT_LSP_IMPLEMENTATION, LFEAT_NAV_IMPLEMENTATION },
    };
    constexpr u64 NAV_COUNT = sizeof(NAV_TABLE) / sizeof(NAV_TABLE[0]);
    for (u64 index = 0U; index < NAV_COUNT; index += 1U) {
        if (NAV_TABLE[index].action == action) {
            *out_handled = true;
            return editor_lsp_nav(context, NAV_TABLE[index].nav);
        }
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch a single direct action requiring an EditCtx and EditorDispatch pointer.
 *
 * @param context active edit context.
 * @param action action identifier to dispatch.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @param out_handled output set to true when action matched a direct handler.
 * @return execution status of the dispatched action.
 */
[[nodiscard]] static ExecStatus run_direct_edit(
    EditCtx* context,
    Action action,
    const EditorDispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_PAGE_UP) {
        return editor_act_page(context, false);
    }
    if (action == ACT_PAGE_DOWN) {
        return editor_act_page(context, true);
    }
    if (action == ACT_VISUAL_DOWN) {
        return cmd_visual_rows(context, true, context->ws->modal.count);
    }
    if (action == ACT_VISUAL_UP) {
        return cmd_visual_rows(context, false, context->ws->modal.count);
    }
    if (action == ACT_SELECT_ALL) {
        return cmd_select_all(context);
    }
    if (action == ACT_COLLAPSE) {
        return cmd_collapse(context);
    }
    if (action == ACT_KEEP_PRIMARY) {
        return cmd_keep_primary(context);
    }
    if (action == ACT_FLIP) {
        return cmd_flip(context);
    }
    if (action == ACT_COPY_DOWN) {
        return cmd_copy_lines(context, true, context->ws->modal.count);
    }
    if (action == ACT_COPY_UP) {
        return cmd_copy_lines(context, false, context->ws->modal.count);
    }
    if (action == ACT_MATCH_BRACKET) {
        return cmd_match_bracket(context);
    }
    if (action == ACT_DELETE) {
        return cmd_delete(context);
    }
    if (action == ACT_CHANGE) {
        return cmd_change(context);
    }
    if (action == ACT_YANK) {
        return cmd_yank(context);
    }
    if (action == ACT_PASTE_AFTER) {
        return cmd_paste(context, true, dispatch->frame);
    }
    if (action == ACT_PASTE_BEFORE) {
        return cmd_paste(context, false, dispatch->frame);
    }
    if (action == ACT_UNDO) {
        return cmd_history(context, false, context->ws->modal.count);
    }
    if (action == ACT_REDO) {
        return cmd_history(context, true, context->ws->modal.count);
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch indentation, modal, and insert-editing actions.
 *
 * @param context active edit context.
 * @param action action identifier to dispatch.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @param out_handled output set to true when action matched a handler.
 * @return execution status of the dispatched action.
 */
[[nodiscard]] static ExecStatus run_direct_modal(
    EditCtx* context,
    Action action,
    const EditorDispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_INDENT) {
        return cmd_indent(context, false, context->ws->modal.count, dispatch->frame);
    }
    if (action == ACT_DEDENT) {
        return cmd_indent(context, true, context->ws->modal.count, dispatch->frame);
    }
    if (action == ACT_TOGGLE_SELECT) {
        return editor_mode_transition(&context->ws->modal.mode, MODE_EVENT_TOGGLE_SELECT);
    }
    if (action == ACT_ESCAPE) {
        return editor_act_escape(context);
    }
    if (action == ACT_INSERT_NEWLINE) {
        return autopair_newline(context);
    }
    if (action == ACT_INSERT_TAB) {
        return ins_tab(context, dispatch->frame);
    }
    if (action == ACT_DELETE_BACKWARD) {
        return ins_delete(context, true);
    }
    if (action == ACT_DELETE_FORWARD) {
        return ins_delete(context, false);
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch window management, buffer cycling, save, quit, and wrap actions.
 *
 * @param context active edit context.
 * @param action action identifier to inspect.
 * @param dispatch dispatch context carrying armed flags and frame arena.
 * @param out_handled output set to true when action was handled.
 * @return execution status of the dispatched window or lifecycle action.
 */
[[nodiscard]] static ExecStatus run_window_action(
    EditCtx* context,
    Action action,
    const EditorDispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_WIN_VSPLIT) {
        return editor_win_split(context, SPLIT_VERTICAL);
    }
    if (action == ACT_WIN_HSPLIT) {
        return editor_win_split(context, SPLIT_HORIZONTAL);
    }
    if (action == ACT_WIN_LEFT) {
        return editor_win_focus(context, FOCUS_LEFT);
    }
    if (action == ACT_WIN_DOWN) {
        return editor_win_focus(context, FOCUS_DOWN);
    }
    if (action == ACT_WIN_UP) {
        return editor_win_focus(context, FOCUS_UP);
    }
    if (action == ACT_WIN_RIGHT) {
        return editor_win_focus(context, FOCUS_RIGHT);
    }
    if (action == ACT_WIN_NEXT) {
        return editor_win_next(context);
    }
    if (action == ACT_WIN_CLOSE) {
        return editor_win_close(context, dispatch);
    }
    if (action == ACT_WIN_ONLY) {
        return editor_win_only(context);
    }
    if (action == ACT_BUFFER_NEXT) {
        return editor_buf_cycle(context, true);
    }
    if (action == ACT_BUFFER_PREV) {
        return editor_buf_cycle(context, false);
    }
    if (action == ACT_SAVE) {
        return editor_act_save(context, dispatch);
    }
    if (action == ACT_QUIT) {
        return editor_act_quit(context, dispatch, "unsaved changes: Ctrl-Q again to quit");
    }
    if (action == ACT_TOGGLE_WRAP) {
        editor_toggle_wrap(context);
        return STATUS_OK;
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch tree-sitter structural selection and AST motion actions.
 *
 * @param context active edit context.
 * @param action action identifier to inspect.
 * @param out_handled output set to true when action matched an AST handler.
 * @return execution status of the dispatched AST action.
 */
[[nodiscard]] static ExecStatus run_ast_action(EditCtx* context, Action action, bool* out_handled) {
    *out_handled = true;
    if (action == ACT_AST_EXPAND) {
        return cmd_ast_expand(context);
    }
    if (action == ACT_AST_SHRINK) {
        return cmd_ast_shrink(context);
    }
    if (action == ACT_NEXT_FUNC) {
        return cmd_ast_goto(context, GRAMMAR_OBJ_FUNCTION, true);
    }
    if (action == ACT_PREV_FUNC) {
        return cmd_ast_goto(context, GRAMMAR_OBJ_FUNCTION, false);
    }
    if (action == ACT_NEXT_CLASS) {
        return cmd_ast_goto(context, GRAMMAR_OBJ_CLASS, true);
    }
    if (action == ACT_PREV_CLASS) {
        return cmd_ast_goto(context, GRAMMAR_OBJ_CLASS, false);
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch interactive git hunk preview, stage, and revert actions.
 *
 * @param context active edit context.
 * @param action action identifier to inspect.
 * @param dispatch dispatch context carrying the frame arena.
 * @param out_handled output set to true when action matched a git hunk handler.
 * @return execution status of the dispatched git hunk action.
 */
[[nodiscard]] static ExecStatus run_git_action(
    EditCtx* context,
    Action action,
    const EditorDispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_GIT_PREVIEW) {
        TRY(ins_commit(context));
        return githunk_preview(context->ws, dispatch->frame);
    }
    if (action == ACT_GIT_STAGE) {
        TRY(ins_commit(context));
        return githunk_stage(context->ws, dispatch->frame);
    }
    if (action == ACT_GIT_REVERT) {
        TRY(ins_commit(context));
        return githunk_revert(context->ws, dispatch->frame);
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch search, structural selection, filter, picker, ex, and completion actions.
 *
 * @param context active edit context.
 * @param lookup resolved action and optional command slice.
 * @param dispatch dispatch context carrying frame arena.
 * @return execution status of the dispatched feature action.
 */
[[nodiscard]] static ExecStatus run_feature_action(
    EditCtx* context,
    KeyLookupResult lookup,
    const EditorDispatch* dispatch
) {
    Action action = lookup.action;
    if (action == ACT_SEARCH_FORWARD) {
        return editor_open_search(context, REGEX_DIR_FORWARD);
    }
    if (action == ACT_SEARCH_BACKWARD) {
        return editor_open_search(context, REGEX_DIR_BACKWARD);
    }
    if (action == ACT_SEARCH_NEXT) {
        return search_repeat(context, false, max_u32(context->ws->modal.count, 1U));
    }
    if (action == ACT_SEARCH_PREV) {
        return search_repeat(context, true, max_u32(context->ws->modal.count, 1U));
    }
    if (action == ACT_SEARCH_SELECTION) {
        return search_selection(context, dispatch->frame);
    }
    if (action == ACT_SELECT_REGEX) {
        return editor_open_struct(context, PROMPT_SELECT);
    }
    if (action == ACT_SPLIT_REGEX) {
        return editor_open_struct(context, PROMPT_SPLIT);
    }
    if (action == ACT_KEEP_MATCHING) {
        return editor_open_struct(context, PROMPT_KEEP);
    }
    if (action == ACT_REMOVE_MATCHING) {
        return editor_open_struct(context, PROMPT_REMOVE);
    }
    if (action == ACT_CANCEL) {
        editor_act_cancel(context);
        return STATUS_OK;
    }
    if (action == ACT_PIPE) {
        return editor_open_filter(context, PROMPT_PIPE);
    }
    if (action == ACT_INSERT_OUTPUT) {
        return editor_open_filter(context, PROMPT_INSERT_OUTPUT);
    }
    if (action == ACT_APPEND_OUTPUT) {
        return editor_open_filter(context, PROMPT_APPEND_OUTPUT);
    }
    if (action == ACT_EX_COMMAND) {
        return editor_run_ex(context, dispatch, lookup.command);
    }
    if (action == ACT_TREE_FOCUS) {
        return tree_space_e(context->ws, dispatch->frame);
    }
    if (action == ACT_PICKER_FILES) {
        return editor_open_files(context, dispatch);
    }
    if (action == ACT_PICKER_GREP) {
        return editor_open_grep(context, dispatch);
    }
    if (action == ACT_LSP_COMPLETE) {
        return comp_open(context->ws, true);
    }
    return STATUS_OK;
}

/**
 * report whether action enters a pending prefix or single-character state.
 *
 * @param action action identifier to classify.
 * @return true when action initiates a pending input state.
 */
[[nodiscard]] static bool is_pending_action(Action action) {
    constexpr Action TABLE[] = {
        ACT_FIND_NEXT,        ACT_TILL_NEXT,       ACT_FIND_PREV,    ACT_TILL_PREV,
        ACT_TEXTOBJ_INSIDE,   ACT_TEXTOBJ_AROUND,  ACT_SURROUND_ADD, ACT_SURROUND_DELETE,
        ACT_SURROUND_REPLACE, ACT_REPLACE,         ACT_PREFIX_GOTO,  ACT_PREFIX_MATCH,
        ACT_PREFIX_SPACE,     ACT_PREFIX_WINDOW,   ACT_PREFIX_NEXT,  ACT_PREFIX_PREV,
        ACT_PREFIX_GIT,       ACT_SELECT_REGISTER,
    };
    constexpr u64 ENTRY_COUNT = sizeof(TABLE) / sizeof(TABLE[0]);
    for (u64 index = 0U; index < ENTRY_COUNT; index += 1U) {
        if (TABLE[index] == action) {
            return true;
        }
    }
    return false;
}

/**
 * execute one resolved keybinding action against the active edit context.
 *
 * @param context active edit context, must not be null.
 * @param lookup resolved action and optional command slice.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @return success on completion, or the action's execution error.
 */
[[nodiscard]] ExecStatus editor_dispatch_act(
    EditCtx* context,
    KeyLookupResult lookup,
    const EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    if (lookup.action == ACT_NONE) {
        return STATUS_OK;
    }
    if (is_pending_action(lookup.action)) {
        return editor_set_pending(context, pending_event_for(lookup.action), dispatch->key);
    }
    bool handled = false;
    ExecStatus status = run_motion_action(context, lookup.action, &handled);
    if (handled) {
        return status;
    }
    status = run_commit_table(context, lookup.action, &handled);
    if (handled) {
        return status;
    }
    status = run_entry_table(context, lookup.action, dispatch->frame, &handled);
    if (handled) {
        return status;
    }
    status = run_direct_edit(context, lookup.action, dispatch, &handled);
    if (handled) {
        return status;
    }
    status = run_direct_modal(context, lookup.action, dispatch, &handled);
    if (handled) {
        return status;
    }
    status = run_window_action(context, lookup.action, dispatch, &handled);
    if (handled) {
        return status;
    }
    status = run_ast_action(context, lookup.action, &handled);
    if (handled) {
        return status;
    }
    status = run_git_action(context, lookup.action, dispatch, &handled);
    if (handled) {
        return status;
    }
    return run_feature_action(context, lookup, dispatch);
}

/**
 * report whether a key chord represents plain character input without ctrl,
 * alt, or super modifiers.
 *
 * @param chord key chord to inspect, must not be null.
 * @return true when the chord carries a plain codepoint.
 */
[[nodiscard]] static bool is_text_key(const KeyChord* chord) {
    assert(chord != nullptr);

    constexpr u8 BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    return chord->code == KEY_CODEPOINT && (chord->mods & BLOCKING_MODS) == 0U;
}

/**
 * report whether a unicode scalar is printable text outside ASCII control
 * characters, C1 controls, and UTF-16 surrogates.
 *
 * @param scalar candidate unicode scalar value.
 * @return true when the scalar can be inserted as text.
 */
[[nodiscard]] static bool is_scalar_text(u32 scalar) {
    if (scalar < 0x20U || scalar > MAX_SCALAR) {
        return false;
    }
    if (scalar >= 0x7FU && scalar <= 0x9FU) {
        return false;
    }
    if (scalar >= 0xD800U && scalar <= 0xDFFFU) {
        return false;
    }
    return true;
}

/**
 * report whether action should dismiss completion popups while in insert mode.
 *
 * @param action action identifier just dispatched in insert mode.
 * @return true when active completion popups must close.
 */
[[nodiscard]] static bool action_closes_popups(Action action) {
    constexpr Action TABLE[] = {
        ACT_INSERT_NEWLINE, ACT_INSERT_TAB, ACT_MOVE_LEFT,       ACT_MOVE_RIGHT,
        ACT_MOVE_UP,        ACT_MOVE_DOWN,  ACT_GOTO_LINE_START, ACT_GOTO_LINE_END,
    };
    constexpr u64 ENTRY_COUNT = sizeof(TABLE) / sizeof(TABLE[0]);
    for (u64 index = 0U; index < ENTRY_COUNT; index += 1U) {
        if (TABLE[index] == action) {
            return true;
        }
    }
    return false;
}

/**
 * run an insert-mode keybinding and notify completion and LSP hooks when
 * deletions or cursor movement occur.
 *
 * @param context active edit context, must not be null.
 * @param lookup resolved insert-mode action.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @return success on completion, or an action, completion, or LSP error.
 */
[[nodiscard]] static ExecStatus insert_action(
    EditCtx* context,
    KeyLookupResult lookup,
    const EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(editor_dispatch_act(context, lookup, dispatch));
    if (context->ws->modal.mode != MODE_INSERT) {
        return STATUS_OK;
    }
    const Action action = lookup.action;
    if (action == ACT_DELETE_BACKWARD || action == ACT_DELETE_FORWARD) {
        TRY(comp_on_deleted(context->ws));
        return lfeat_text_deleted(context->ws->lsp);
    }
    if (action_closes_popups(action)) {
        comp_close_popups(context->ws);
    }
    return STATUS_OK;
}

/**
 * handle one key chord in insert mode, dispatching bound actions first and
 * otherwise inserting printable scalars with automatic pairing and completion.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @return success on completion, or an edit, completion, or LSP error.
 */
[[nodiscard]] static ExecStatus insert_key(
    EditCtx* context,
    const KeyChord* chord,
    const EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const KeyLookupResult lookup =
        keymap_lookup_binding(&context->ws->keymap, KEYMAP_INSERT, *chord);
    if (lookup.action != ACT_NONE) {
        return insert_action(context, lookup, dispatch);
    }
    if (!is_text_key(chord) || !is_scalar_text(chord->codepoint)) {
        return STATUS_OK;
    }
    TRY(autopair_type(context, chord->codepoint));
    TRY(comp_on_typed(context->ws, chord->codepoint));
    return lfeat_text_typed(context->ws->lsp, chord->codepoint);
}

/**
 * handle one key chord in normal or select mode when no prefix is pending,
 * accumulating repeat counts and dispatching matched actions.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context updated with the pressed key.
 * @return success on completion, or an action execution error.
 */
[[nodiscard]] static ExecStatus base_key(
    EditCtx* context,
    const KeyChord* chord,
    EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    bool is_digit = false;
    if (is_text_key(chord) && chord->codepoint >= '0') {
        is_digit = chord->codepoint <= '9';
    }
    if (is_digit && chord->codepoint != '0') {
        const u32 next_count = context->ws->modal.count * 10U + (chord->codepoint - '0');
        context->ws->modal.count = min_u32(next_count, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }
    if (is_digit && context->ws->modal.count > 0U) {
        const u32 next_count = context->ws->modal.count * 10U;
        context->ws->modal.count = min_u32(next_count, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }

    KeyLookupResult lookup = { 0 };
    if (context->ws->modal.mode == MODE_SELECT) {
        lookup = keymap_lookup_binding(&context->ws->keymap, KEYMAP_SELECT, *chord);
    }
    if (lookup.action == ACT_NONE) {
        lookup = keymap_lookup_binding(&context->ws->keymap, KEYMAP_NORMAL, *chord);
    }
    dispatch->key = chord->codepoint;
    const ExecStatus status = editor_dispatch_act(context, lookup, dispatch);
    if (context->ws->modal.pending == PENDING_NONE) {
        ws_reset_command(context->ws);
    }
    return status;
}

/**
 * dispatch the second key of a two-key prefix binding using the active
 * sub-keymap and clear command state if no new pending state started.
 *
 * @param context active edit context, must not be null.
 * @param map sub-keymap corresponding to the active prefix.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context updated with the pressed key.
 * @return success on completion, or an action execution error.
 */
[[nodiscard]] static ExecStatus prefix_key(
    EditCtx* context,
    KeymapId map,
    const KeyChord* chord,
    EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const KeyLookupResult lookup = keymap_lookup_binding(&context->ws->keymap, map, *chord);
    TRY(editor_pending_transition(&context->ws->modal.pending, PENDING_EVENT_CLEAR));
    dispatch->key = chord->codepoint;
    const ExecStatus status = editor_dispatch_act(context, lookup, dispatch);
    if (context->ws->modal.pending == PENDING_NONE) {
        ws_reset_command(context->ws);
    }
    return status;
}

/**
 * resolve a pending register selection key into the workspace register or
 * reset command state when the key is not a valid register name.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @return always returns success after updating workspace state.
 */
[[nodiscard]] static ExecStatus register_key(EditCtx* context, const KeyChord* chord) {
    assert(context != nullptr);
    assert(chord != nullptr);

    RegId id = REG_DEFAULT;
    TRY(editor_pending_transition(&context->ws->modal.pending, PENDING_EVENT_CLEAR));
    if (!is_text_key(chord) || !reg_from_char(chord->codepoint, &id)) {
        ws_set_message(context->ws, "invalid register");
        ws_reset_command(context->ws);
        return STATUS_OK;
    }
    context->ws->modal.reg = id;
    context->ws->modal.reg_char = narrow_u8(chord->codepoint);
    context->ws->modal.pending_len = 0U;
    return STATUS_OK;
}

/**
 * extract an accepted scalar argument for single-character pending commands,
 * accepting printable scalars, enter as newline, and plain tab.
 *
 * @param chord incoming key chord, must not be null.
 * @param out_scalar output scalar value on success, must not be null.
 * @return true if the chord yielded a valid target scalar.
 */
[[nodiscard]] static bool take_char(const KeyChord* chord, u32* out_scalar) {
    assert(chord != nullptr);
    assert(out_scalar != nullptr);

    if (is_text_key(chord)) {
        *out_scalar = chord->codepoint;
        return is_scalar_text(*out_scalar);
    }
    if (chord->code == KEY_ENTER) {
        *out_scalar = '\n';
        return true;
    }
    if (chord->code == KEY_TAB && chord->mods == 0U) {
        *out_scalar = '\t';
        return true;
    }
    return false;
}

/**
 * complete a pending single-character command such as character search,
 * replace, text object, or surround operation.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying the frame arena.
 * @return success on completion, or the executed command's error.
 */
[[nodiscard]] static ExecStatus char_key(
    EditCtx* context,
    const KeyChord* chord,
    const EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const PendingKind kind = context->ws->modal.pending;
    u32 scalar = 0U;
    if (!take_char(chord, &scalar)) {
        ws_reset_command(context->ws);
        return STATUS_OK;
    }
    if (kind == PENDING_SURROUND_REPLACE_FROM) {
        context->ws->modal.surround_from = scalar;
        return editor_set_pending(context, PENDING_EVENT_SURROUND_TO, scalar);
    }
    TRY(editor_pending_transition(&context->ws->modal.pending, PENDING_EVENT_CLEAR));

    u8 bytes[4];
    const ByteSlice target = slice_from_parts(bytes, utf8_encode(scalar, bytes));
    const u32 count = context->ws->modal.count;
    ExecStatus status = STATUS_OK;
    switch (kind) {
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
        status = cmd_motion(context, motion_for_pending(kind), count, target);
        break;
    case PENDING_REPLACE:
        status = cmd_replace(context, target, dispatch->frame);
        break;
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
        status = cmd_textobj(context, scalar, kind == PENDING_TEXTOBJ_AROUND, count);
        break;
    case PENDING_SURROUND_ADD:
        status = cmd_surround_add(context, scalar);
        break;
    case PENDING_SURROUND_DELETE:
        status = cmd_surround_delete(context, scalar);
        break;
    case PENDING_SURROUND_REPLACE_TO:
        status = cmd_surround_replace(context, context->ws->modal.surround_from, scalar);
        break;
    case PENDING_NONE:
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
    case PENDING_GIT:
    case PENDING_REGISTER:
    case PENDING_SURROUND_REPLACE_FROM:
        break;
    }
    ws_reset_command(context->ws);
    return status;
}

/**
 * route a key chord while a prefix, register, or character-taking command
 * is pending, cancelling pending state on escape.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @return success on completion, or the completed command's error.
 */
[[nodiscard]] static ExecStatus pending_key(
    EditCtx* context,
    const KeyChord* chord,
    EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    if (chord->code == KEY_ESC) {
        ws_reset_command(context->ws);
        return STATUS_OK;
    }
    switch (context->ws->modal.pending) {
    case PENDING_NONE:
        return STATUS_OK;
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
    case PENDING_GIT:
        return prefix_key(context, keymap_for_pending(context->ws->modal.pending), chord, dispatch);
    case PENDING_REGISTER:
        return register_key(context, chord);
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
    case PENDING_REPLACE:
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
    case PENDING_SURROUND_ADD:
    case PENDING_SURROUND_DELETE:
    case PENDING_SURROUND_REPLACE_FROM:
    case PENDING_SURROUND_REPLACE_TO:
        return char_key(context, chord, dispatch);
    }
    return STATUS_OK;
}

/**
 * dispatch a key chord according to insert, pending, or normal/select mode.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying arena and armed flags.
 * @return success on completion, or the dispatched action's error.
 */
[[nodiscard]] static ExecStatus dispatch_key(
    EditCtx* context,
    const KeyChord* chord,
    EditorDispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    if (context->ws->modal.mode == MODE_INSERT) {
        return insert_key(context, chord, dispatch);
    }
    if (context->ws->modal.pending != PENDING_NONE) {
        return pending_key(context, chord, dispatch);
    }
    return base_key(context, chord, dispatch);
}

/**
 * route a terminal key event across prompt, picker, file tree, popup, and
 * main buffer keymaps while preserving armed quit/save state across prefixes.
 *
 * @param context active edit context, must not be null.
 * @param event decoded key input event, must not be null.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or the active handler's error.
 */
[[nodiscard]] static ExecStatus handle_key(
    EditCtx* context,
    const InputEvent* event,
    Arena* frame
) {
    assert(context != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    Workspace* workspace = context->ws;
    EditorDispatch dispatch = {
        .frame = frame,
        .key = 0U,
        .quit_was = workspace->modal.quit_armed,
        .save_was = workspace->modal.save_armed,
    };
    workspace->modal.quit_armed = false;
    workspace->modal.save_armed = false;
    workspace->msg_log->message_len = 0U;

    bool consumed = false;
    TRY(overlay_stack_dispatch(workspace->overlays, event, frame, &consumed));
    if (consumed) {
        return STATUS_OK;
    }
    if (workspace->tree.focused) {
        return tree_handle_key(workspace, frame, event);
    }
    const KeyChord chord = keymap_chord_from_event(event);
    const ExecStatus status = dispatch_key(context, &chord, &dispatch);
    if (status == STATUS_OK && workspace->modal.pending != PENDING_NONE) {
        workspace->modal.quit_armed = dispatch.quit_was;
        workspace->modal.save_armed = dispatch.save_was;
    }
    return status;
}

/**
 * route a bracketed paste data chunk to the active prompt, picker, or insert
 * cursors, ignoring paste chunks in normal and select modes and while
 * the file tree has the keyboard.
 *
 * @param context active edit context, must not be null.
 * @param event paste chunk input event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or a prompt, picker, or insert error.
 */
[[nodiscard]] static ExecStatus handle_paste_chunk(
    EditCtx* context,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
) {
    assert(context != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    Workspace* workspace = context->ws;
    bool consumed = false;
    TRY(overlay_stack_dispatch(workspace->overlays, event, frame, &consumed));
    if (consumed) {
        return STATUS_OK;
    }
    if (workspace->tree.focused) {
        ws_set_message(workspace, "paste ignored in the file tree");
        return STATUS_OK;
    }
    switch (workspace->modal.mode) {
    case MODE_COMMAND:
    case MODE_PICKER:
        return STATUS_OK;
    case MODE_NORMAL:
    case MODE_SELECT:
        ws_set_message(workspace, "paste ignored outside insert mode");
        return STATUS_OK;
    case MODE_INSERT:
        workspace->timing.last_edit_ns = now_ns;
        comp_close_popups(workspace);
        return ins_text(context, event->as.data.bytes);
    }
    return STATUS_OK;
}

/**
 * dispatch one decoded terminal input event into the focused workspace.
 *
 * @param workspace active workspace, must not be null.
 * @param event decoded input event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or an input handler error.
 */
[[nodiscard]] ExecStatus editor_dispatch_ev(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    EditCtx context = editor_focus(workspace);
    switch (event->kind) {
    case INPUT_EVENT_KEY:
        workspace->timing.last_edit_ns = now_ns;
        return handle_key(&context, event, frame);
    case INPUT_EVENT_PASTE_CHUNK:
        return handle_paste_chunk(&context, event, now_ns, frame);
    case INPUT_EVENT_PASTE_START:
    case INPUT_EVENT_PASTE_END:
    case INPUT_EVENT_KITTY_CAPS:
    case INPUT_EVENT_DA1:
    case INPUT_EVENT_DEC_MODE_REPORT:
    case INPUT_EVENT_CURSOR_POS:
    case INPUT_EVENT_OSC52_CLIPBOARD:
        return STATUS_OK;
    case INPUT_EVENT_MOUSE:
        return mouse_handle(workspace, event, now_ns, frame);
    }
    return STATUS_OK;
}
