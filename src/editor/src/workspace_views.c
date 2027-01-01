/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#include "workspace_internal.h"
#include "ws_bus.h"
#include "overlay.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "config/format.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/scheduler.h"
#include "core/slice.h"
#include "core/types.h"
#include "cmd_registry.h"
#include "complete.h"
#include "ex_internal.h"
#include "filter.h"
#include "githunk.h"
#include "gitsigns.h"
#include "grammar_install.h"
#include "grep.h"
#include "inspect.h"
#include "job.h"
#include "keymap.h"
#include "lsp_bridge.h"
#include "picker.h"
#include "registers.h"
#include "script_bridge.h"
#include "tree.h"
#include "words.h"
#include "lsp/host.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/layout.h"
#include "ui/theme.h"

#include <assert.h>

/**
 * detach all built-in subsystem lifecycle observers prior to teardown.
 *
 * @param workspace non-null workspace handle.
 */
static void detach_bus_obs(Workspace* workspace) {
    if (workspace->bus == nullptr) {
        return;
    }
    ws_bus_unsubscribe(workspace->bus, workspace->subs.complete);
    ws_bus_unsubscribe(workspace->bus, workspace->subs.words);
    ws_bus_unsubscribe(workspace->bus, workspace->subs.tree);
    ws_bus_unsubscribe(workspace->bus, workspace->subs.gsigns);
    workspace->subs = (WsSubs){ 0 };
}

/**
 * cancel view-scoped work, tear down view resources, and return its slab slot.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to release.
 */
void ws_drop_view(Workspace* workspace, ViewId view) {
    job_cancel_view(workspace, view);
    filter_view_gone(workspace, view);
    session_view_teardown(ws_view(workspace, view));
    session_free_view(workspace->session, view);
}

/**
 * return the count of live views in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open views.
 */
u32 ws_view_count(const Workspace* workspace) {
    assert(workspace != nullptr);
    return session_view_count(workspace->session);
}

/**
 * walk live view identifiers in creation slot order.
 *
 * @param workspace non-null workspace handle.
 * @param after previous view identifier, or VIEW_NULL for the first live view.
 * @return next live view identifier, or VIEW_NULL at the end.
 */
ViewId ws_next_view(const Workspace* workspace, ViewId after) {
    assert(workspace != nullptr);
    return session_next_view(workspace->session, after);
}

/**
 * report the focused view and its buffer on the workspace bus.
 *
 * @param workspace non-null workspace handle, whose state must be settled.
 */
void ws_emit_focus(Workspace* workspace) {
    assert(workspace != nullptr);
    const ViewId focus = session_focus(workspace->session);
    WsEvent event = {
        .kind = WS_EVT_FOCUS_CHANGED,
        .buffer = ws_view_const(workspace, focus)->buffer,
        .view = focus,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &event);
}

/**
 * bind a buffer to a view and reset selection and scroll anchor, without reporting a focus change.
 *
 * @param workspace non-null workspace handle.
 * @param view target view identifier.
 * @param buffer live buffer identifier to bind.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_rebind_view(Workspace* workspace, ViewId view, BufferId buffer) {
    assert(workspace != nullptr);
    assert(!ws_slot_mut(workspace, ws_view(workspace, view)->buffer)->group_open);
    SelectionSet* fresh = nullptr;
    GoalCols goals = { 0 };
    goal_cols_init(&goals, workspace->allocator);
    job_cancel_view(workspace, view);
    filter_view_gone(workspace, view);
    ExecStatus status =
        session_fresh_sel(workspace->allocator, ws_slot_mut(workspace, buffer)->buf, &fresh);
    if (status == STATUS_OK) {
        status = goal_cols_reset(&goals, 1);
    }
    if (status != STATUS_OK) {
        sel_set_destroy(fresh);
        goal_cols_destroy(&goals);
        return status;
    }
    View* target = ws_view(workspace, view);
    sel_set_destroy(target->sel);
    goal_cols_destroy(&target->goals);
    target->sel = fresh;
    target->goals = goals;
    target->buffer = buffer;
    BufferSlot* slot = ws_slot_mut(workspace, buffer);
    target->cfg.tabstop = ws_buffer_layout(workspace, slot).tabstop;
    target->anchor = (ScrollAnchor){ 0 };
    target->ast_hist.len = 0U;
    layout_cache_invalidate_all(target->cache);
    if (view_id_eq(view, session_focus(workspace->session))) {
        ws_reset_command(workspace);
    } else {
        slot->git_fresh = false;
        gsign_slot_mark_stale(&slot->signs);
    }
    return STATUS_OK;
}

/**
 * switch a view to show another buffer with a fresh selection at byte zero.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier.
 * @param buffer live buffer identifier to display.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_bind_buffer(Workspace* workspace, ViewId view, BufferId buffer) {
    TRY(ws_rebind_view(workspace, view, buffer));
    if (view_id_eq(view, session_focus(workspace->session))) {
        ws_emit_focus(workspace);
    }
    return STATUS_OK;
}

/**
 * report whether a buffer is an unused, unnamed, empty, unmodified scratch buffer.
 *
 * @param workspace non-null workspace handle.
 * @param id buffer identifier to inspect.
 * @return true when safe to auto-close after opening a file.
 */
static bool pristine_scratch(const Workspace* workspace, BufferId id) {
    const BufferSlot* slot = ws_slot_ref(workspace, id);
    if (buffer_file_path(slot->buf).len > 0 || slot->group_open) {
        return false;
    }
    if (ws_buffer_dirty(workspace, id) || buffer_total_bytes(slot->buf) > 0) {
        return false;
    }
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            return false;
        }
    }
    return true;
}

/**
 * display a newly opened buffer in a view, retiring an unused pristine scratch buffer.
 *
 * @param workspace non-null workspace handle.
 * @param view target view identifier.
 * @param buffer buffer identifier to display.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_show_opened(Workspace* workspace, ViewId view, BufferId buffer) {
    assert(workspace != nullptr);
    BufferId previous = ws_view_const(workspace, view)->buffer;
    const u64 identity = ws_slot_ref(workspace, previous)->identity;
    TRY(ws_bind_buffer(workspace, view, buffer));
    if (buffer_id_eq(previous, buffer) || !ws_buffer_is(workspace, previous, identity)) {
        return STATUS_OK;
    }
    if (!pristine_scratch(workspace, previous)) {
        return STATUS_OK;
    }
    return ws_close_buffer(workspace, previous, false);
}

/**
 * replace the whole text of a report buffer, mark it saved, and show it in the focused view.
 *
 * other views of the report start over at its first byte, since their old selections may lie past
 * the end of the new text.
 *
 * @param workspace non-null workspace handle.
 * @param id live report buffer identifier.
 * @param text new contents of the report.
 * @return success status STATUS_OK, or an edit or allocation error.
 */
[[nodiscard]] ExecStatus ws_show_report(Workspace* workspace, BufferId id, ByteSlice text) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    BufferApplySpec spec = { .delete_length = buffer_total_bytes(slot->buf), .text = text };
    TRY(buffer_apply_edit(slot->buf, spec, nullptr));
    buffer_mark_saved(slot->buf);
    words_invalidate(&slot->words);
    const ViewId focus = session_focus(workspace->session);
    for (ViewId view = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view);
         view = ws_next_view(workspace, view)) {
        const bool shows = buffer_id_eq(ws_view_const(workspace, view)->buffer, id);
        if (shows && !view_id_eq(view, focus)) {
            TRY(ws_bind_buffer(workspace, view, id));
        }
    }
    return ws_show_opened(workspace, focus, id);
}

/**
 * update a buffer's stored path and language detection after a file rename or move.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param new_path non-empty replacement file path slice.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_buffer_moved_prepared(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path,
    ByteSlice real_path
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    TRY(buffer_set_path(slot->buf, new_path));
    ExecStatus refresh = STATUS_OK;
    if (buffer_has_stat(slot->buf)) {
        refresh = buffer_refresh_disk_stat(slot->buf, scratch, new_path);
    }
    byte_buffer_clear(slot->real_path);
    TRY(byte_buffer_append(slot->real_path, real_path));
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
    lsp_detach_buffer(workspace->lsp, id.raw);
    if (!slot->syntax_overridden) {
        TRY(ws_detect_syntax(workspace, slot, new_path));
    }
    ExecStatus status = lsp_sync_buffer(workspace->lsp, id.raw);
    if (refresh != STATUS_OK) {
        return refresh;
    }
    return status;
}

/** resolve and reserve a moved buffer path before updating its workspace entry. */
[[nodiscard]] ExecStatus ws_buffer_moved(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path
) {
    ByteBuffer* real = nullptr;
    ExecStatus status = ws_resolve_path(workspace->allocator, scratch, new_path, &real);
    if (status == STATUS_OK) {
        BufferSlot* slot = ws_slot_mut(workspace, id);
        status = byte_buffer_reserve(slot->real_path, byte_buffer_length(real));
    }
    if (status == STATUS_OK) {
        status =
            ws_buffer_moved_prepared(workspace, id, scratch, new_path, byte_buffer_slice(real));
    }
    byte_buffer_destroy(real);
    return status;
}

/**
 * move every view off a buffer that is about to close, onto another buffer or a fresh scratch one.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier to release.
 * @param out_created set to the scratch buffer when one had to be created.
 * @param out_refocused set to true when the focused view moved.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus release_views(
    Workspace* workspace,
    BufferId id,
    BufferId* out_created,
    bool* out_refocused
) {
    BufferId replacement = ws_buffer_cycle(workspace, id, true);
    if (buffer_id_eq(replacement, id)) {
        TRY(ws_make_scratch(workspace, &replacement));
        *out_created = replacement;
    }
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (!buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            continue;
        }
        TRY(ws_rebind_view(workspace, view_id, replacement));
        if (view_id_eq(view_id, session_focus(workspace->session))) {
            *out_refocused = true;
        }
    }
    return STATUS_OK;
}

/**
 * close a buffer, switching views to another buffer or a fresh scratch buffer.
 *
 * the buffer stays readable while hooks handle its closing, and is destroyed after they return.
 * views that a hook points back at it are moved off again.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param force true to close even when the buffer has unsaved changes.
 * @return success status STATUS_OK, STATUS_ERR_BUSY when dirty without force, or an error status.
 */
[[nodiscard]] ExecStatus ws_close_buffer(Workspace* workspace, BufferId id, bool force) {
    assert(workspace != nullptr);
    assert(!ws_slot_mut(workspace, id)->group_open);
    if (!force && ws_buffer_dirty(workspace, id)) {
        return STATUS_ERR_BUSY;
    }
    const u64 identity = ws_slot_ref(workspace, id)->identity;
    BufferId created = BUFFER_NULL;
    bool refocused = false;
    TRY(release_views(workspace, id, &created, &refocused));
    WsEvent closed = {
        .kind = WS_EVT_BUF_CLOSED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = byte_buffer_slice(ws_slot_ref(workspace, id)->real_path),
    };
    ws_bus_emit(workspace->bus, &closed);
    if (ws_buffer_is(workspace, id, identity)) {
        TRY(release_views(workspace, id, &created, &refocused));
        ws_slot_destroy(workspace, id);
        ws_sync_tabline(workspace);
    }
    if (!buffer_id_is_null(created) && session_buffer_live(workspace->session, created.raw)) {
        static_cast(void, ws_emit_opened(workspace, created, slice_empty()));
    }
    if (refocused) {
        ws_emit_focus(workspace);
    }
    return STATUS_OK;
}

/**
 * request workspace quit when confirmed or when no buffers are dirty.
 *
 * @param workspace non-null workspace handle.
 * @param confirmed true to ignore dirty buffers.
 * @return true when quit was armed and accepted.
 */
bool ws_try_quit(Workspace* workspace, bool confirmed) {
    assert(workspace != nullptr);
    if (confirmed || ws_dirty_count(workspace) == 0) {
        workspace->modal.quit_requested = true;
        return true;
    }
    return false;
}

/**
 * close the target split or request workspace exit when it is the only view.
 *
 * @param workspace active workspace.
 * @param view target split.
 * @param bang true to ignore unsaved changes.
 * @return success or STATUS_ERR_BUSY when unsaved changes block exit.
 */
[[nodiscard]] ExecStatus ws_quit_view(Workspace* workspace, ViewId view, bool bang) {
    if (ws_view_count(workspace) > 1U) {
        return ws_close_view(workspace, view);
    }
    if (!ws_try_quit(workspace, bang)) {
        ws_set_error(workspace, "unsaved changes: use :q! to quit");
        return STATUS_ERR_BUSY;
    }
    return STATUS_OK;
}

/**
 * keeps the first error of several steps that all have to run.
 *
 * @param first status of the steps so far, updated when it is still a success.
 * @param next status of the latest step.
 */
static void keep_error(ExecStatus* first, ExecStatus next) {
    if (*first == STATUS_OK) {
        *first = next;
    }
}

/**
 * remap one sibling view's selection set, layout cache, anchor, and goal columns.
 *
 * @param workspace non-null workspace handle.
 * @param view non-null sibling view to remap.
 * @param changes non-null forward change set applied to the view's buffer.
 * @return success status STATUS_OK, or a remap error.
 */
static ExecStatus remap_one(Workspace* workspace, View* view, const ChangeSet* changes) {
    const Buffer* buffer = ws_slot_mut(workspace, view->buffer)->buf;
    TRY(sel_set_map(view->sel, changes, SEL_MAP_FORWARD, ASSOC_BEFORE));
    layout_cache_on_changes(view->cache, buffer, changes);
    view->anchor.top_line_byte = change_map_pos(changes, view->anchor.top_line_byte, ASSOC_BEFORE);
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

/**
 * fan out a forward change set to LSP, word index, jumps, jobs, filters, and sibling views.
 * every step runs even after an error, so no sibling view keeps a position outside the text.
 *
 * syntax cache and grammar parse updates are delivered via attached buffer observers on commit.
 *
 * @param workspace non-null workspace handle.
 * @param buffer modified buffer identifier.
 * @param skip view identifier already remapped by the caller, or VIEW_NULL.
 * @param changes non-null forward change set applied to the buffer.
 * @return success status STATUS_OK, or a remap error.
 */
[[nodiscard]] ExecStatus ws_remap_views(
    Workspace* workspace,
    BufferId buffer,
    ViewId skip,
    const ChangeSet* changes
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, buffer);
    ExecStatus status = STATUS_OK;
    keep_error(&status, lsp_on_changes(workspace->lsp, buffer.raw, changes));
    keep_error(&status, words_on_changes(&slot->words, slot->buf, changes));
    jumps_map(session_jumps(workspace->session), buffer.raw, changes);
    lsp_ui_close_hover(workspace->lspui);
    if (workspace->comp.open && workspace->comp.buffer == buffer.raw) {
        workspace->comp.line_start =
            change_map_pos(changes, workspace->comp.line_start, ASSOC_BEFORE);
    }
    keep_error(&status, job_remap_changes(workspace, buffer, changes));
    keep_error(&status, filter_remap_changes(workspace, buffer, changes));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        View* view = ws_view(workspace, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        keep_error(&status, remap_one(workspace, view, changes));
    }
    return status;
}

/**
 * remap one sibling view across an undo or redo step sequence.
 *
 * @param workspace non-null workspace handle.
 * @param view non-null sibling view to remap.
 * @param steps undo step sequence applied to the view's buffer.
 * @param count number of entries in steps.
 * @return success status STATUS_OK, or a remap error.
 */
static ExecStatus remap_one_steps(
    Workspace* workspace,
    View* view,
    const UndoStep* steps,
    u64 count
) {
    const UndoTree* undo = buffer_undo_tree(ws_slot_mut(workspace, view->buffer)->buf);
    for (u64 step = 0; step < count; step += 1U) {
        const UndoNode* node = undo_tree_get_const(undo, steps[step].node_id);
        SelMapDir direction = SEL_MAP_FORWARD;
        if (steps[step].is_inverse) {
            direction = SEL_MAP_INVERSE;
        }
        TRY(sel_set_map(view->sel, undo_node_changes(node), direction, ASSOC_BEFORE));
    }
    UndoStepSlice step_slice = { .items = steps, .count = count };
    view->anchor.top_line_byte =
        undo_steps_map_pos(undo, step_slice, view->anchor.top_line_byte, ASSOC_BEFORE);
    layout_cache_invalidate_all(view->cache);
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

/**
 * fan out undo or redo steps to LSP, word index, jumps, jobs, filters, and sibling views.
 * every step runs even after an error, so no sibling view keeps a position outside the text.
 *
 * syntax cache and grammar parse updates are delivered via attached buffer observers.
 *
 * @param workspace non-null workspace handle.
 * @param buffer modified buffer identifier.
 * @param skip view identifier already remapped by the caller, or VIEW_NULL.
 * @param steps undo step sequence applied to the buffer.
 * @param count number of entries in steps.
 * @return success status STATUS_OK, or a remap error.
 */
[[nodiscard]] ExecStatus ws_remap_steps(
    Workspace* workspace,
    BufferId buffer,
    ViewId skip,
    const UndoStep* steps,
    u64 count
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, buffer);
    ExecStatus status = STATUS_OK;
    keep_error(&status, lsp_on_steps(workspace->lsp, buffer.raw, steps, count));
    keep_error(&status, words_on_steps(&slot->words, slot->buf, steps, count));
    jumps_map_steps(
        session_jumps(workspace->session), buffer.raw, buffer_undo_tree(slot->buf), steps, count
    );
    comp_close_popups(workspace);
    keep_error(&status, job_remap_steps(workspace, buffer, steps, count));
    keep_error(&status, filter_remap_steps(workspace, buffer, steps, count));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        View* view = ws_view(workspace, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        keep_error(&status, remap_one_steps(workspace, view, steps, count));
    }
    return status;
}

/**
 * tear down prompt state, history buffers, search state, and job scratch buffers.
 *
 * @param workspace non-null workspace handle.
 */
static void destroy_scratch(Workspace* workspace) {
    byte_buffer_destroy(workspace->job.search.hits);
    workspace->job.search.hits = nullptr;
    sel_set_destroy(workspace->job.structural.src);
    workspace->job.structural.src = nullptr;
    byte_buffer_destroy(workspace->job.structural.hits);
    workspace->job.structural.hits = nullptr;
    byte_buffer_destroy(workspace->job.structural.text);
    workspace->job.structural.text = nullptr;
    byte_buffer_destroy(workspace->job.structural.tmpl);
    workspace->job.structural.tmpl = nullptr;
    byte_buffer_destroy(workspace->job.structural.slices);
    workspace->job.structural.slices = nullptr;
    byte_buffer_destroy(workspace->last_search.pattern);
    workspace->last_search.pattern = nullptr;
    sel_set_destroy(workspace->prompt.orig_sel);
    workspace->prompt.orig_sel = nullptr;
    byte_buffer_destroy(workspace->prompt.seed);
    workspace->prompt.seed = nullptr;
    byte_buffer_destroy(workspace->prompt.cands);
    workspace->prompt.cands = nullptr;
    byte_buffer_destroy(workspace->prompt.draft);
    workspace->prompt.draft = nullptr;
    byte_buffer_destroy(workspace->prompt.text);
    workspace->prompt.text = nullptr;
    for (u32 kind = 0; kind < PROMPT_HIST_COUNT; kind += 1U) {
        for (u32 entry = 0; entry < PROMPT_HIST_CAP; entry += 1U) {
            byte_buffer_destroy(workspace->prompt_hist[kind].entries[entry]);
            workspace->prompt_hist[kind].entries[entry] = nullptr;
        }
    }
    byte_buffer_destroy(workspace->scratch_buf);
    workspace->scratch_buf = nullptr;
    byte_buffer_destroy(workspace->output);
    workspace->output = nullptr;
}

/**
 * release all resources owned by a workspace and free the workspace handle itself.
 *
 * detaches buffer observers before destroying any syntax cache, grammar parse state, or buffer.
 * safely ignores null pointers.
 *
 * @param workspace workspace to tear down, or null for a no-op.
 */
void ws_destroy(Workspace* workspace) {
    if (workspace == nullptr) {
        return;
    }
    Allocator allocator = workspace->allocator;
    detach_bus_obs(workspace);
    githunk_destroy(workspace->githunk);
    workspace->githunk = nullptr;
    script_bridge_destroy(workspace);
    snip_reg_destroy(workspace->snippets);
    workspace->snippets = nullptr;
    session_destroy(workspace->session);
    workspace->session = nullptr;
    lsp_destroy(workspace->lsp);
    workspace->lsp = nullptr;
    lsp_ui_destroy(workspace->lspui);
    workspace->lspui = nullptr;
    comp_state_destroy(&workspace->comp);
    langconf_destroy(workspace->langconf);
    workspace->langconf = nullptr;
    format_state_destroy(workspace->fmtsave);
    workspace->fmtsave = nullptr;
    grammar_registry_destroy(workspace->grammars);
    workspace->grammars = nullptr;
    job_cancel(workspace);
    grep_cancel(workspace);
    filter_destroy(workspace);
    ginst_destroy(&workspace->ginst);
    gsigns_destroy(&workspace->gsigns);
    picker_destroy(&workspace->picker);
    tree_state_destroy(&workspace->tree);
    mouse_state_destroy(&workspace->mouse);
    theme_destroy(workspace->theme);
    workspace->theme = nullptr;
    destroy_scratch(workspace);
    allocator_delete(allocator, MsgLog, workspace->msg_log);
    workspace->msg_log = nullptr;
    keymap_destroy(&workspace->keymap);
    reg_destroy(&workspace->regs);
    cmd_reg_destroy(workspace->commands);
    workspace->commands = nullptr;
    overlay_stack_destroy(workspace->overlays);
    workspace->overlays = nullptr;
    ws_bus_destroy(workspace->bus);
    workspace->bus = nullptr;
    allocator_delete(allocator, Workspace, workspace);
}

/**
 * initialize prompt, history, search, job, and scratch buffers in a fresh workspace.
 *
 * @param workspace non-null workspace handle.
 */
static void init_scratch(Workspace* workspace) {
    workspace->output = nullptr;
    workspace->scratch_buf = nullptr;
    workspace->prompt.text = nullptr;
    workspace->prompt.draft = nullptr;
    workspace->prompt.hist_cursor = -1;
    workspace->prompt.seed = nullptr;
    workspace->prompt.cands = nullptr;
    workspace->prompt.orig_sel = nullptr;
    for (u32 kind = 0; kind < PROMPT_HIST_COUNT; kind += 1U) {
        for (u32 entry = 0; entry < PROMPT_HIST_CAP; entry += 1U) {
            workspace->prompt_hist[kind].entries[entry] = nullptr;
        }
    }
    workspace->last_search.pattern = nullptr;
    workspace->job.search.hits = nullptr;
    workspace->job.structural.src = nullptr;
    workspace->job.structural.hits = nullptr;
    workspace->job.structural.text = nullptr;
    workspace->job.structural.tmpl = nullptr;
    workspace->job.structural.slices = nullptr;
}

/**
 * allocate heap-backed workspace subsystems, message log, keymap, and opaque session.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus init_subsystems(Workspace* workspace) {
    TRY(allocator_new(workspace->allocator, MsgLog, &workspace->msg_log));
    TRY(session_create(workspace->allocator, &workspace->session));
    TRY(theme_create(workspace->allocator, &workspace->theme));
    TRY(tree_state_init(&workspace->tree, workspace->allocator));
    TRY(mouse_state_init(&workspace->mouse, workspace->allocator));
    TRY(grammar_registry_create(workspace->allocator, &workspace->grammars));
    TRY(langconf_create(workspace->allocator, &workspace->langconf));
    TRY(format_state_create(workspace->allocator, &workspace->fmtsave));
    TRY(lsp_create(workspace->allocator, &workspace->lsp));
    TRY(lsp_ui_create(workspace->allocator, &workspace->lspui));
    lsp_bridge_attach(workspace);
    TRY(ws_bus_create(workspace->allocator, &workspace->bus));
    TRY(ws_attach_bus(workspace));
    TRY(cmd_reg_create(workspace->allocator, &workspace->commands));
    TRY(snip_reg_create(workspace->allocator, &workspace->snippets));
    TRY(ex_register_builtins(workspace->commands));
    TRY(inspect_register(workspace->commands, workspace));
    TRY(grep_register(workspace->commands, workspace));
    TRY(script_bridge_register(workspace->commands, workspace));
    TRY(overlay_stack_create(workspace->allocator, &workspace->overlays));
    TRY(overlay_register_ws(workspace));
    TRY(githunk_create(workspace, &workspace->githunk));
    TRY(byte_buffer_create(workspace->allocator, 0, &workspace->job.structural.text));
    TRY(sel_set_create(workspace->allocator, &workspace->prompt.orig_sel));
    TRY(sel_set_create(workspace->allocator, &workspace->job.structural.src));
    return keymap_init_default(&workspace->keymap, workspace->allocator);
}

/**
 * return the default options used by a fresh workspace and configuration reload.
 *
 * @return initialized workspace option values.
 */
WsOptions ws_options_default(void) {
    WsOptions options = {
        .layout = layout_config_default(),
        .ui = ui_options_default(),
        .undo_limit = UNDO_LIMIT_UNLIMITED,
        .filter_jobs = min_u32(proc_online_cpus(), FILTER_JOBS_MAX),
        .completion_delay_ms = 150,
        .completion_min_chars = 2,
        .expandtab = true,
        .auto_pairs = true,
        .auto_completion = true,
        .width_mode_overridden = false,
    };
    options.layout.relative_line_numbers = true;
    return options;
}

/**
 * return the allocator injected when initializing workspace.
 *
 * @param workspace non-null workspace handle.
 * @return allocator used for workspace-owned allocations.
 */
[[nodiscard]] Allocator ws_allocator(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->allocator;
}

/**
 * initialize a workspace opening an initial file or empty scratch buffer.
 *
 * @param workspace allocated workspace storage to initialize, must not be null.
 * @param allocator allocator used for all workspace-owned allocations.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path initial file path, or empty for a scratch buffer.
 * @param spec terminal dimensions from the open request.
 * @return success status STATUS_OK, or an initialization or file error.
 */
[[nodiscard]] static ExecStatus ws_open_initial(
    Workspace* workspace,
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    WsOpenSpec spec
) {
    assert(workspace != nullptr);
    *workspace = (Workspace){
        .allocator = allocator,
        .view_dims = { .rows = spec.rows, .cols = spec.cols },
    };
    reg_init(&workspace->regs, allocator);
    ginst_init(&workspace->ginst);
    gsigns_init(&workspace->gsigns);
    comp_state_init(&workspace->comp, allocator);
    init_scratch(workspace);
    workspace->timing.job_step_bytes = JOB_BYTES_UNLIMITED;
    workspace->timing.job_immediate_ns = DEFAULT_STEP_BUDGET_NS;
    workspace->timing.syntax_step_lines = SYNTAX_LINES_UNLIMITED;
    workspace->timing.syntax_render_ns = DEFAULT_STEP_BUDGET_NS / 2U;
    workspace->timing.clock_minute = -1;
    picker_init(&workspace->picker, allocator);
    workspace->options = ws_options_default();
    workspace->modal.reg = REG_DEFAULT;
    TRY(init_subsystems(workspace));
    BufferId first = BUFFER_NULL;
    if (path.len == 0) {
        TRY(ws_new_scratch(workspace, &first));
    } else {
        TRY(ws_open_file(workspace, scratch, path, &first));
    }
    TRY(ws_first_view(workspace, first));
    ws_relayout(workspace);
    return STATUS_OK;
}

/**
 * allocate and initialize a workspace opening multiple files, deduplicating identical real paths.
 *
 * leaves nothing allocated and out_ws unchanged if initialization fails.
 *
 * @param allocator allocator used for all workspace-owned allocations.
 * @param scratch scratch arena for filesystem path resolution.
 * @param spec initial file path list and terminal dimensions.
 * @param out_ws non-null output receiving the allocated opaque workspace handle.
 * @return success status STATUS_OK, or an initialization or file error.
 */
[[nodiscard]] ExecStatus ws_create(
    Allocator allocator,
    Arena* scratch,
    WsOpenSpec spec,
    Workspace** out_ws
) {
    assert(out_ws != nullptr);
    Workspace* workspace = nullptr;
    TRY(allocator_new(allocator, Workspace, &workspace));
    ByteSlice first_path = slice_empty();
    if (spec.count > 0) {
        first_path = spec.paths[0];
    }
    ExecStatus status = ws_open_initial(workspace, allocator, scratch, first_path, spec);
    for (u32 slot = 1; status == STATUS_OK && slot < spec.count; slot += 1U) {
        BufferId id = BUFFER_NULL;
        status = ws_open_file(workspace, scratch, spec.paths[slot], &id);
    }
    if (status != STATUS_OK) {
        ws_destroy(workspace);
        return status;
    }
    *out_ws = workspace;
    return STATUS_OK;
}
