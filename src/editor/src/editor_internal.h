/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "keymap.h"
#include "lsp/feature.h"
#include "selection/motion.h"
#include "term/input.h"
#include "workspace_internal.h"

typedef struct {
    Arena* frame;
    u32 key;
    bool quit_was;
    bool save_was;
} EditorDispatch;

typedef enum : u8 {
    COMMIT_CMD_PROMPT = 0,
    COMMIT_PICKER_BUFFERS,
    COMMIT_PICKER_DIAGNOSTICS,
    COMMIT_DIAG_NEXT,
    COMMIT_DIAG_PREV,
    COMMIT_GIT_NEXT,
    COMMIT_GIT_PREV,
    COMMIT_LSP_HOVER,
    COMMIT_LSP_SIGNATURE,
    COMMIT_LSP_FORMAT,
    COMMIT_LSP_RENAME,
    COMMIT_LSP_CODE_ACTION,
    COMMIT_JUMP_BACK,
    COMMIT_JUMP_FORWARD,
} EditorCommitOp;

/**
 * toggle soft wrapping for the active view and clear its pending key state.
 *
 * @param context active edit context, must not be null.
 */
void editor_toggle_wrap(EditCtx* context);

/**
 * transition the pending-key state machine and record the trigger key byte.
 *
 * @param context active edit context, must not be null.
 * @param event pending transition event to apply.
 * @param key trigger character scalar recorded for the pending prompt.
 * @return success on transition, or the FSM rejection error.
 */
[[nodiscard]] ExecStatus editor_set_pending(EditCtx* context, PendingEvent event, u32 key);

/**
 * write the focused buffer to disk and record whether a save was attempted.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying armed flags.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus editor_act_save(EditCtx* context, const EditorDispatch* dispatch);

/**
 * close the active editor view or workspace, respecting unsaved changes
 * unless forced by a repeated quit chord.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying armed flags.
 * @param prompt status message shown when unsaved buffers block quitting.
 * @return success on completion, or a close error.
 */
[[nodiscard]] ExecStatus editor_act_quit(
    EditCtx* context,
    const EditorDispatch* dispatch,
    const char* prompt
);

/**
 * close the focused split pane, respecting unsaved changes unless forced.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying armed flags.
 * @return success on completion, or a close error.
 */
[[nodiscard]] ExecStatus editor_win_close(EditCtx* context, const EditorDispatch* dispatch);

/**
 * split the focused pane along kind and synchronize view layout.
 *
 * @param context active edit context, must not be null.
 * @param kind split orientation.
 * @return success on completion, or a split error.
 */
[[nodiscard]] ExecStatus editor_win_split(EditCtx* context, SplitKind kind);

/**
 * move window focus to the neighbor in direction.
 *
 * @param context active edit context, must not be null.
 * @param direction target neighbor direction.
 * @return success on completion, or a focus error.
 */
[[nodiscard]] ExecStatus editor_win_focus(EditCtx* context, FocusDir direction);

/**
 * cycle focus to the next split pane in workspace order.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or a focus error.
 */
[[nodiscard]] ExecStatus editor_win_next(EditCtx* context);

/**
 * collapse all other split panes, leaving only the focused pane visible.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or a workspace error.
 */
[[nodiscard]] ExecStatus editor_win_only(EditCtx* context);

/**
 * switch the focused pane to the next or previous open buffer.
 *
 * @param context active edit context, must not be null.
 * @param forward true for next buffer, false for previous buffer.
 * @return success on completion, or a switch error.
 */
[[nodiscard]] ExecStatus editor_buf_cycle(EditCtx* context, bool forward);

/**
 * apply one selection motion using the current layout environment and count.
 *
 * @param context active edit context, must not be null.
 * @param kind motion operation to apply.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] ExecStatus editor_act_motion(EditCtx* context, MotionKind kind);

/**
 * scroll the focused viewport by one page in the requested direction.
 *
 * @param context active edit context, must not be null.
 * @param down true to page downward, false to page upward.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] ExecStatus editor_act_page(EditCtx* context, bool down);

/**
 * commit any open insert group and open the interactive regex search prompt.
 *
 * @param context active edit context, must not be null.
 * @param direction initial search direction.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] ExecStatus editor_open_search(EditCtx* context, RegexDir direction);

/**
 * commit any open insert group and open a structural selection prompt.
 *
 * @param context active edit context, must not be null.
 * @param kind structural prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] ExecStatus editor_open_struct(EditCtx* context, PromptKind kind);

/**
 * commit any open insert group and open an external shell filter prompt.
 *
 * @param context active edit context, must not be null.
 * @param kind filter prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] ExecStatus editor_open_filter(EditCtx* context, PromptKind kind);

/**
 * commit any open insert group and execute a bound ex command string.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena.
 * @param command ex command text to evaluate.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus editor_run_ex(
    EditCtx* context,
    const EditorDispatch* dispatch,
    ByteSlice command
);

/**
 * commit any open insert group and open the workspace file picker.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus editor_open_files(EditCtx* context, const EditorDispatch* dispatch);

/**
 * commit any open insert group and open the live workspace grep picker.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus editor_open_grep(EditCtx* context, const EditorDispatch* dispatch);

/**
 * commit any open insert group and issue an LSP symbol navigation request.
 *
 * @param context active edit context, must not be null.
 * @param kind LSP navigation target kind.
 * @return success on completion, or a commit or LSP request error.
 */
[[nodiscard]] ExecStatus editor_lsp_nav(EditCtx* context, LfeatNav kind);

/**
 * commit any open insert group and dispatch a workspace-level operation.
 *
 * @param context active edit context, must not be null.
 * @param operation workspace operation to invoke after committing insert state.
 * @return success on completion, or a commit or operation error.
 */
[[nodiscard]] ExecStatus editor_commit_op(EditCtx* context, EditorCommitOp operation);

/**
 * cancel active background jobs, shell filters, and grammar installations.
 *
 * @param context active edit context, must not be null.
 */
void editor_act_cancel(EditCtx* context);

/**
 * handle escape in the active editor mode, returning toward normal mode.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or an insert escape or prompt cancel error.
 */
[[nodiscard]] ExecStatus editor_act_escape(EditCtx* context);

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
);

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
);
