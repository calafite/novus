/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "overlay.h"

#include "complete.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/types.h"
#include "ex.h"
#include "keymap.h"
#include "lsp/ui.h"
#include "picker.h"
#include "popup.h"
#include "render_internal.h"
#include "term/grid.h"
#include "term/input.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 OVERLAY_INIT_CAP = 8U;

struct OverlayStack {
    Allocator allocator;
    OverlayEntry* entries;
    u32 count;
    u32 cap;
};

/**
 * grow the overlay entry array so at least one additional entry fits.
 *
 * @param stack non-null overlay stack handle.
 * @return success status STATUS_OK, or an overflow or allocation error.
 */
[[nodiscard]] static ExecStatus grow_entries(OverlayStack* stack) {
    if (stack->count < stack->cap) {
        return STATUS_OK;
    }
    u32 next_cap = OVERLAY_INIT_CAP;
    if (stack->cap > 0U) {
        if (stack->cap > UINT32_MAX / 2U) {
            return STATUS_ERR_OVERFLOW;
        }
        next_cap = stack->cap * 2U;
    }
    u64 elem_size = static_cast(u64, sizeof(OverlayEntry));
    u64 old_bytes = static_cast(u64, stack->cap) * elem_size;
    u64 new_bytes = static_cast(u64, next_cap) * elem_size;
    ReallocSpec spec = {
        .memory = stack->entries,
        .old_size = old_bytes,
        .new_size = new_bytes,
        .alignment = static_cast(u64, alignof(OverlayEntry)),
    };
    void* resized = nullptr;
    TRY(allocator_realloc(stack->allocator, spec, &resized));
    stack->entries = static_cast(OverlayEntry*, resized);
    stack->cap = next_cap;
    return STATUS_OK;
}

/**
 * allocate and initialize an empty overlay stack.
 *
 * leaves out_stack unchanged on failure.
 *
 * @param allocator allocator used for stack and entry storage.
 * @param out_stack non-null output receiving the created stack handle.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus overlay_stack_create(Allocator allocator, OverlayStack** out_stack) {
    if (out_stack == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    OverlayStack* stack = nullptr;
    TRY(allocator_new(allocator, OverlayStack, &stack));
    stack->allocator = allocator;
    *out_stack = stack;
    return STATUS_OK;
}

/**
 * release all storage owned by an overlay stack.
 *
 * safely ignores null pointers.
 *
 * @param stack stack handle to tear down, or null for a no-op.
 */
void overlay_stack_destroy(OverlayStack* stack) {
    if (stack == nullptr) {
        return;
    }
    Allocator allocator = stack->allocator;
    u64 cap_bytes = static_cast(u64, stack->cap) * static_cast(u64, sizeof(OverlayEntry));
    allocator_free(allocator, stack->entries, cap_bytes);
    allocator_delete(allocator, OverlayStack, stack);
}

/**
 * register an overlay entry in ascending priority order.
 *
 * ties preserve registration order so later entries sit on top.
 *
 * @param stack non-null overlay stack handle.
 * @param entry overlay context, vtable, and priority descriptor.
 * @return success status STATUS_OK, or an invalid, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus overlay_stack_register(OverlayStack* stack, OverlayEntry entry) {
    if (stack == nullptr || entry.vtable == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (entry.vtable->name == nullptr || entry.vtable->is_active == nullptr) {
        return STATUS_ERR_INVALID;
    }
    TRY(grow_entries(stack));
    u32 slot = stack->count;
    while (slot > 0U && stack->entries[slot - 1U].priority > entry.priority) {
        stack->entries[slot] = stack->entries[slot - 1U];
        slot -= 1U;
    }
    stack->entries[slot] = entry;
    stack->count += 1U;
    return STATUS_OK;
}

/**
 * dispatch an input event across active overlays from highest to lowest priority.
 *
 * stops on the first error or when an overlay sets out_consumed to true.
 *
 * @param stack overlay stack handle, or null for a no-op.
 * @param event input event to route.
 * @param frame per-frame scratch arena passed to overlay handlers.
 * @param out_consumed non-null output set to true when an overlay consumed event.
 * @return success status STATUS_OK, or the first handler or invalid-input error.
 */
[[nodiscard]] ExecStatus overlay_stack_dispatch(
    OverlayStack* stack,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    if (out_consumed == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_consumed = false;
    if (stack == nullptr) {
        return STATUS_OK;
    }
    if (event == nullptr || frame == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 idx = stack->count;
    while (idx > 0U) {
        idx -= 1U;
        OverlayEntry entry = stack->entries[idx];
        if (entry.vtable->handle_event == nullptr) {
            continue;
        }
        if (!entry.vtable->is_active(entry.context)) {
            continue;
        }
        bool consumed = false;
        TRY(entry.vtable->handle_event(entry.context, event, frame, &consumed));
        if (consumed) {
            *out_consumed = true;
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * render active overlays into grid from lowest to highest priority so higher
 * priority overlays paint last on top.
 *
 * @param stack overlay stack handle, or null for a no-op.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena passed to overlay renderers.
 * @return success status STATUS_OK, or the first renderer or invalid-input error.
 */
[[nodiscard]] ExecStatus overlay_stack_render(OverlayStack* stack, CellGrid* grid, Arena* frame) {
    if (stack == nullptr) {
        return STATUS_OK;
    }
    if (grid == nullptr || frame == nullptr) {
        return STATUS_ERR_INVALID;
    }
    for (u32 idx = 0U; idx < stack->count; idx += 1U) {
        OverlayEntry entry = stack->entries[idx];
        if (entry.vtable->render == nullptr) {
            continue;
        }
        if (!entry.vtable->is_active(entry.context)) {
            continue;
        }
        TRY(entry.vtable->render(entry.context, grid, frame));
    }
    return STATUS_OK;
}

/**
 * dismiss the highest-priority active overlay that provides a dismiss callback.
 *
 * @param stack overlay stack handle, or null for a no-op.
 * @return true when an overlay was dismissed, false otherwise.
 */
bool overlay_stack_dismiss_top(OverlayStack* stack) {
    if (stack == nullptr) {
        return false;
    }
    u32 idx = stack->count;
    while (idx > 0U) {
        idx -= 1U;
        OverlayEntry entry = stack->entries[idx];
        if (entry.vtable->dismiss == nullptr) {
            continue;
        }
        if (!entry.vtable->is_active(entry.context)) {
            continue;
        }
        entry.vtable->dismiss(entry.context);
        return true;
    }
    return false;
}

/**
 * return the number of overlay entries registered on the stack.
 *
 * @param stack overlay stack handle, or null.
 * @return registered overlay count, or zero when stack is null.
 */
[[nodiscard]] u32 overlay_stack_count(const OverlayStack* stack) {
    if (stack == nullptr) {
        return 0U;
    }
    return stack->count;
}

/**
 * return an introspection snapshot for the registered overlay at index in
 * ascending priority order.
 *
 * @param stack overlay stack handle, or null.
 * @param index zero-based index below overlay_stack_count(stack).
 * @return snapshot with null name when stack is null or index is out of range.
 */
[[nodiscard]] OverlayInfo overlay_stack_info_at(const OverlayStack* stack, u32 index) {
    if (stack == nullptr || index >= stack->count) {
        return (OverlayInfo){ 0 };
    }
    OverlayEntry entry = stack->entries[index];
    return (OverlayInfo){
        .name = entry.vtable->name,
        .priority = entry.priority,
        .active = entry.vtable->is_active(entry.context),
    };
}

/**
 * report whether the workspace is in a buffer editing mode where popups may run.
 *
 * @param workspace non-null workspace handle.
 * @return true in normal, select, or insert mode.
 */
[[nodiscard]] static bool is_buffer_mode(const Workspace* workspace) {
    EditorMode mode = workspace->modal.mode;
    return mode != MODE_COMMAND && mode != MODE_PICKER;
}

/**
 * report whether the modal picker overlay is active.
 *
 * @param context workspace handle borrowed as opaque context.
 * @return true when workspace mode is MODE_PICKER.
 */
[[nodiscard]] static bool picker_active(const void* context) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    return workspace->modal.mode == MODE_PICKER;
}

/**
 * forward key and paste events to the modal picker overlay.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param event incoming input event.
 * @param frame per-frame scratch arena.
 * @param out_consumed output set to true because the modal picker consumes input.
 * @return execution status from picker event handling.
 */
[[nodiscard]] static ExecStatus picker_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    Workspace* workspace = static_cast(Workspace*, context);
    *out_consumed = true;
    return picker_handle_key(workspace, frame, event);
}

/**
 * render the modal picker overlay and update workspace cursor state.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return execution status from picker rendering.
 */
[[nodiscard]] static ExecStatus picker_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, frame);
    Workspace* workspace = static_cast(Workspace*, context);
    return render_picker_box(workspace, grid, &workspace->overlay_cursor);
}

/**
 * dismiss the active modal picker overlay.
 *
 * @param context workspace handle borrowed as opaque context.
 */
static void picker_dismiss(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    picker_close(workspace);
}

/**
 * report whether the command, search, or filter prompt overlay is active.
 *
 * @param context workspace handle borrowed as opaque context.
 * @return true when workspace mode is MODE_COMMAND.
 */
[[nodiscard]] static bool prompt_active(const void* context) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    return workspace->modal.mode == MODE_COMMAND;
}

/**
 * forward key and paste events to the command prompt overlay.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param event incoming input event.
 * @param frame per-frame scratch arena.
 * @param out_consumed output set to true because the modal prompt consumes input.
 * @return execution status from prompt event handling.
 */
[[nodiscard]] static ExecStatus prompt_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    Workspace* workspace = static_cast(Workspace*, context);
    *out_consumed = true;
    return ex_prompt_key(workspace, frame, event);
}

/**
 * render the command prompt bar and its completion popup.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return execution status from command bar or popup rendering.
 */
[[nodiscard]] static ExecStatus prompt_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, frame);
    Workspace* workspace = static_cast(Workspace*, context);
    TRY(render_cmd_bar(workspace, grid, &workspace->overlay_cursor));
    return popup_render_prompt(workspace, grid, workspace->mouse.hits);
}

/**
 * cancel and dismiss the active command, search, or filter prompt.
 *
 * @param context workspace handle borrowed as opaque context.
 */
static void prompt_dismiss(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    static_cast(void, ex_prompt_cancel(workspace));
}

/**
 * report whether the which-key prefix or register popup is active.
 *
 * @param context workspace handle borrowed as opaque context.
 * @return true when which-key should be shown.
 */
[[nodiscard]] static bool which_key_active(const void* context) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    return popup_which_key_active(workspace);
}

/**
 * render the which-key prefix or register preview popup.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return execution status from which-key rendering.
 */
[[nodiscard]] static ExecStatus which_key_render(void* context, CellGrid* grid, Arena* frame) {
    Workspace* workspace = static_cast(Workspace*, context);
    return popup_render_which_key(workspace, grid, frame);
}

/**
 * dismiss the active which-key popup by clearing pending command state.
 *
 * @param context workspace handle borrowed as opaque context.
 */
static void which_key_dismiss(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    ws_reset_command(workspace);
}

/**
 * report whether the LSP hover popup is active outside the file tree.
 *
 * @param context workspace handle borrowed as opaque context.
 * @return true when hover is open in a buffer editing mode.
 */
[[nodiscard]] static bool hover_active(const void* context) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    if (workspace->tree.focused || !is_buffer_mode(workspace)) {
        return false;
    }
    return lsp_ui_hover_open(workspace->lspui);
}

/**
 * route key events to the hover popup, ignoring non-key events.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param event incoming input event.
 * @param frame per-frame scratch arena.
 * @param out_consumed output set to true when the hover popup consumed the key.
 * @return always STATUS_OK.
 */
[[nodiscard]] static ExecStatus hover_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    static_cast(void, frame);
    if (event->kind != INPUT_EVENT_KEY) {
        *out_consumed = false;
        return STATUS_OK;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    const KeyChord chord = keymap_chord_from_event(event);
    *out_consumed = popup_hover_key(workspace, &chord);
    return STATUS_OK;
}

/**
 * render the hover popup anchored to the current overlay cursor.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return execution status from hover rendering.
 */
[[nodiscard]] static ExecStatus hover_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, frame);
    const Workspace* workspace = static_cast(const Workspace*, context);
    return popup_render_hover(workspace, grid, workspace->overlay_cursor);
}

/**
 * close the active hover popup.
 *
 * @param context workspace handle borrowed as opaque context.
 */
static void hover_dismiss(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    lsp_ui_close_hover(workspace->lspui);
}

/**
 * report whether the insert-mode completion popup is active outside the file tree.
 *
 * @param context workspace handle borrowed as opaque context.
 * @return true when completion is open in insert mode.
 */
[[nodiscard]] static bool comp_active(const void* context) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    if (workspace->tree.focused || workspace->modal.mode != MODE_INSERT) {
        return false;
    }
    return workspace->comp.open;
}

/**
 * route key events to the completion popup, ignoring non-key events.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param event incoming input event.
 * @param frame per-frame scratch arena.
 * @param out_consumed output set to true when the completion popup consumed the key.
 * @return execution status from completion acceptance or STATUS_OK.
 */
[[nodiscard]] static ExecStatus comp_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    static_cast(void, frame);
    if (event->kind != INPUT_EVENT_KEY) {
        *out_consumed = false;
        return STATUS_OK;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    const KeyChord chord = keymap_chord_from_event(event);
    ExecStatus status = STATUS_OK;
    *out_consumed = popup_completion_key(workspace, &chord, &status);
    return status;
}

/**
 * render the completion popup anchored to the current overlay cursor.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return execution status from completion rendering.
 */
[[nodiscard]] static ExecStatus comp_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, frame);
    Workspace* workspace = static_cast(Workspace*, context);
    return popup_render_completion(
        workspace, grid, workspace->overlay_cursor, workspace->mouse.hits
    );
}

/**
 * close the active completion popup.
 *
 * @param context workspace handle borrowed as opaque context.
 */
static void comp_dismiss(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    comp_close(workspace);
}

/**
 * report whether the LSP signature help popup is active outside the file tree.
 *
 * @param context workspace handle borrowed as opaque context.
 * @return true when signature help is open in a buffer editing mode.
 */
[[nodiscard]] static bool sig_active(const void* context) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    if (workspace->tree.focused || !is_buffer_mode(workspace)) {
        return false;
    }
    return lsp_ui_signature_open(workspace->lspui);
}

/**
 * route key events to the signature help popup, ignoring non-key events.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param event incoming input event.
 * @param frame per-frame scratch arena.
 * @param out_consumed output set to true when signature help consumed escape.
 * @return always STATUS_OK.
 */
[[nodiscard]] static ExecStatus sig_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    static_cast(void, frame);
    if (event->kind != INPUT_EVENT_KEY) {
        *out_consumed = false;
        return STATUS_OK;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    const KeyChord chord = keymap_chord_from_event(event);
    *out_consumed = popup_signature_key(workspace, &chord);
    return STATUS_OK;
}

/**
 * render the signature help popup anchored to the current overlay cursor.
 *
 * @param context workspace handle borrowed as opaque context.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return execution status from signature rendering.
 */
[[nodiscard]] static ExecStatus sig_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, frame);
    const Workspace* workspace = static_cast(const Workspace*, context);
    return popup_render_signature(workspace, grid, workspace->overlay_cursor);
}

/**
 * close the active signature help popup.
 *
 * @param context workspace handle borrowed as opaque context.
 */
static void sig_dismiss(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    lsp_ui_close_signature(workspace->lspui);
}

static const OverlayVtable PICKER_OVERLAY = {
    .name = "picker",
    .is_active = picker_active,
    .handle_event = picker_event,
    .render = picker_render,
    .dismiss = picker_dismiss,
};

static const OverlayVtable PROMPT_OVERLAY = {
    .name = "prompt",
    .is_active = prompt_active,
    .handle_event = prompt_event,
    .render = prompt_render,
    .dismiss = prompt_dismiss,
};

static const OverlayVtable WHICH_KEY_OVERLAY = {
    .name = "which_key",
    .is_active = which_key_active,
    .handle_event = nullptr,
    .render = which_key_render,
    .dismiss = which_key_dismiss,
};

static const OverlayVtable HOVER_OVERLAY = {
    .name = "hover",
    .is_active = hover_active,
    .handle_event = hover_event,
    .render = hover_render,
    .dismiss = hover_dismiss,
};

static const OverlayVtable COMPLETION_OVERLAY = {
    .name = "completion",
    .is_active = comp_active,
    .handle_event = comp_event,
    .render = comp_render,
    .dismiss = comp_dismiss,
};

static const OverlayVtable SIGNATURE_OVERLAY = {
    .name = "signature",
    .is_active = sig_active,
    .handle_event = sig_event,
    .render = sig_render,
    .dismiss = sig_dismiss,
};

/**
 * register all built-in editor overlays on workspace's overlay stack.
 *
 * @param workspace non-null workspace with initialized overlay stack.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus overlay_register_ws(Workspace* workspace) {
    assert(workspace != nullptr);
    OverlayStack* stack = workspace->overlays;
    TRY(overlay_stack_register(
        stack, (OverlayEntry){ workspace, &SIGNATURE_OVERLAY, OVERLAY_PRIO_SIGNATURE }
    ));
    TRY(overlay_stack_register(
        stack, (OverlayEntry){ workspace, &COMPLETION_OVERLAY, OVERLAY_PRIO_COMPLETION }
    ));
    TRY(overlay_stack_register(
        stack, (OverlayEntry){ workspace, &HOVER_OVERLAY, OVERLAY_PRIO_HOVER }
    ));
    TRY(overlay_stack_register(
        stack, (OverlayEntry){ workspace, &WHICH_KEY_OVERLAY, OVERLAY_PRIO_WHICH_KEY }
    ));
    TRY(overlay_stack_register(
        stack, (OverlayEntry){ workspace, &PROMPT_OVERLAY, OVERLAY_PRIO_PROMPT }
    ));
    return overlay_stack_register(
        stack, (OverlayEntry){ workspace, &PICKER_OVERLAY, OVERLAY_PRIO_PICKER }
    );
}
