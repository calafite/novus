/*
 * author: Walter Linhares
 * created: 2026-10-24
 * modified: 2026-12-31
 */
#include "workspace_internal.h"
#include "ws_bus.h"
#include "overlay.h"

#include "config/format.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "complete.h"
#include "gitsigns.h"
#include "grammar_install.h"
#include "picker.h"
#include "registers.h"
#include "tree.h"
#include "words.h"
#include "term/layout.h"
#include "text/width.h"

#include <assert.h>

/**
 * return the mutable lifecycle event bus owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return mutable event bus handle.
 */
[[nodiscard]] WsBus* ws_bus(Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->bus;
}

/**
 * return the read-only lifecycle event bus owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return read-only event bus handle.
 */
[[nodiscard]] const WsBus* ws_bus_const(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->bus;
}

/**
 * return the mutable command registry owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return mutable command registry handle.
 */
[[nodiscard]] CommandRegistry* ws_commands(Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->commands;
}

/**
 * return the read-only command registry owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return read-only command registry handle.
 */
[[nodiscard]] const CommandRegistry* ws_commands_const(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->commands;
}

/**
 * return the mutable overlay stack owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return mutable overlay stack handle.
 */
[[nodiscard]] OverlayStack* ws_overlays(Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->overlays;
}

/**
 * return the read-only overlay stack owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return read-only overlay stack handle.
 */
[[nodiscard]] const OverlayStack* ws_overlays_const(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->overlays;
}

/**
 * handle workspace lifecycle events for git gutter sign state.
 *
 * @param context workspace handle borrowed during dispatch.
 * @param event emitted lifecycle event payload.
 */
static void gsigns_on_event(void* context, const WsEvent* event) {
    Workspace* workspace = static_cast(Workspace*, context);
    if (event->kind == WS_EVT_BUF_CLOSED) {
        gsigns_cancel_buffer(workspace, event->buffer.raw);
        return;
    }
    if (!session_buffer_live(workspace->session, event->buffer.raw)) {
        return;
    }
    BufferSlot* slot = ws_slot_mut(workspace, event->buffer);
    if (event->kind == WS_EVT_BUF_SAVED || event->kind == WS_EVT_FOCUS_CHANGED) {
        slot->git_fresh = false;
        gsign_slot_mark_stale(&slot->signs);
        return;
    }
    if (event->kind == WS_EVT_BUF_RELOADED) {
        gsign_slot_mark_stale(&slot->signs);
    }
}

/**
 * handle workspace lifecycle events for file tree staleness tracking.
 *
 * @param context workspace handle borrowed during dispatch.
 * @param event emitted lifecycle event payload.
 */
static void tree_on_event(void* context, const WsEvent* event) {
    Workspace* workspace = static_cast(Workspace*, context);
    if (event->kind != WS_EVT_OPTIONS_CHANGED) {
        return;
    }
    if (slice_eq(event->path, SLICE_LIT("tree_hidden"))) {
        workspace->tree.stale = true;
    }
}

/**
 * handle workspace lifecycle events for per-buffer word index invalidation.
 *
 * incremental change-set and undo-step updates remain direct calls in view
 * remapping because they require edit deltas and return allocation status.
 *
 * @param context workspace handle borrowed during dispatch.
 * @param event emitted lifecycle event payload.
 */
static void words_on_event(void* context, const WsEvent* event) {
    Workspace* workspace = static_cast(Workspace*, context);
    if (event->kind != WS_EVT_BUF_RELOADED) {
        return;
    }
    if (!session_buffer_live(workspace->session, event->buffer.raw)) {
        return;
    }
    words_invalidate(&ws_slot_mut(workspace, event->buffer)->words);
}

/**
 * handle workspace lifecycle events for completion popup dismissal.
 *
 * @param context workspace handle borrowed during dispatch.
 * @param event emitted lifecycle event payload.
 */
static void complete_on_event(void* context, const WsEvent* event) {
    Workspace* workspace = static_cast(Workspace*, context);
    if (event->kind == WS_EVT_BUF_CLOSED) {
        comp_close_popups(workspace);
        return;
    }
    if (event->kind == WS_EVT_BUF_RELOADED && workspace->comp.open) {
        if (workspace->comp.buffer == event->buffer.raw) {
            comp_close_popups(workspace);
        }
    }
}

/**
 * register built-in subsystem lifecycle observers on the workspace bus.
 *
 * @param workspace non-null workspace handle with initialized bus.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_attach_bus(Workspace* workspace) {
    WsObserver gsigns_obs = {
        .context = workspace,
        .on_event = gsigns_on_event,
        .name = "gitsigns",
    };
    WsObserver tree_obs = {
        .context = workspace,
        .on_event = tree_on_event,
        .name = "tree",
    };
    WsObserver words_obs = {
        .context = workspace,
        .on_event = words_on_event,
        .name = "words",
    };
    WsObserver comp_obs = {
        .context = workspace,
        .on_event = complete_on_event,
        .name = "complete",
    };
    TRY(ws_bus_subscribe(workspace->bus, gsigns_obs, &workspace->subs.gsigns));
    TRY(ws_bus_subscribe(workspace->bus, tree_obs, &workspace->subs.tree));
    TRY(ws_bus_subscribe(workspace->bus, words_obs, &workspace->subs.words));
    return ws_bus_subscribe(workspace->bus, comp_obs, &workspace->subs.complete);
}

/**
 * return a read-only view of the active workspace options.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to workspace options.
 */
[[nodiscard]] const WsOptions* ws_options(const Workspace* workspace) {
    assert(workspace != nullptr);
    return &workspace->options;
}

/**
 * report whether quit has been requested for the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return true when the event loop should exit.
 */
[[nodiscard]] bool ws_quit_requested(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->modal.quit_requested;
}

/**
 * return the last displayed local clock minute, or negative when unset.
 *
 * @param workspace non-null workspace handle.
 * @return cached local minute of day.
 */
[[nodiscard]] i32 ws_clock_minute(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->timing.clock_minute;
}

/**
 * update the cached local clock minute shown in the status bar.
 *
 * @param workspace non-null workspace handle.
 * @param minute local minute of day.
 */
void ws_set_clock_minute(Workspace* workspace, i32 minute) {
    assert(workspace != nullptr);
    workspace->timing.clock_minute = minute;
}

/**
 * return the workspace-owned LSP coordinator handle.
 *
 * @param workspace non-null workspace handle.
 * @return mutable LSP handle.
 */
[[nodiscard]] Lsp* ws_lsp(Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->lsp;
}

/**
 * report whether the format-on-save controller is currently idle.
 *
 * @param workspace non-null workspace handle.
 * @return true when no format-on-save run is active.
 */
[[nodiscard]] bool ws_format_idle(const Workspace* workspace) {
    assert(workspace != nullptr);
    return format_state_phase(workspace->fmtsave) == FMTSAVE_IDLE;
}

/**
 * report whether the completion popup is currently open.
 *
 * @param workspace non-null workspace handle.
 * @return true when completion suggestions are open.
 */
[[nodiscard]] bool ws_comp_open(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->comp.open;
}

/**
 * report whether the focused buffer currently has an open undo edit group.
 *
 * @param workspace non-null workspace handle.
 * @return true when an edit group is open on the focused buffer.
 */
[[nodiscard]] bool ws_focused_group_open(const Workspace* workspace) {
    assert(workspace != nullptr);
    return ws_focused_buffer_const(workspace)->group_open;
}

/**
 * look up a mutable buffer slot by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot, valid until pool mutation.
 */
BufferSlot* ws_buffer(Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    return session_buffer_mut(workspace->session, id);
}

/**
 * look up an immutable buffer slot by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot, valid until pool mutation.
 */
const BufferSlot* ws_buffer_const(const Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    return session_buffer_ref(workspace->session, id);
}

/**
 * look up a mutable view by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live view identifier.
 * @return pointer to the view, valid until pool mutation.
 */
View* ws_view(Workspace* workspace, ViewId id) {
    assert(workspace != nullptr);
    return session_view_mut(workspace->session, id);
}

/**
 * look up an immutable view by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live view identifier.
 * @return read-only pointer to the view, valid until pool mutation.
 */
const View* ws_view_const(const Workspace* workspace, ViewId id) {
    assert(workspace != nullptr);
    return session_view_ref(workspace->session, id);
}

/**
 * return the currently focused mutable view.
 *
 * @param workspace non-null workspace handle.
 * @return pointer to the focused view.
 */
View* ws_focused_view(Workspace* workspace) {
    assert(workspace != nullptr);
    return session_focused_view(workspace->session);
}

/**
 * return the currently focused immutable view.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to the focused view.
 */
const View* ws_focused_view_const(const Workspace* workspace) {
    assert(workspace != nullptr);
    return session_focused_view_ref(workspace->session);
}

/**
 * return the buffer slot displayed by the currently focused view.
 *
 * @param workspace non-null workspace handle.
 * @return pointer to the focused buffer slot.
 */
BufferSlot* ws_focused_buffer(Workspace* workspace) {
    assert(workspace != nullptr);
    return session_focused_buffer(workspace->session);
}

/**
 * return the immutable buffer slot displayed by the currently focused view.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to the focused buffer slot.
 */
const BufferSlot* ws_focused_buffer_const(const Workspace* workspace) {
    assert(workspace != nullptr);
    return session_focused_buffer_ref(workspace->session);
}

/**
 * append a status or error message into the bounded workspace message ring buffer.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to record.
 * @param is_error true when the entry represents an error message.
 */
static void record_message(Workspace* workspace, ByteSlice text, bool is_error) {
    if (text.len == 0) {
        return;
    }
    MsgLog* log = workspace->msg_log;
    u64 copy_len = min_u64(text.len, static_cast(u64, EDITOR_MESSAGE_CAP));
    u32 slot = (log->history_head + log->history_count) % EDITOR_MSG_HISTORY_CAP;
    if (log->history_count < EDITOR_MSG_HISTORY_CAP) {
        log->history_count += 1U;
    } else {
        slot = log->history_head;
        log->history_head = (log->history_head + 1U) % EDITOR_MSG_HISTORY_CAP;
    }
    MsgHistoryEntry* entry = &log->history[slot];
    core_memcpy(entry->text, text.ptr, copy_len);
    entry->len = u16_from_u64(copy_len);
    entry->is_error = is_error;
}

/**
 * update the active status message and record it in history.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to publish.
 * @param is_error true to mark the message with the error face.
 */
static void set_message_impl(Workspace* workspace, ByteSlice text, bool is_error) {
    assert(workspace != nullptr);
    MsgLog* log = workspace->msg_log;
    u64 copy_len = min_u64(text.len, static_cast(u64, EDITOR_MESSAGE_CAP));
    if (copy_len > 0) {
        core_memcpy(log->message, text.ptr, copy_len);
    }
    log->message_len = u16_from_u64(copy_len);
    log->message_is_error = is_error;
    record_message(workspace, slice_from_parts(log->message, copy_len), is_error);
}

/**
 * publish a non-error status message from a byte slice.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to copy and record in history.
 */
void ws_post_message(Workspace* workspace, ByteSlice text) {
    set_message_impl(workspace, text, false);
}

/**
 * publish an error status message from a zero-terminated string.
 *
 * @param workspace non-null workspace handle.
 * @param text zero-terminated error text.
 */
void ws_set_error(Workspace* workspace, const char* text) {
    ws_post_error(workspace, slice_from_cstr(text));
}

/**
 * publish an error status message from a byte slice.
 *
 * @param workspace non-null workspace handle.
 * @param text error message bytes to copy and record in history.
 */
void ws_post_error(Workspace* workspace, ByteSlice text) {
    set_message_impl(workspace, text, true);
}

/**
 * publish a non-error status message from a zero-terminated string.
 *
 * @param workspace non-null workspace handle.
 * @param text zero-terminated message text.
 */
void ws_set_message(Workspace* workspace, const char* text) {
    ws_post_message(workspace, slice_from_cstr(text));
}

/**
 * clear pending operator prefix, numeric count, and register selection state.
 *
 * @param workspace non-null workspace handle.
 */
void ws_reset_command(Workspace* workspace) {
    workspace->modal.count = 0;
    workspace->modal.reg = REG_DEFAULT;
    workspace->modal.reg_char = 0;
    workspace->modal.pending = PENDING_NONE;
    workspace->modal.pending_len = 0;
}

/**
 * return the accumulated workspace output byte slice.
 *
 * @param workspace non-null workspace handle.
 * @return borrowed slice viewing current output bytes.
 */
ByteSlice ws_output(const Workspace* workspace) {
    return byte_buffer_slice(workspace->output);
}

/**
 * clear the accumulated workspace output buffer.
 *
 * @param workspace non-null workspace handle.
 */
void ws_clear_output(Workspace* workspace) {
    byte_buffer_clear(workspace->output);
}

/**
 * resize the terminal dimensions tracked by the workspace and relayout all views.
 *
 * @param workspace non-null workspace handle.
 * @param rows new terminal height in cells.
 * @param cols new terminal width in cells.
 */
void ws_resize(Workspace* workspace, u16 rows, u16 cols) {
    assert(workspace != nullptr);
    workspace->view_dims.rows = rows;
    workspace->view_dims.cols = cols;
    session_clear_caches(workspace->session);
    ws_relayout(workspace);
}

/**
 * reserve bottom terminal rows outside the split tree layout area.
 *
 * @param workspace non-null workspace handle.
 * @param reserved_rows number of bottom rows reserved for status or prompt UI.
 */
void ws_reserve_rows(Workspace* workspace, u16 reserved_rows) {
    assert(workspace != nullptr);
    workspace->view_dims.reserved_rows = reserved_rows;
    session_clear_caches(workspace->session);
    ws_relayout(workspace);
}

/**
 * update the active character width mode across all views and invalidate layout caches.
 *
 * @param workspace non-null workspace handle.
 * @param mode character width calculation mode to apply.
 */
void ws_set_width(Workspace* workspace, WidthMode mode) {
    assert(workspace != nullptr);
    workspace->options.layout.width_mode = mode;
    session_set_width(workspace->session, mode);
    WsEvent event = {
        .kind = WS_EVT_OPTIONS_CHANGED,
        .buffer = BUFFER_NULL,
        .view = VIEW_NULL,
        .path = SLICE_LIT("width_mode"),
    };
    ws_bus_emit(workspace->bus, &event);
}

/**
 * override the width mode explicitly so later configuration reloads preserve it.
 *
 * @param workspace non-null workspace handle.
 * @param mode character width calculation mode to lock in.
 */
void ws_override_width(Workspace* workspace, WidthMode mode) {
    assert(workspace != nullptr);
    workspace->options.width_mode_overridden = true;
    ws_set_width(workspace, mode);
}
