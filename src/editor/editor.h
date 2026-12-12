/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-10
 */
#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "selection/motion.h"
#include "term/input.h"
#include "term/layout.h"

#include <stdint.h>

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
 * resolves the currently focused view and its backing buffer into an edit
 * context.
 *
 * @param ws active workspace, must not be null.
 * @return resolved edit context for the focused view.
 */
[[nodiscard]] EditCtx editor_focus(Workspace* ws);

/**
 * dispatches one terminal input event through the pure editor state machine
 * without performing terminal I/O. accumulated raw terminal sequences such as
 * OSC 52 clipboard copies are appended to workspace output.
 *
 * @param ws active workspace, must not be null.
 * @param event decoded input event to process, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds used for insert idle tracking.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or a command, edit, or allocation error.
 */
[[nodiscard]] ExecStatus editor_handle_event(
    Workspace* ws,
    const InputEvent* event,
    uint64_t now_ns,
    Arena* frame
);

/**
 * executes one keymap action directly with optional command text for ex
 * commands, resetting transient command state when no prefix remains pending.
 *
 * @param ws active workspace, must not be null.
 * @param frame frame scratch arena, must not be null.
 * @param action action identifier to execute.
 * @param command command line slice used when running an ex command action.
 * @return success on completion, or an action execution error.
 */
[[nodiscard]] ExecStatus editor_run_action(
    Workspace* ws,
    Arena* frame,
    Action action,
    ByteSlice command
);

/**
 * advances completion timers and commits any open insert-mode undo group once
 * the insert idle timeout has elapsed.
 *
 * @param ws active workspace, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return success on completion, or a completion or undo commit error.
 */
[[nodiscard]] ExecStatus editor_tick(Workspace* ws, uint64_t now_ns);

/**
 * computes milliseconds until the next completion tick or insert-mode idle
 * commit is due.
 *
 * @param ws active workspace to inspect, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return milliseconds until the next timer fires, or negative one when idle.
 */
[[nodiscard]] int32_t editor_idle_timeout_ms(const Workspace* ws, uint64_t now_ns);

/**
 * builds a motion context from the focused view and buffer configuration.
 *
 * @param ed active edit context, must not be null.
 * @return motion context bound to the context buffer and view settings.
 */
[[nodiscard]] MotionCtx editor_motion_ctx(const EditCtx* ed);

/**
 * returns the height in terminal rows of the focused view text area.
 *
 * @param ed active edit context, must not be null.
 * @return text viewport row count.
 */
[[nodiscard]] uint16_t editor_view_rows(const EditCtx* ed);

/**
 * returns the focused view text viewport rectangle, clamped to at least one
 * column and one row.
 *
 * @param ed active edit context, must not be null.
 * @return non-empty viewport rectangle.
 */
[[nodiscard]] ViewRect editor_view_rect(const EditCtx* ed);

/**
 * builds the rendering and visual motion layout environment for the edit
 * context, including theme colors, cursorline, inlay hints, and indent guides.
 *
 * @param ed active edit context, must not be null.
 * @return populated layout environment for the context view and buffer.
 */
[[nodiscard]] LayoutEnv editor_layout_env(EditCtx* ed);
