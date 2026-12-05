#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "selection/motion.h"
#include "term/input.h"
#include "term/layout.h"

#include <stdint.h>

/*
 * The focused view and its buffer resolved for the duration of one operation. The pointers are
 * invalidated by anything that opens or closes buffers, views or splits, so operations that do
 * so (window commands) never touch the context afterwards.
 */
typedef struct {
    Workspace* ws;
    ViewId view_id;
    View* view;
    BufferSlot* slot;
    Buffer* buf;
} EditCtx;

EditCtx editor_focus(Workspace* ws);

/*
 * Pure state machine: no I/O. now_ns is any monotonic clock; it only measures insert idleness.
 * Terminal bytes the host must write (OSC 52 clipboard copies) accumulate in ws->output.
 */
[[nodiscard]] ExecStatus editor_handle_event(
    Workspace* ws,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame
);

/* Runs one action as if its key had been pressed; a `:` binding passes its command text. */
[[nodiscard]] ExecStatus editor_run_action(
    Workspace* ws,
    Arena* frame,
    Action action,
    ByteSlice command
);

[[nodiscard]] ExecStatus editor_tick(Workspace* ws, uint64_t now_ns);

/* Milliseconds until editor_tick would commit, or -1 when no group is open. */
int32_t editor_idle_timeout_ms(const Workspace* ws, uint64_t now_ns);

MotionCtx editor_motion_ctx(const EditCtx* ed);
uint16_t editor_view_rows(const EditCtx* ed);
ViewRect editor_view_rect(const EditCtx* ed);
LayoutEnv editor_layout_env(EditCtx* ed);
