/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2027-01-01
 */
#include "editor.h"
#include "editor_internal.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "command.h"
#include "complete.h"
#include "edit_ops.h"
#include "ex.h"
#include "feedback.h"
#include "filter.h"
#include "gitsigns.h"
#include "grammar_install.h"
#include "grep.h"
#include "insert.h"
#include "job.h"
#include "keymap.h"
#include "lsp_cmd.h"
#include "msgbuf.h"
#include "picker.h"
#include "search.h"
#include "structural.h"
#include "tree.h"
#include "lsp/feature.h"
#include "selection/motion.h"
#include "term/input.h"
#include "term/layout.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <assert.h>

static constexpr u64 NS_PER_MS = 1000000ULL;
static constexpr u32 EDITOR_GUIDE_WIDTH_MAX = 32U;

/**
 * resolve a modal transition originating from MODE_NORMAL.
 *
 * @param event modal transition event to apply.
 * @param out_next destination receiving the target mode when allowed.
 * @return true when the transition is permitted.
 */
[[nodiscard]] static bool next_from_normal(EditorModeEvent event, EditorMode* out_next) {
    switch (event) {
    case MODE_EVENT_ENTER_INSERT:
        *out_next = MODE_INSERT;
        return true;
    case MODE_EVENT_ENTER_SELECT:
    case MODE_EVENT_TOGGLE_SELECT:
        *out_next = MODE_SELECT;
        return true;
    case MODE_EVENT_ENTER_COMMAND:
        *out_next = MODE_COMMAND;
        return true;
    case MODE_EVENT_ENTER_PICKER:
        *out_next = MODE_PICKER;
        return true;
    case MODE_EVENT_ESCAPE:
    case MODE_EVENT_RETURN_SELECT:
        return false;
    }
    return false;
}

/**
 * resolve a modal transition originating from MODE_SELECT.
 *
 * @param event modal transition event to apply.
 * @param out_next destination receiving the target mode when allowed.
 * @return true when the transition is permitted.
 */
[[nodiscard]] static bool next_from_select(EditorModeEvent event, EditorMode* out_next) {
    switch (event) {
    case MODE_EVENT_ENTER_INSERT:
        *out_next = MODE_INSERT;
        return true;
    case MODE_EVENT_TOGGLE_SELECT:
    case MODE_EVENT_ESCAPE:
        *out_next = MODE_NORMAL;
        return true;
    case MODE_EVENT_ENTER_COMMAND:
        *out_next = MODE_COMMAND;
        return true;
    case MODE_EVENT_ENTER_PICKER:
        *out_next = MODE_PICKER;
        return true;
    case MODE_EVENT_ENTER_SELECT:
    case MODE_EVENT_RETURN_SELECT:
        return false;
    }
    return false;
}

/**
 * resolve a modal transition originating from MODE_INSERT.
 *
 * @param event modal transition event to apply.
 * @param out_next destination receiving the target mode when allowed.
 * @return true when the transition is permitted.
 */
[[nodiscard]] static bool next_from_insert(EditorModeEvent event, EditorMode* out_next) {
    switch (event) {
    case MODE_EVENT_ESCAPE:
        *out_next = MODE_NORMAL;
        return true;
    case MODE_EVENT_ENTER_COMMAND:
        *out_next = MODE_COMMAND;
        return true;
    case MODE_EVENT_ENTER_INSERT:
    case MODE_EVENT_ENTER_SELECT:
    case MODE_EVENT_TOGGLE_SELECT:
    case MODE_EVENT_ENTER_PICKER:
    case MODE_EVENT_RETURN_SELECT:
        return false;
    }
    return false;
}

/**
 * resolve a modal transition originating from MODE_COMMAND.
 *
 * @param event modal transition event to apply.
 * @param out_next destination receiving the target mode when allowed.
 * @return true when the transition is permitted.
 */
[[nodiscard]] static bool next_from_command(EditorModeEvent event, EditorMode* out_next) {
    switch (event) {
    case MODE_EVENT_ESCAPE:
        *out_next = MODE_NORMAL;
        return true;
    case MODE_EVENT_RETURN_SELECT:
        *out_next = MODE_SELECT;
        return true;
    case MODE_EVENT_ENTER_INSERT:
    case MODE_EVENT_ENTER_SELECT:
    case MODE_EVENT_TOGGLE_SELECT:
    case MODE_EVENT_ENTER_COMMAND:
    case MODE_EVENT_ENTER_PICKER:
        return false;
    }
    return false;
}

/**
 * compute the next editor mode for an event, returning false when rejected.
 *
 * @param current active editor mode.
 * @param event modal transition event to apply.
 * @param out_next destination receiving the target mode when allowed.
 * @return true when the transition is permitted, false otherwise.
 */
[[nodiscard]] static bool next_mode_state(
    EditorMode current,
    EditorModeEvent event,
    EditorMode* out_next
) {
    switch (current) {
    case MODE_NORMAL:
        return next_from_normal(event, out_next);
    case MODE_SELECT:
        return next_from_select(event, out_next);
    case MODE_INSERT:
        return next_from_insert(event, out_next);
    case MODE_COMMAND:
        return next_from_command(event, out_next);
    case MODE_PICKER:
        if (event == MODE_EVENT_ESCAPE) {
            *out_next = MODE_NORMAL;
            return true;
        }
        return false;
    }
    return false;
}

/**
 * apply one modal transition event to mode.
 *
 * @param mode mutable editor mode pointer.
 * @param event modal transition event to apply.
 * @return success on transition, conflict when rejected, or invalid for null input.
 */
[[nodiscard]] ExecStatus editor_mode_transition(EditorMode* mode, EditorModeEvent event) {
    if (mode == nullptr) {
        return STATUS_ERR_INVALID;
    }
    EditorMode next = *mode;
    if (!next_mode_state(*mode, event, &next)) {
        return STATUS_ERR_CONFLICT;
    }
    *mode = next;
    return STATUS_OK;
}

/**
 * map a pending start event to the target pending state it enters from idle.
 *
 * @param event pending event to translate.
 * @param out_target destination receiving the corresponding pending state.
 * @return true for start events allowed from PENDING_NONE, false otherwise.
 */
[[nodiscard]] static bool pending_start_target(PendingEvent event, PendingKind* out_target) {
    switch (event) {
    case PENDING_EVENT_GOTO:
        *out_target = PENDING_GOTO;
        return true;
    case PENDING_EVENT_MATCH:
        *out_target = PENDING_MATCH;
        return true;
    case PENDING_EVENT_SPACE:
        *out_target = PENDING_SPACE;
        return true;
    case PENDING_EVENT_WINDOW:
        *out_target = PENDING_WINDOW;
        return true;
    case PENDING_EVENT_NEXT:
        *out_target = PENDING_NEXT;
        return true;
    case PENDING_EVENT_PREV:
        *out_target = PENDING_PREV;
        return true;
    case PENDING_EVENT_GIT:
        *out_target = PENDING_GIT;
        return true;
    case PENDING_EVENT_FIND_NEXT:
        *out_target = PENDING_FIND_NEXT;
        return true;
    case PENDING_EVENT_TILL_NEXT:
        *out_target = PENDING_TILL_NEXT;
        return true;
    case PENDING_EVENT_FIND_PREV:
        *out_target = PENDING_FIND_PREV;
        return true;
    case PENDING_EVENT_TILL_PREV:
        *out_target = PENDING_TILL_PREV;
        return true;
    case PENDING_EVENT_REPLACE:
        *out_target = PENDING_REPLACE;
        return true;
    case PENDING_EVENT_REGISTER:
        *out_target = PENDING_REGISTER;
        return true;
    case PENDING_EVENT_TEXTOBJ_INSIDE:
        *out_target = PENDING_TEXTOBJ_INSIDE;
        return true;
    case PENDING_EVENT_TEXTOBJ_AROUND:
        *out_target = PENDING_TEXTOBJ_AROUND;
        return true;
    case PENDING_EVENT_SURROUND_ADD:
        *out_target = PENDING_SURROUND_ADD;
        return true;
    case PENDING_EVENT_SURROUND_DELETE:
        *out_target = PENDING_SURROUND_DELETE;
        return true;
    case PENDING_EVENT_SURROUND_FROM:
        *out_target = PENDING_SURROUND_REPLACE_FROM;
        return true;
    case PENDING_EVENT_CLEAR:
    case PENDING_EVENT_SURROUND_TO:
        return false;
    }
    return false;
}

/**
 * apply one pending-key transition event to pending.
 *
 * @param pending mutable pending state pointer.
 * @param event pending transition event to apply.
 * @return success on transition, conflict when rejected, or invalid for null input.
 */
[[nodiscard]] ExecStatus editor_pending_transition(PendingKind* pending, PendingEvent event) {
    if (pending == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (event == PENDING_EVENT_CLEAR) {
        *pending = PENDING_NONE;
        return STATUS_OK;
    }
    switch (*pending) {
    case PENDING_NONE: {
        PendingKind target = PENDING_NONE;
        if (!pending_start_target(event, &target)) {
            return STATUS_ERR_CONFLICT;
        }
        *pending = target;
        return STATUS_OK;
    }
    case PENDING_SURROUND_REPLACE_FROM:
        if (event != PENDING_EVENT_SURROUND_TO) {
            return STATUS_ERR_CONFLICT;
        }
        *pending = PENDING_SURROUND_REPLACE_TO;
        return STATUS_OK;
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
    case PENDING_GIT:
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
    case PENDING_REPLACE:
    case PENDING_REGISTER:
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
    case PENDING_SURROUND_ADD:
    case PENDING_SURROUND_DELETE:
    case PENDING_SURROUND_REPLACE_TO:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * resolve the currently focused view and its backing buffer into an edit
 * context.
 *
 * @param workspace active workspace, must not be null.
 * @return resolved edit context for the focused view.
 */
[[nodiscard]] EditCtx editor_focus(Workspace* workspace) {
    assert(workspace != nullptr);

    View* view = ws_focused_view(workspace);
    BufferSlot* slot = ws_buffer(workspace, view->buffer);
    return (EditCtx){
        .ws = workspace,
        .view_id = session_focus(workspace->session),
        .view = view,
        .slot = slot,
        .buf = slot->buf,
    };
}

/**
 * build a motion context from the focused view and buffer configuration.
 *
 * @param context active edit context, must not be null.
 * @return motion context bound to the context buffer and view settings.
 */
[[nodiscard]] MotionCtx editor_motion_ctx(const EditCtx* context) {
    assert(context != nullptr);

    return (MotionCtx){
        .buf = context->buf,
        .tabstop = context->view->cfg.tabstop,
        .width_mode = context->view->cfg.width_mode,
    };
}

/**
 * return the height in terminal rows of the focused view text area.
 *
 * @param context active edit context, must not be null.
 * @return text viewport row count.
 */
[[nodiscard]] u16 editor_view_rows(const EditCtx* context) {
    assert(context != nullptr);

    return ws_view_rect(context->view).h;
}

/**
 * return the focused view text viewport rectangle, clamped to at least one
 * column and one row.
 *
 * @param context active edit context, must not be null.
 * @return non-empty viewport rectangle.
 */
[[nodiscard]] ViewRect editor_view_rect(const EditCtx* context) {
    assert(context != nullptr);

    const ViewRect rect = ws_view_rect(context->view);
    u16 width = rect.w;
    if (width == 0U) {
        width = 1U;
    }
    u16 height = rect.h;
    if (height == 0U) {
        height = 1U;
    }
    return (ViewRect){
        .x = rect.x,
        .y = rect.y,
        .w = width,
        .h = height,
    };
}

/**
 * build the rendering and visual motion layout environment for the edit
 * context, including theme colors, cursorline, inlay hints, and indent guides.
 *
 * @param context active edit context, must not be null.
 * @return populated layout environment for the context view and buffer.
 */
[[nodiscard]] LayoutEnv editor_layout_env(EditCtx* context) {
    assert(context != nullptr);

    LayoutEnv env = layout_env_make(
        context->view->cache, context->buf, &context->view->cfg, editor_view_rect(context)
    );
    const Theme* theme = context->ws->theme;
    env.colors.fg = theme_role_color(theme, THEME_ROLE_FG);
    env.colors.bg = theme_role_color(theme, THEME_ROLE_BG);
    env.colors.gutter_fg = theme_role_color(theme, THEME_ROLE_GUTTER_FG);
    env.colors.gutter_bg = theme_role_color(theme, THEME_ROLE_GUTTER_BG);
    env.colors.gutter_active_fg = theme_role_color(theme, THEME_ROLE_GUTTER_ACTIVE_FG);
    env.colors.gutter_active_attrs = CELL_ATTR_BOLD;

    const UiOptions* ui = &context->ws->options.ui;
    if (ui->cursorline && view_id_eq(context->view_id, session_focus(context->ws->session))) {
        env.colors.cursorline_bg = theme_role_color(theme, THEME_ROLE_CURSORLINE_BG);
    }
    if (ui->inlay_hints) {
        const LspHints* hints = lsp_doc_hints(context->slot->lsp);
        env.virt.items = lsp_hints_items(hints);
        env.virt.text = lsp_hints_text(hints);
        env.virt.count = lsp_hints_count(hints);
        env.virt.epoch = lsp_hints_epoch(hints);
        env.virt.fg = theme_role_color(theme, THEME_ROLE_INLAY_HINT_FG);
        env.virt.bg = theme_role_color(theme, THEME_ROLE_INLAY_HINT_BG);
        env.virt.type_fg = theme_role_color(theme, THEME_ROLE_SYN_TYPE);
        env.virt.parameter_fg = theme_role_color(theme, THEME_ROLE_SYN_VARIABLE);
        env.virt.attrs = CELL_ATTR_ITALIC;
        env.virt.cursor_before = context->ws->modal.mode == MODE_INSERT;
    }
    if (ui->indent_guides) {
        const u32 width = ws_indent_width(context->ws, context->slot, context->view->cfg.tabstop);
        env.guides.width = narrow_u8(min_u32(max_u32(width, 1U), EDITOR_GUIDE_WIDTH_MAX));
        env.guides.fg = theme_role_color(theme, THEME_ROLE_INDENT_GUIDE_FG);
        env.guides.ascii = !ui->icons;
    }
    return env;
}

/**
 * toggle soft line wrapping on the focused view and invalidate its cached
 * layout state.
 *
 * @param context active edit context, must not be null.
 */
void editor_toggle_wrap(EditCtx* context) {
    assert(context != nullptr);

    context->view->cfg.wrap = !context->view->cfg.wrap;
    context->view->anchor.top_visual_row = 0U;
    context->view->anchor.horiz_col = 0U;
    layout_cache_invalidate_all(context->view->cache);
}

/**
 * enter a pending multi-key state via the FSM and record its UTF-8 display key.
 *
 * @param context active edit context, must not be null.
 * @param event pending transition event to enter.
 * @param key unicode scalar pressed to start the pending sequence.
 * @return success on transition, or STATUS_ERR_CONFLICT if rejected.
 */
[[nodiscard]] ExecStatus editor_set_pending(EditCtx* context, PendingEvent event, u32 key) {
    assert(context != nullptr);

    TRY(editor_pending_transition(&context->ws->modal.pending, event));
    u8 bytes[4];
    const u8 length = utf8_encode(key, bytes);
    if (static_cast(u32, context->ws->modal.pending_len) + length <= EDITOR_PENDING_CAP) {
        core_memcpy(
            context->ws->modal.pending_keys + context->ws->modal.pending_len, bytes, length
        );
        context->ws->modal.pending_len =
            narrow_u8(static_cast(u32, context->ws->modal.pending_len) + length);
    }
    return STATUS_OK;
}

/**
 * format save completion or failure feedback into workspace status state and
 * arm overwrite confirmation on external modification conflicts.
 *
 * @param context active edit context, must not be null.
 * @param id saved buffer, must be live.
 * @param status status returned by buffer save.
 * @param forced true when the caller already armed forced overwrite.
 */
static void report_save(EditCtx* context, BufferId id, ExecStatus status, bool forced) {
    assert(context != nullptr);

    switch (status) {
    case STATUS_OK:
        if (buffer_durability_unknown(ws_buffer_const(context->ws, id)->buf)) {
            ws_set_message(context->ws, "file replaced; may not survive a power loss");
        } else {
            feedback_file(context->ws, id, "saved");
        }
        break;
    case STATUS_ERR_CONFLICT:
        ws_set_error(context->ws, "file changed on disk: Ctrl-S again to overwrite");
        context->ws->modal.save_armed = !forced;
        break;
    case STATUS_ERR_INVALID:
        ws_set_error(context->ws, "save failed: no usable file name");
        break;
    case STATUS_ERR_UNSUPPORTED:
        ws_set_error(context->ws, "safe file publication is unsupported");
        break;
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(context->ws, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        ws_set_error(context->ws, "save failed: out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        ws_set_error(context->ws, "save failed: I/O error");
        break;
    }
}

/**
 * append the retained recovery path to a failed save message.
 *
 * @param context active edit context
 * @param id saved buffer, must be live.
 */
static void report_save_recovery(EditCtx* context, BufferId id) {
    const Buffer* buffer = ws_buffer_const(context->ws, id)->buf;
    ByteSlice path = buffer_recovery_path(buffer);
    if (path.len == 0) {
        return;
    }
    MsgBuf message = { 0 };
    msgbuf_append(&message, SLICE_LIT("save failed; recovery copy: "));
    msgbuf_append(&message, path);
    msgbuf_publish_error(context->ws, &message);
}

/**
 * commit any open insert group and write the focused buffer to disk. a save
 * callback may close the view or the buffer, so neither is read afterwards
 * unless the buffer is still live.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying scratch arena and armed flags.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] ExecStatus editor_act_save(EditCtx* context, const EditorDispatch* dispatch) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    Workspace* workspace = context->ws;
    const BufferId id = context->view->buffer;
    const u64 identity = ws_buffer_const(workspace, id)->identity;
    ExecStatus status =
        ws_save_buffer(workspace, id, dispatch->frame, slice_empty(), dispatch->save_was);
    if (!session_buffer_live(workspace->session, id.raw)) {
        return STATUS_OK;
    }
    if (ws_buffer_const(workspace, id)->identity != identity) {
        return STATUS_OK;
    }
    report_save(context, id, status, dispatch->save_was);
    if (status != STATUS_OK) {
        report_save_recovery(context, id);
    }
    return STATUS_OK;
}

/**
 * commit any open insert group and attempt to quit the workspace, arming
 * quit confirmation with the supplied message if modified buffers block exit.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying armed quit state.
 * @param armed_message prompt displayed when unsaved buffers require confirmation.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] ExecStatus editor_act_quit(
    EditCtx* context,
    const EditorDispatch* dispatch,
    const char* armed_message
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);
    assert(armed_message != nullptr);

    TRY(ins_commit(context));
    if (!ws_try_quit(context->ws, dispatch->quit_was)) {
        context->ws->modal.quit_armed = true;
        ws_set_message(context->ws, armed_message);
    }
    return STATUS_OK;
}

/**
 * commit any open insert group and close the focused view, falling back to
 * workspace quit handling when closing the final view.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying armed quit state.
 * @return success on completion, or a commit or view close error.
 */
[[nodiscard]] ExecStatus editor_win_close(EditCtx* context, const EditorDispatch* dispatch) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    ExecStatus status = ws_close_view(context->ws, context->view_id);
    if (status == STATUS_ERR_BUSY) {
        return editor_act_quit(context, dispatch, "unsaved changes: Ctrl-w q again to quit");
    }
    return status;
}

/**
 * commit any open insert group and split the focused view horizontally or
 * vertically.
 *
 * @param context active edit context, must not be null.
 * @param kind split direction.
 * @return success on completion, or a commit or split error.
 */
[[nodiscard]] ExecStatus editor_win_split(EditCtx* context, SplitKind kind) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return ws_split(context->ws, context->view_id, kind, BUFFER_NULL, nullptr);
}

/**
 * commit any open insert group and move focus toward the requested split
 * neighbor.
 *
 * @param context active edit context, must not be null.
 * @param direction directional focus target.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] ExecStatus editor_win_focus(EditCtx* context, FocusDir direction) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    static_cast(void, ws_focus_direction(context->ws, direction));
    return STATUS_OK;
}

/**
 * commit any open insert group and cycle focus to the next split view.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] ExecStatus editor_win_next(EditCtx* context) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    ws_focus_cycle(context->ws, true);
    return STATUS_OK;
}

/**
 * commit any open insert group and close all split views except the focused
 * view.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or a commit or layout error.
 */
[[nodiscard]] ExecStatus editor_win_only(EditCtx* context) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return ws_only(context->ws, context->view_id);
}

/**
 * commit any open insert group and switch the focused view to the next or
 * previous buffer in the workspace ring.
 *
 * @param context active edit context, must not be null.
 * @param forward true for next buffer, false for previous buffer.
 * @return success on completion, or a commit or view buffer switch error.
 */
[[nodiscard]] ExecStatus editor_buf_cycle(EditCtx* context, bool forward) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    const BufferId next_buffer = ws_buffer_cycle(context->ws, context->view->buffer, forward);
    TRY(ws_bind_buffer(context->ws, context->view_id, next_buffer));
    feedback_buffer_switched(context->ws);
    return STATUS_OK;
}

/**
 * run a motion either as an insert-mode cursor step or as a normal/select
 * motion command with the current prefix count.
 *
 * @param context active edit context, must not be null.
 * @param kind motion kind to execute.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] ExecStatus editor_act_motion(EditCtx* context, MotionKind kind) {
    assert(context != nullptr);

    if (context->ws->modal.mode == MODE_INSERT) {
        return ins_move(context, kind);
    }
    return cmd_motion(context, kind, context->ws->modal.count, slice_empty());
}

/**
 * scroll up or down by one viewport height multiplied by the current prefix
 * count.
 *
 * @param context active edit context, must not be null.
 * @param down true to page downward, false to page upward.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] ExecStatus editor_act_page(EditCtx* context, bool down) {
    assert(context != nullptr);

    const u64 rows = max_u64(editor_view_rows(context), 1U);
    const u64 steps = rows * max_u32(context->ws->modal.count, 1U);
    const u32 count = narrow_u32(min_u64(steps, EDITOR_COUNT_MAX));
    MotionKind kind = MOTION_UP;
    if (down) {
        kind = MOTION_DOWN;
    }
    return cmd_motion(context, kind, count, slice_empty());
}

/**
 * commit any open insert group and open the interactive regex search prompt.
 *
 * @param context active edit context, must not be null.
 * @param direction initial search direction.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] ExecStatus editor_open_search(EditCtx* context, RegexDir direction) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return search_prompt_open(context->ws, direction, context->ws->modal.count);
}

/**
 * commit any open insert group and open a structural selection prompt.
 *
 * @param context active edit context, must not be null.
 * @param kind structural prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] ExecStatus editor_open_struct(EditCtx* context, PromptKind kind) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return structural_prompt_open(context->ws, kind);
}

/**
 * commit any open insert group and open an external shell filter prompt.
 *
 * @param context active edit context, must not be null.
 * @param kind filter prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] ExecStatus editor_open_filter(EditCtx* context, PromptKind kind) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return filter_prompt_open(context->ws, kind);
}

/**
 * commit any open insert group and execute a bound ex command string,
 * suppressing non-OOM command errors because ex reports them on the status line.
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
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    ExecStatus status = ex_exec_line(context->ws, dispatch->frame, command);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * commit any open insert group and open the workspace file picker,
 * translating directory errors into a status line message.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus editor_open_files(EditCtx* context, const EditorDispatch* dispatch) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    ExecStatus status = picker_open_files(context->ws, dispatch->frame, slice_empty());
    if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        ws_set_message(context->ws, "cannot open directory");
        return STATUS_OK;
    }
    return status;
}

/**
 * commit any open insert group and open the live workspace grep picker.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus editor_open_grep(EditCtx* context, const EditorDispatch* dispatch) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    ExecStatus status = grep_open(context->ws, dispatch->frame, slice_empty(), slice_empty());
    if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        return STATUS_OK;
    }
    return status;
}

/**
 * commit any open insert group and issue an LSP symbol navigation request.
 *
 * @param context active edit context, must not be null.
 * @param kind LSP navigation target kind.
 * @return success on completion, or a commit or LSP request error.
 */
[[nodiscard]] ExecStatus editor_lsp_nav(EditCtx* context, LfeatNav kind) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return lfeat_navigate(context->ws->lsp, kind);
}

/**
 * commit any open insert group and dispatch a parameterless workspace-level
 * prompt, picker, diagnostic, git hunk, LSP, or jump operation.
 *
 * @param context active edit context, must not be null.
 * @param operation workspace operation to invoke after committing insert state.
 * @return success on completion, or a commit or operation error.
 */
[[nodiscard]] ExecStatus editor_commit_op(EditCtx* context, EditorCommitOp operation) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    switch (operation) {
    case COMMIT_CMD_PROMPT:
        return ex_prompt_open(context->ws, PROMPT_COMMAND);
    case COMMIT_PICKER_BUFFERS:
        return picker_open_buffers(context->ws);
    case COMMIT_PICKER_DIAGNOSTICS:
        return picker_open_diagnostics(context->ws);
    case COMMIT_DIAG_NEXT:
        return lcmd_diag_goto(context->ws, true);
    case COMMIT_DIAG_PREV:
        return lcmd_diag_goto(context->ws, false);
    case COMMIT_GIT_NEXT:
        return gsigns_goto(context->ws, true);
    case COMMIT_GIT_PREV:
        return gsigns_goto(context->ws, false);
    case COMMIT_LSP_HOVER:
        return lfeat_hover(context->ws->lsp);
    case COMMIT_LSP_SIGNATURE:
        return lfeat_signature(context->ws->lsp);
    case COMMIT_LSP_FORMAT:
        return lfeat_format(context->ws->lsp);
    case COMMIT_LSP_RENAME:
        return lfeat_rename_prompt(context->ws->lsp);
    case COMMIT_LSP_CODE_ACTION:
        return lfeat_code_actions(context->ws->lsp);
    case COMMIT_JUMP_BACK:
        return lcmd_jump_step(context->ws, false);
    case COMMIT_JUMP_FORWARD:
        return lcmd_jump_step(context->ws, true);
    }
    return STATUS_OK;
}

/**
 * cancel active background jobs, shell filters, and grammar installations,
 * posting a cancellation notice if anything was running.
 *
 * @param context active edit context, must not be null.
 */
void editor_act_cancel(EditCtx* context) {
    assert(context != nullptr);

    bool had_work = editor_has_jobs(context->ws) || editor_has_filter(context->ws);
    if (ginst_has_active(context->ws)) {
        had_work = true;
    }
    if (editor_has_jobs(context->ws)) {
        job_cancel(context->ws);
    }
    if (editor_has_filter(context->ws)) {
        filter_cancel(context->ws);
    }
    if (ginst_has_active(context->ws)) {
        ginst_cancel(context->ws);
    }
    if (had_work) {
        ws_set_message(context->ws, "cancelled");
    }
}

/**
 * handle escape in the active editor mode, returning from insert, select,
 * command prompt, or picker mode back toward normal mode.
 *
 * @param context active edit context, must not be null.
 * @return success on completion, or an insert escape or prompt cancel error.
 */
[[nodiscard]] ExecStatus editor_act_escape(EditCtx* context) {
    assert(context != nullptr);

    switch (context->ws->modal.mode) {
    case MODE_INSERT:
        return ins_escape(context);
    case MODE_SELECT:
        return editor_mode_transition(&context->ws->modal.mode, MODE_EVENT_ESCAPE);
    case MODE_COMMAND:
        return ex_prompt_cancel(context->ws);
    case MODE_PICKER:
        picker_close(context->ws);
        return STATUS_OK;
    case MODE_NORMAL:
        return STATUS_OK;
    }
    return STATUS_OK;
}
/**
 * dispatch one terminal input event through the pure editor state machine
 * and synchronize the file tree view afterward.
 *
 * @param workspace active workspace, must not be null.
 * @param event decoded input event to process, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds used for insert idle tracking.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or a command, edit, or tree sync error.
 */
[[nodiscard]] ExecStatus editor_handle_event(
    Workspace* workspace,
    const InputEvent* event,
    u64 now_ns,
    Arena* frame
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    ViewId before_view = session_focus(workspace->session);
    const View* before_ref = ws_focused_view_const(workspace);
    BufferId before_buf = before_ref->buffer;
    u64 before_head = sel_set_primary(before_ref->sel).head;

    TRY(editor_dispatch_ev(workspace, event, now_ns, frame));

    ViewId after_view = session_focus(workspace->session);
    const View* after_ref = ws_focused_view_const(workspace);
    BufferId after_buf = after_ref->buffer;
    u64 after_head = sel_set_primary(after_ref->sel).head;
    bool moved = !view_id_eq(before_view, after_view) || !buffer_id_eq(before_buf, after_buf);
    if (moved || before_head != after_head) {
        WsEvent cursor_evt = {
            .kind = WS_EVT_CURSOR_MOVED,
            .buffer = after_buf,
            .view = after_view,
            .path = slice_empty(),
        };
        ws_bus_emit(workspace->bus, &cursor_evt);
    }
    return tree_sync(workspace, frame);
}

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
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);

    EditCtx context = editor_focus(workspace);
    const EditorDispatch dispatch = {
        .frame = frame,
        .key = 0U,
        .quit_was = false,
        .save_was = false,
    };
    const KeyLookupResult lookup = { .action = action, .command = command };
    const ExecStatus status = editor_dispatch_act(&context, lookup, &dispatch);
    if (workspace->modal.pending == PENDING_NONE) {
        ws_reset_command(workspace);
    }
    return status;
}

/**
 * advance completion timers and commit any open insert-mode undo group once
 * the insert idle timeout has elapsed.
 *
 * @param workspace active workspace, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return success on completion, or a completion or undo commit error.
 */
[[nodiscard]] ExecStatus editor_tick(Workspace* workspace, u64 now_ns) {
    assert(workspace != nullptr);

    TRY(comp_tick(workspace, now_ns));
    EditCtx context = editor_focus(workspace);
    if (workspace->modal.mode != MODE_INSERT || !context.slot->group_open) {
        return STATUS_OK;
    }
    if (now_ns < workspace->timing.last_edit_ns) {
        return STATUS_OK;
    }
    if (now_ns - workspace->timing.last_edit_ns < EDITOR_IDLE_COMMIT_NS) {
        return STATUS_OK;
    }
    return ed_group_commit(&context);
}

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
) {
    assert(workspace != nullptr);
    assert(out_changed != nullptr);

    if (status != STATUS_ERR_OOM) {
        return status;
    }
    ws_set_error(workspace, "out of memory");
    *out_changed = true;
    return STATUS_OK;
}

/**
 * compute milliseconds until the next completion tick or insert-mode idle
 * commit is due.
 *
 * @param workspace active workspace to inspect, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return milliseconds until the next timer fires, or negative one when idle.
 */
[[nodiscard]] i32 editor_idle_timeout_ms(const Workspace* workspace, u64 now_ns) {
    assert(workspace != nullptr);

    const i32 complete_ms = comp_timeout_ms(workspace, now_ns);
    if (workspace->modal.mode != MODE_INSERT || !ws_focused_buffer_const(workspace)->group_open) {
        return complete_ms;
    }
    const u64 deadline = workspace->timing.last_edit_ns + EDITOR_IDLE_COMMIT_NS;
    i32 commit_ms = 0;
    if (now_ns < deadline) {
        commit_ms = narrow_i32((deadline - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
    }
    if (complete_ms >= 0 && complete_ms < commit_ms) {
        return complete_ms;
    }
    return commit_ms;
}
