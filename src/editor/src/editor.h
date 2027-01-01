/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2027-01-01
 */
#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "keymap.h"
#include "workspace.h"
#include "selection/motion.h"
#include "term/input.h"
#include "term/layout.h"

/**
 * resolved view, buffer slot, and buffer pointers for the focused editor
 * target during one operation. pointers become invalid after any action that
 * opens or closes buffers, views, or splits, so window operations must not
 * dereference the context afterward.
 */
typedef struct {
    Workspace* ws;
    ViewId view_id;
    View* view;
    BufferSlot* slot;
    Buffer* buf;
} EditCtx;

/**
 * events mediating explicit transitions of the global editor modal state.
 */
typedef enum : u8 {
    MODE_EVENT_ENTER_INSERT = 0,
    MODE_EVENT_ENTER_SELECT,
    MODE_EVENT_TOGGLE_SELECT,
    MODE_EVENT_ENTER_COMMAND,
    MODE_EVENT_ENTER_PICKER,
    MODE_EVENT_ESCAPE,
    MODE_EVENT_RETURN_SELECT,
} EditorModeEvent;

/**
 * events mediating explicit transitions of the pending multi-key operator state.
 */
typedef enum : u8 {
    PENDING_EVENT_CLEAR = 0,
    PENDING_EVENT_GOTO,
    PENDING_EVENT_MATCH,
    PENDING_EVENT_SPACE,
    PENDING_EVENT_WINDOW,
    PENDING_EVENT_NEXT,
    PENDING_EVENT_PREV,
    PENDING_EVENT_GIT,
    PENDING_EVENT_FIND_NEXT,
    PENDING_EVENT_TILL_NEXT,
    PENDING_EVENT_FIND_PREV,
    PENDING_EVENT_TILL_PREV,
    PENDING_EVENT_REPLACE,
    PENDING_EVENT_REGISTER,
    PENDING_EVENT_TEXTOBJ_INSIDE,
    PENDING_EVENT_TEXTOBJ_AROUND,
    PENDING_EVENT_SURROUND_ADD,
    PENDING_EVENT_SURROUND_DELETE,
    PENDING_EVENT_SURROUND_FROM,
    PENDING_EVENT_SURROUND_TO,
} PendingEvent;

/**
 * apply one modal transition event to mode.
 *
 * leaves mode untouched and returns STATUS_ERR_CONFLICT for disallowed
 * state/event pairs. returns STATUS_ERR_INVALID when mode is null.
 *
 * @param mode mutable editor mode pointer.
 * @param event modal transition event to apply.
 * @return success on transition, conflict when rejected, or invalid for null input.
 */
[[nodiscard]] ExecStatus editor_mode_transition(EditorMode* mode, EditorModeEvent event);

/**
 * apply one pending-key transition event to pending.
 *
 * starting a new prefix requires PENDING_NONE, and surround replacement target
 * requires PENDING_SURROUND_REPLACE_FROM. clearing is always allowed. leaves
 * pending untouched and returns STATUS_ERR_CONFLICT for disallowed pairs.
 *
 * @param pending mutable pending state pointer.
 * @param event pending transition event to apply.
 * @return success on transition, conflict when rejected, or invalid for null input.
 */
[[nodiscard]] ExecStatus editor_pending_transition(PendingKind* pending, PendingEvent event);

/**
 * resolve the currently focused view and its backing buffer into an edit
 * context.
 *
 * @param workspace active workspace, must not be null.
 * @return resolved edit context for the focused view.
 */
[[nodiscard]] EditCtx editor_focus(Workspace* workspace);

/**
 * dispatch one terminal input event through the pure editor state machine
 * without performing terminal I/O. accumulated raw terminal sequences such as
 * OSC 52 clipboard copies are appended to workspace output.
 *
 * @param workspace active workspace, must not be null.
 * @param event decoded input event to process, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds used for insert idle tracking.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or a command, edit, or allocation error.
 */
[[nodiscard]] ExecStatus editor_handle_event(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
);

/**
 * execute one keymap action directly with optional command text for ex
 * commands, resetting transient command state when no prefix remains pending.
 *
 * @param workspace active workspace, must not be null.
 * @param frame frame scratch arena, must not be null.
 * @param action action identifier to execute.
 * @param command command line slice used when running an ex command action.
 * @return success on completion, or an action execution error.
 */
[[nodiscard]] ExecStatus editor_run_action(
    Workspace* workspace,
    Arena* frame,
    Action action,
    ByteSlice command
);

/**
 * advance completion timers and commit any open insert-mode undo group once
 * the insert idle timeout has elapsed.
 *
 * @param workspace active workspace, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return success on completion, or a completion or undo commit error.
 */
[[nodiscard]] ExecStatus editor_tick(Workspace* workspace, u64 now_ns);

/**
 * turn running out of memory into an error message so the editor stays open with its text.
 *
 * the work that failed is dropped; every other error still reaches the caller.
 *
 * @param workspace active workspace, must not be null.
 * @param status status returned by the work that just ran.
 * @param out_changed flag set to true when the message was posted, must not be null.
 * @return success when memory ran out, otherwise the status unchanged.
 */
[[nodiscard]] ExecStatus editor_absorb_oom(
    Workspace* workspace,
    ExecStatus status,
    bool* out_changed
);

/**
 * compute milliseconds until the next completion tick or insert-mode idle
 * commit is due.
 *
 * @param workspace active workspace to inspect, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return milliseconds until the next timer fires, or negative one when idle.
 */
[[nodiscard]] i32 editor_idle_timeout_ms(const Workspace* workspace, u64 now_ns);

/**
 * build a motion context from the focused view and buffer configuration.
 *
 * @param context active edit context, must not be null.
 * @return motion context bound to the context buffer and view settings.
 */
[[nodiscard]] MotionCtx editor_motion_ctx(const EditCtx* context);

/**
 * return the height in terminal rows of the focused view text area.
 *
 * @param context active edit context, must not be null.
 * @return text viewport row count.
 */
[[nodiscard]] u16 editor_view_rows(const EditCtx* context);

/**
 * return the focused view text viewport rectangle, clamped to at least one
 * column and one row.
 *
 * @param context active edit context, must not be null.
 * @return non-empty viewport rectangle.
 */
[[nodiscard]] ViewRect editor_view_rect(const EditCtx* context);

/**
 * build the rendering and visual motion layout environment for the edit
 * context, including theme colors, cursorline, inlay hints, and indent guides.
 *
 * @param context active edit context, must not be null.
 * @return populated layout environment for the context view and buffer.
 */
[[nodiscard]] LayoutEnv editor_layout_env(EditCtx* context);
