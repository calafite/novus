/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#include "editor/editor.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/autopair.h"
#include "editor/command.h"
#include "editor/complete.h"
#include "editor/edit_ops.h"
#include "editor/ex.h"
#include "editor/feedback.h"
#include "editor/filter.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/insert.h"
#include "editor/job.h"
#include "editor/keymap.h"
#include "editor/lsp_cmd.h"
#include "editor/mouse.h"
#include "editor/picker.h"
#include "editor/popup.h"
#include "editor/registers.h"
#include "editor/search.h"
#include "editor/structural.h"
#include "editor/tree.h"
#include "workspace_internal.h"
#include "lsp/feature.h"
#include "selection/motion.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/utf8.h"
#include "ui/theme.h"

#include <assert.h>

constexpr u32 MAX_SCALAR = 0x10FFFFU;
constexpr u64 NS_PER_MS = 1000000ULL;
constexpr u32 EDITOR_GUIDE_WIDTH_MAX = 32U;

typedef struct {
    Arena* frame;
    u32 key;
    bool quit_was;
    bool save_was;
} Dispatch;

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
} CommitOp;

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
        .view_id = workspace->focus,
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

    return ws_view_text_rect(context->view).h;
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

    const ViewRect rect = ws_view_text_rect(context->view);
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
    env.fg = theme_role_color(theme, THEME_ROLE_FG);
    env.bg = theme_role_color(theme, THEME_ROLE_BG);
    env.gutter_fg = theme_role_color(theme, THEME_ROLE_GUTTER_FG);
    env.gutter_bg = theme_role_color(theme, THEME_ROLE_GUTTER_BG);
    env.gutter_active_fg = theme_role_color(theme, THEME_ROLE_GUTTER_ACTIVE_FG);
    env.gutter_active_attrs = CELL_ATTR_BOLD;

    const UiOptions* ui = &context->ws->options.ui;
    if (ui->cursorline && view_id_eq(context->view_id, context->ws->focus)) {
        env.cursorline_bg = theme_role_color(theme, THEME_ROLE_CURSORLINE_BG);
    }
    if (ui->inlay_hints) {
        const LspHints* hints = &context->slot->lsp.hints;
        env.virt = lsp_hints_items(hints);
        env.virt_text = byte_buffer_data(hints->text);
        env.virt_count = lsp_hints_count(hints);
        env.virt_epoch = hints->epoch;
        env.virt_fg = theme_role_color(theme, THEME_ROLE_INLAY_HINT_FG);
        env.virt_bg = theme_role_color(theme, THEME_ROLE_INLAY_HINT_BG);
        env.virt_type_fg = theme_role_color(theme, THEME_ROLE_SYN_TYPE);
        env.virt_parameter_fg = theme_role_color(theme, THEME_ROLE_SYN_VARIABLE);
        env.virt_attrs = CELL_ATTR_ITALIC;
        env.virt_cursor_before = context->ws->mode == MODE_INSERT;
    }
    if (ui->indent_guides) {
        const u32 width =
            ws_buffer_indent_width(context->ws, context->slot, context->view->cfg.tabstop);
        env.guide_width = narrow_u8(min_u32(max_u32(width, 1U), EDITOR_GUIDE_WIDTH_MAX));
        env.guide_fg = theme_role_color(theme, THEME_ROLE_INDENT_GUIDE_FG);
        env.guide_ascii = !ui->icons;
    }
    return env;
}

/**
 * toggle soft line wrapping on the focused view and invalidate its cached
 * layout state.
 *
 * @param context active edit context, must not be null.
 */
static void toggle_wrap(EditCtx* context) {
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
[[nodiscard]] static ExecStatus set_pending(EditCtx* context, PendingEvent event, u32 key) {
    assert(context != nullptr);

    TRY(editor_pending_transition(&context->ws->pending, event));
    u8 bytes[4];
    const u8 length = utf8_encode(key, bytes);
    if (static_cast(u32, context->ws->pending_len) + length <= EDITOR_PENDING_CAP) {
        core_memcpy(context->ws->pending_keys + context->ws->pending_len, bytes, length);
        context->ws->pending_len = narrow_u8(static_cast(u32, context->ws->pending_len) + length);
    }
    return STATUS_OK;
}

/**
 * format save completion or failure feedback into workspace status state and
 * arm overwrite confirmation on external modification conflicts.
 *
 * @param context active edit context, must not be null.
 * @param status status returned by buffer save.
 * @param forced true when the caller already armed forced overwrite.
 */
static void report_save(EditCtx* context, ExecStatus status, bool forced) {
    assert(context != nullptr);

    switch (status) {
    case STATUS_OK:
        feedback_file(context->ws, context->view->buffer, "saved");
        break;
    case STATUS_ERR_CONFLICT:
        ws_set_error(context->ws, "file changed on disk: Ctrl-S again to overwrite");
        context->ws->save_armed = !forced;
        break;
    case STATUS_ERR_INVALID:
        ws_set_error(context->ws, "save failed: no usable file name");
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
 * commit any open insert group and write the focused buffer to disk.
 *
 * @param context active edit context, must not be null.
 * @param dispatch dispatch context carrying scratch arena and armed flags.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] static ExecStatus action_save(EditCtx* context, const Dispatch* dispatch) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    ExecStatus status = ws_save_buffer(
        context->ws, context->view->buffer, dispatch->frame, slice_empty(), dispatch->save_was
    );
    report_save(context, status, dispatch->save_was);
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
[[nodiscard]] static ExecStatus action_quit(
    EditCtx* context,
    const Dispatch* dispatch,
    const char* armed_message
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);
    assert(armed_message != nullptr);

    TRY(ins_commit(context));
    if (!ws_try_quit(context->ws, dispatch->quit_was)) {
        context->ws->quit_armed = true;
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
[[nodiscard]] static ExecStatus action_window_close(EditCtx* context, const Dispatch* dispatch) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(ins_commit(context));
    ExecStatus status = ws_close_view(context->ws, context->view_id);
    if (status == STATUS_ERR_BUSY) {
        return action_quit(context, dispatch, "unsaved changes: Ctrl-w q again to quit");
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
[[nodiscard]] static ExecStatus action_window_split(EditCtx* context, SplitKind kind) {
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
[[nodiscard]] static ExecStatus action_window_focus(EditCtx* context, FocusDir direction) {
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
[[nodiscard]] static ExecStatus action_window_next(EditCtx* context) {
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
[[nodiscard]] static ExecStatus action_window_only(EditCtx* context) {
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
[[nodiscard]] static ExecStatus action_buffer_cycle(EditCtx* context, bool forward) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    const BufferId next_buffer = ws_buffer_cycle(context->ws, context->view->buffer, forward);
    TRY(ws_set_view_buffer(context->ws, context->view_id, next_buffer));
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
[[nodiscard]] static ExecStatus action_motion(EditCtx* context, MotionKind kind) {
    assert(context != nullptr);

    if (context->ws->mode == MODE_INSERT) {
        return ins_move(context, kind);
    }
    return cmd_motion(context, kind, context->ws->count, slice_empty());
}

/**
 * scroll up or down by one viewport height multiplied by the current prefix
 * count.
 *
 * @param context active edit context, must not be null.
 * @param down true to page downward, false to page upward.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] static ExecStatus action_page(EditCtx* context, bool down) {
    assert(context != nullptr);

    const u64 rows = max_u64(editor_view_rows(context), 1U);
    const u64 steps = rows * max_u32(context->ws->count, 1U);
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
[[nodiscard]] static ExecStatus action_search_open(EditCtx* context, RegexDir direction) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return search_prompt_open(context->ws, direction, context->ws->count);
}

/**
 * commit any open insert group and open a structural selection prompt.
 *
 * @param context active edit context, must not be null.
 * @param kind structural prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] static ExecStatus action_structural_open(EditCtx* context, PromptKind kind) {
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
[[nodiscard]] static ExecStatus action_filter_open(EditCtx* context, PromptKind kind) {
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
[[nodiscard]] static ExecStatus action_ex_command(
    EditCtx* context,
    const Dispatch* dispatch,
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
[[nodiscard]] static ExecStatus action_picker_files(EditCtx* context, const Dispatch* dispatch) {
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
 * commit any open insert group and issue an LSP symbol navigation request.
 *
 * @param context active edit context, must not be null.
 * @param kind LSP navigation target kind.
 * @return success on completion, or a commit or LSP request error.
 */
[[nodiscard]] static ExecStatus action_lsp_navigate(EditCtx* context, LfeatNav kind) {
    assert(context != nullptr);

    TRY(ins_commit(context));
    return lfeat_navigate(&context->ws->lsp, kind);
}

/**
 * commit any open insert group and dispatch a parameterless workspace-level
 * prompt, picker, diagnostic, git hunk, LSP, or jump operation.
 *
 * @param context active edit context, must not be null.
 * @param operation workspace operation to invoke after committing insert state.
 * @return success on completion, or a commit or operation error.
 */
[[nodiscard]] static ExecStatus action_commit_op(EditCtx* context, CommitOp operation) {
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
        return lfeat_hover(&context->ws->lsp);
    case COMMIT_LSP_SIGNATURE:
        return lfeat_signature(&context->ws->lsp);
    case COMMIT_LSP_FORMAT:
        return lfeat_format(&context->ws->lsp);
    case COMMIT_LSP_RENAME:
        return lfeat_rename_prompt(&context->ws->lsp);
    case COMMIT_LSP_CODE_ACTION:
        return lfeat_code_actions(&context->ws->lsp);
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
static void action_cancel(EditCtx* context) {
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
[[nodiscard]] static ExecStatus action_escape(EditCtx* context) {
    assert(context != nullptr);

    switch (context->ws->mode) {
    case MODE_INSERT:
        return ins_escape(context);
    case MODE_SELECT:
        return editor_mode_transition(&context->ws->mode, MODE_EVENT_ESCAPE);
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
    };
    assert(kind >= PENDING_GOTO && kind <= PENDING_PREV);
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
            return action_motion(context, MOTION_TABLE[index].motion);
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
        CommitOp operation;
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
            return action_commit_op(context, COMMIT_TABLE[index].operation);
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
            return action_lsp_navigate(context, NAV_TABLE[index].nav);
        }
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * dispatch a single direct action requiring an EditCtx and Dispatch pointer.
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
    const Dispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_PAGE_UP) {
        return action_page(context, false);
    }
    if (action == ACT_PAGE_DOWN) {
        return action_page(context, true);
    }
    if (action == ACT_VISUAL_DOWN) {
        return cmd_visual_rows(context, true, context->ws->count);
    }
    if (action == ACT_VISUAL_UP) {
        return cmd_visual_rows(context, false, context->ws->count);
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
        return cmd_copy_lines(context, true, context->ws->count);
    }
    if (action == ACT_COPY_UP) {
        return cmd_copy_lines(context, false, context->ws->count);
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
        return cmd_history(context, false, context->ws->count);
    }
    if (action == ACT_REDO) {
        return cmd_history(context, true, context->ws->count);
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
    const Dispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_INDENT) {
        return cmd_indent(context, false, context->ws->count, dispatch->frame);
    }
    if (action == ACT_DEDENT) {
        return cmd_indent(context, true, context->ws->count, dispatch->frame);
    }
    if (action == ACT_TOGGLE_SELECT) {
        return editor_mode_transition(&context->ws->mode, MODE_EVENT_TOGGLE_SELECT);
    }
    if (action == ACT_ESCAPE) {
        return action_escape(context);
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
    const Dispatch* dispatch,
    bool* out_handled
) {
    *out_handled = true;
    if (action == ACT_WIN_VSPLIT) {
        return action_window_split(context, SPLIT_VERTICAL);
    }
    if (action == ACT_WIN_HSPLIT) {
        return action_window_split(context, SPLIT_HORIZONTAL);
    }
    if (action == ACT_WIN_LEFT) {
        return action_window_focus(context, FOCUS_LEFT);
    }
    if (action == ACT_WIN_DOWN) {
        return action_window_focus(context, FOCUS_DOWN);
    }
    if (action == ACT_WIN_UP) {
        return action_window_focus(context, FOCUS_UP);
    }
    if (action == ACT_WIN_RIGHT) {
        return action_window_focus(context, FOCUS_RIGHT);
    }
    if (action == ACT_WIN_NEXT) {
        return action_window_next(context);
    }
    if (action == ACT_WIN_CLOSE) {
        return action_window_close(context, dispatch);
    }
    if (action == ACT_WIN_ONLY) {
        return action_window_only(context);
    }
    if (action == ACT_BUFFER_NEXT) {
        return action_buffer_cycle(context, true);
    }
    if (action == ACT_BUFFER_PREV) {
        return action_buffer_cycle(context, false);
    }
    if (action == ACT_SAVE) {
        return action_save(context, dispatch);
    }
    if (action == ACT_QUIT) {
        return action_quit(context, dispatch, "unsaved changes: Ctrl-Q again to quit");
    }
    if (action == ACT_TOGGLE_WRAP) {
        toggle_wrap(context);
        return STATUS_OK;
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
    const Dispatch* dispatch
) {
    Action action = lookup.action;
    if (action == ACT_SEARCH_FORWARD) {
        return action_search_open(context, REGEX_DIR_FORWARD);
    }
    if (action == ACT_SEARCH_BACKWARD) {
        return action_search_open(context, REGEX_DIR_BACKWARD);
    }
    if (action == ACT_SEARCH_NEXT) {
        return search_repeat(context, false, max_u32(context->ws->count, 1U));
    }
    if (action == ACT_SEARCH_PREV) {
        return search_repeat(context, true, max_u32(context->ws->count, 1U));
    }
    if (action == ACT_SEARCH_SELECTION) {
        return search_selection(context, dispatch->frame);
    }
    if (action == ACT_SELECT_REGEX) {
        return action_structural_open(context, PROMPT_SELECT);
    }
    if (action == ACT_SPLIT_REGEX) {
        return action_structural_open(context, PROMPT_SPLIT);
    }
    if (action == ACT_KEEP_MATCHING) {
        return action_structural_open(context, PROMPT_KEEP);
    }
    if (action == ACT_REMOVE_MATCHING) {
        return action_structural_open(context, PROMPT_REMOVE);
    }
    if (action == ACT_CANCEL) {
        action_cancel(context);
        return STATUS_OK;
    }
    if (action == ACT_PIPE) {
        return action_filter_open(context, PROMPT_PIPE);
    }
    if (action == ACT_INSERT_OUTPUT) {
        return action_filter_open(context, PROMPT_INSERT_OUTPUT);
    }
    if (action == ACT_APPEND_OUTPUT) {
        return action_filter_open(context, PROMPT_APPEND_OUTPUT);
    }
    if (action == ACT_EX_COMMAND) {
        return action_ex_command(context, dispatch, lookup.command);
    }
    if (action == ACT_TREE_FOCUS) {
        return tree_space_e(context->ws, dispatch->frame);
    }
    if (action == ACT_PICKER_FILES) {
        return action_picker_files(context, dispatch);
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
        ACT_FIND_NEXT,        ACT_TILL_NEXT,      ACT_FIND_PREV,    ACT_TILL_PREV,
        ACT_TEXTOBJ_INSIDE,   ACT_TEXTOBJ_AROUND, ACT_SURROUND_ADD, ACT_SURROUND_DELETE,
        ACT_SURROUND_REPLACE, ACT_REPLACE,        ACT_PREFIX_GOTO,  ACT_PREFIX_MATCH,
        ACT_PREFIX_SPACE,     ACT_PREFIX_WINDOW,  ACT_PREFIX_NEXT,  ACT_PREFIX_PREV,
        ACT_SELECT_REGISTER,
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
[[nodiscard]] static ExecStatus run_action(
    EditCtx* context,
    KeyLookupResult lookup,
    const Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    if (lookup.action == ACT_NONE) {
        return STATUS_OK;
    }
    if (is_pending_action(lookup.action)) {
        return set_pending(context, pending_event_for(lookup.action), dispatch->key);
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
    const Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(dispatch != nullptr);

    TRY(run_action(context, lookup, dispatch));
    if (context->ws->mode != MODE_INSERT) {
        return STATUS_OK;
    }
    const Action action = lookup.action;
    if (action == ACT_DELETE_BACKWARD || action == ACT_DELETE_FORWARD) {
        TRY(comp_on_deleted(context->ws));
        return lfeat_text_deleted(&context->ws->lsp);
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
    const Dispatch* dispatch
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
    return lfeat_text_typed(&context->ws->lsp, chord->codepoint);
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
    Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    bool is_digit = false;
    if (is_text_key(chord) && chord->codepoint >= '0') {
        is_digit = chord->codepoint <= '9';
    }
    if (is_digit && chord->codepoint != '0') {
        const u32 next_count = context->ws->count * 10U + (chord->codepoint - '0');
        context->ws->count = min_u32(next_count, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }
    if (is_digit && context->ws->count > 0U) {
        const u32 next_count = context->ws->count * 10U;
        context->ws->count = min_u32(next_count, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }

    KeyLookupResult lookup = { 0 };
    if (context->ws->mode == MODE_SELECT) {
        lookup = keymap_lookup_binding(&context->ws->keymap, KEYMAP_SELECT, *chord);
    }
    if (lookup.action == ACT_NONE) {
        lookup = keymap_lookup_binding(&context->ws->keymap, KEYMAP_NORMAL, *chord);
    }
    dispatch->key = chord->codepoint;
    const ExecStatus status = run_action(context, lookup, dispatch);
    if (context->ws->pending == PENDING_NONE) {
        ws_reset_command_state(context->ws);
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
    Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const KeyLookupResult lookup = keymap_lookup_binding(&context->ws->keymap, map, *chord);
    TRY(editor_pending_transition(&context->ws->pending, PENDING_EVENT_CLEAR));
    dispatch->key = chord->codepoint;
    const ExecStatus status = run_action(context, lookup, dispatch);
    if (context->ws->pending == PENDING_NONE) {
        ws_reset_command_state(context->ws);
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
    TRY(editor_pending_transition(&context->ws->pending, PENDING_EVENT_CLEAR));
    if (!is_text_key(chord) || !reg_from_char(chord->codepoint, &id)) {
        ws_set_message(context->ws, "invalid register");
        ws_reset_command_state(context->ws);
        return STATUS_OK;
    }
    context->ws->reg = id;
    context->ws->reg_char = narrow_u8(chord->codepoint);
    context->ws->pending_len = 0U;
    return STATUS_OK;
}

/**
 * extract an accepted scalar argument for single-character pending commands,
 * accepting printable scalars, enter as newline, and plain tab.
 *
 * @param context active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param out_scalar output scalar value on success, must not be null.
 * @return true if the chord yielded a valid target scalar.
 */
[[nodiscard]] static bool take_char(EditCtx* context, const KeyChord* chord, u32* out_scalar) {
    assert(context != nullptr);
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
    const Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const PendingKind kind = context->ws->pending;
    u32 scalar = 0U;
    if (!take_char(context, chord, &scalar)) {
        ws_reset_command_state(context->ws);
        return STATUS_OK;
    }
    if (kind == PENDING_SURROUND_REPLACE_FROM) {
        context->ws->surround_from = scalar;
        return set_pending(context, PENDING_EVENT_SURROUND_TO, scalar);
    }
    TRY(editor_pending_transition(&context->ws->pending, PENDING_EVENT_CLEAR));

    u8 bytes[4];
    const ByteSlice target = slice_from_parts(bytes, utf8_encode(scalar, bytes));
    const u32 count = context->ws->count;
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
        status = cmd_surround_replace(context, context->ws->surround_from, scalar);
        break;
    case PENDING_NONE:
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
    case PENDING_REGISTER:
    case PENDING_SURROUND_REPLACE_FROM:
        break;
    }
    ws_reset_command_state(context->ws);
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
    Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    if (chord->code == KEY_ESC) {
        ws_reset_command_state(context->ws);
        return STATUS_OK;
    }
    switch (context->ws->pending) {
    case PENDING_NONE:
        return STATUS_OK;
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
        return prefix_key(context, keymap_for_pending(context->ws->pending), chord, dispatch);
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
    Dispatch* dispatch
) {
    assert(context != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    if (context->ws->mode == MODE_INSERT) {
        return insert_key(context, chord, dispatch);
    }
    if (context->ws->pending != PENDING_NONE) {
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
    Dispatch dispatch = {
        .frame = frame,
        .key = 0U,
        .quit_was = workspace->quit_armed,
        .save_was = workspace->save_armed,
    };
    workspace->quit_armed = false;
    workspace->save_armed = false;
    workspace->message_len = 0U;

    switch (workspace->mode) {
    case MODE_COMMAND:
        return ex_prompt_handle_key(workspace, frame, event);
    case MODE_PICKER:
        return picker_handle_key(workspace, frame, event);
    case MODE_NORMAL:
    case MODE_SELECT:
    case MODE_INSERT:
        break;
    }

    if (workspace->tree.focused) {
        return tree_handle_key(workspace, frame, event);
    }
    const KeyChord chord = keymap_chord_from_event(event);
    ExecStatus popup_status = STATUS_OK;
    if (popup_key(context, &chord, &popup_status)) {
        return popup_status;
    }
    const ExecStatus status = dispatch_key(context, &chord, &dispatch);
    if (status == STATUS_OK && workspace->pending != PENDING_NONE) {
        workspace->quit_armed = dispatch.quit_was;
        workspace->save_armed = dispatch.save_was;
    }
    return status;
}

/**
 * route a bracketed paste data chunk to the active prompt, picker, or insert
 * cursors, ignoring paste chunks in normal and select modes.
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
    switch (workspace->mode) {
    case MODE_COMMAND:
        return ex_prompt_handle_key(workspace, frame, event);
    case MODE_PICKER:
        return picker_handle_key(workspace, frame, event);
    case MODE_NORMAL:
    case MODE_SELECT:
        ws_set_message(workspace, "paste ignored outside insert mode");
        return STATUS_OK;
    case MODE_INSERT:
        workspace->last_edit_ns = now_ns;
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
[[nodiscard]] static ExecStatus handle_event(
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
        workspace->last_edit_ns = now_ns;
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

    TRY(handle_event(workspace, event, now_ns, frame));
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
    const Dispatch dispatch = {
        .frame = frame,
        .key = 0U,
        .quit_was = false,
        .save_was = false,
    };
    const KeyLookupResult lookup = { .action = action, .command = command };
    const ExecStatus status = run_action(&context, lookup, &dispatch);
    if (workspace->pending == PENDING_NONE) {
        ws_reset_command_state(workspace);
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
    if (workspace->mode != MODE_INSERT || !context.slot->group_open) {
        return STATUS_OK;
    }
    if (now_ns < workspace->last_edit_ns) {
        return STATUS_OK;
    }
    if (now_ns - workspace->last_edit_ns < EDITOR_IDLE_COMMIT_NS) {
        return STATUS_OK;
    }
    return ed_group_commit(&context);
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
    if (workspace->mode != MODE_INSERT || !ws_focused_buffer_const(workspace)->group_open) {
        return complete_ms;
    }
    const u64 deadline = workspace->last_edit_ns + EDITOR_IDLE_COMMIT_NS;
    i32 commit_ms = 0;
    if (now_ns < deadline) {
        commit_ms = narrow_i32((deadline - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
    }
    if (complete_ms >= 0 && complete_ms < commit_ms) {
        return complete_ms;
    }
    return commit_ms;
}
