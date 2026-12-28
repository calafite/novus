/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-27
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
#include "ui/theme.h"
#include "editor/tree.h"
#include "editor/workspace.h"
#include "lsp/feature.h"
#include "selection/motion.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t MAX_SCALAR = 0x10FFFFU;
constexpr uint64_t NS_PER_MS = 1000000ULL;
constexpr uint32_t EDITOR_GUIDE_WIDTH_MAX = 32;

typedef struct {
    Arena* frame;
    uint32_t key;
    bool quit_was;
    bool save_was;
} Dispatch;

typedef enum : uint8_t {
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
 * resolves the currently focused view and its backing buffer into an edit
 * context.
 *
 * @param ws active workspace, must not be null.
 * @return resolved edit context for the focused view.
 */
[[nodiscard]] EditCtx editor_focus(Workspace* ws) {
    assert(ws != nullptr);

    View* view = ws_focused_view(ws);
    BufferSlot* slot = ws_buffer(ws, view->buffer);
    return (EditCtx){
        .ws = ws,
        .view_id = ws->focus,
        .view = view,
        .slot = slot,
        .buf = slot->buf,
    };
}

/**
 * builds a motion context from the focused view and buffer configuration.
 *
 * @param ed active edit context, must not be null.
 * @return motion context bound to the context buffer and view settings.
 */
[[nodiscard]] MotionCtx editor_motion_ctx(const EditCtx* ed) {
    assert(ed != nullptr);

    return (MotionCtx){
        .buf = ed->buf,
        .tabstop = ed->view->cfg.tabstop,
        .width_mode = ed->view->cfg.width_mode,
    };
}

/**
 * returns the height in terminal rows of the focused view text area.
 *
 * @param ed active edit context, must not be null.
 * @return text viewport row count.
 */
[[nodiscard]] uint16_t editor_view_rows(const EditCtx* ed) {
    assert(ed != nullptr);

    return ws_view_text_rect(ed->view).h;
}

/**
 * returns the focused view text viewport rectangle, clamped to at least one
 * column and one row.
 *
 * @param ed active edit context, must not be null.
 * @return non-empty viewport rectangle.
 */
[[nodiscard]] ViewRect editor_view_rect(const EditCtx* ed) {
    assert(ed != nullptr);

    const ViewRect rect = ws_view_text_rect(ed->view);
    return (ViewRect){
        .x = rect.x,
        .y = rect.y,
        .w = rect.w > 0 ? rect.w : 1U,
        .h = rect.h > 0 ? rect.h : 1U,
    };
}

/**
 * builds the rendering and visual motion layout environment for the edit
 * context, including theme colors, cursorline, inlay hints, and indent guides.
 *
 * @param ed active edit context, must not be null.
 * @return populated layout environment for the context view and buffer.
 */
[[nodiscard]] LayoutEnv editor_layout_env(EditCtx* ed) {
    assert(ed != nullptr);

    LayoutEnv env = layout_env_make(ed->view->cache, ed->buf, &ed->view->cfg, editor_view_rect(ed));
    const Theme* theme = ed->ws->theme;
    env.fg = theme_role_color(theme, THEME_ROLE_FG);
    env.bg = theme_role_color(theme, THEME_ROLE_BG);
    env.gutter_fg = theme_role_color(theme, THEME_ROLE_GUTTER_FG);
    env.gutter_bg = theme_role_color(theme, THEME_ROLE_GUTTER_BG);
    env.gutter_active_fg = theme_role_color(theme, THEME_ROLE_GUTTER_ACTIVE_FG);
    env.gutter_active_attrs = CELL_ATTR_BOLD;

    const UiOptions* ui = &ed->ws->options.ui;
    if (ui->cursorline && view_id_eq(ed->view_id, ed->ws->focus)) {
        env.cursorline_bg = theme_role_color(theme, THEME_ROLE_CURSORLINE_BG);
    }
    if (ui->inlay_hints) {
        const LspHints* hints = &ed->slot->lsp.hints;
        env.virt = lsp_hints_items(hints);
        env.virt_text = hints->text.data;
        env.virt_count = lsp_hints_count(hints);
        env.virt_epoch = hints->epoch;
        env.virt_fg = theme_role_color(theme, THEME_ROLE_INLAY_HINT_FG);
        env.virt_bg = theme_role_color(theme, THEME_ROLE_INLAY_HINT_BG);
        env.virt_type_fg = theme_role_color(theme, THEME_ROLE_SYN_TYPE);
        env.virt_parameter_fg = theme_role_color(theme, THEME_ROLE_SYN_VARIABLE);
        env.virt_attrs = CELL_ATTR_ITALIC;
        env.virt_cursor_before = ed->ws->mode == MODE_INSERT;
    }
    if (ui->indent_guides) {
        const uint32_t width = ws_buffer_indent_width(ed->ws, ed->slot, ed->view->cfg.tabstop);
        env.guide_width = u8_from_u32(min_u32(max_u32(width, 1U), EDITOR_GUIDE_WIDTH_MAX));
        env.guide_fg = theme_role_color(theme, THEME_ROLE_INDENT_GUIDE_FG);
        env.guide_ascii = !ui->icons;
    }
    return env;
}

/**
 * toggles soft line wrapping on the focused view and invalidates its cached
 * layout state.
 *
 * @param ed active edit context, must not be null.
 */
static void toggle_wrap(EditCtx* ed) {
    assert(ed != nullptr);

    ed->view->cfg.wrap = !ed->view->cfg.wrap;
    ed->view->anchor.top_visual_row = 0;
    ed->view->anchor.horiz_col = 0;
    layout_cache_invalidate_all(ed->view->cache);
}

/**
 * enters a pending multi-key state and appends the UTF-8 key representation
 * to the workspace pending key display buffer while space remains.
 *
 * @param ed active edit context, must not be null.
 * @param kind pending key state to enter.
 * @param key unicode scalar pressed to start the pending sequence.
 */
static void set_pending(EditCtx* ed, PendingKind kind, uint32_t key) {
    assert(ed != nullptr);

    uint8_t bytes[4];
    const uint8_t length = utf8_encode(key, bytes);
    if ((uint32_t)ed->ws->pending_len + length <= EDITOR_PENDING_CAP) {
        core_memcpy(ed->ws->pending_keys + ed->ws->pending_len, bytes, length);
        ed->ws->pending_len = u8_from_u32((uint32_t)ed->ws->pending_len + length);
    }
    ed->ws->pending = kind;
}

/**
 * formats save completion or failure feedback into workspace status state and
 * arms overwrite confirmation on external modification conflicts.
 *
 * @param ed active edit context, must not be null.
 * @param status status returned by buffer save.
 * @param forced true when the caller already armed forced overwrite.
 */
static void report_save(EditCtx* ed, ExecStatus status, bool forced) {
    assert(ed != nullptr);

    switch (status) {
    case STATUS_OK:
        feedback_file(ed->ws, ed->view->buffer, "saved");
        break;
    case STATUS_ERR_CONFLICT:
        ws_set_error(ed->ws, "file changed on disk: Ctrl-S again to overwrite");
        ed->ws->save_armed = !forced;
        break;
    case STATUS_ERR_INVALID:
        ws_set_error(ed->ws, "save failed: no usable file name");
        break;
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(ed->ws, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        ws_set_error(ed->ws, "save failed: out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        ws_set_error(ed->ws, "save failed: I/O error");
        break;
    }
}

/**
 * commits any open insert group and writes the focused buffer to disk.
 *
 * @param ed active edit context, must not be null.
 * @param dispatch dispatch context carrying scratch arena and armed flags, must not be null.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] static ExecStatus action_save(EditCtx* ed, const Dispatch* dispatch) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);

    ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    status = ws_save_buffer(
        ed->ws, ed->view->buffer, dispatch->frame, slice_empty(), dispatch->save_was
    );
    report_save(ed, status, dispatch->save_was);
    return STATUS_OK;
}

/**
 * commits any open insert group and attempts to quit the workspace, arming
 * quit confirmation with the supplied message if modified buffers block exit.
 *
 * @param ed active edit context, must not be null.
 * @param dispatch dispatch context carrying armed quit state, must not be null.
 * @param armed_message prompt displayed when unsaved buffers require confirmation.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] static ExecStatus action_quit(
    EditCtx* ed,
    const Dispatch* dispatch,
    const char* armed_message
) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);
    assert(armed_message != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    if (!ws_try_quit(ed->ws, dispatch->quit_was)) {
        ed->ws->quit_armed = true;
        ws_set_message(ed->ws, armed_message);
    }
    return STATUS_OK;
}

/**
 * commits any open insert group and closes the focused view, falling back to
 * workspace quit handling when closing the final view.
 *
 * @param ed active edit context, must not be null.
 * @param dispatch dispatch context carrying armed quit state, must not be null.
 * @return success on completion, or a commit or view close error.
 */
[[nodiscard]] static ExecStatus action_window_close(EditCtx* ed, const Dispatch* dispatch) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);

    ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    Workspace* ws = ed->ws;
    status = ws_close_view(ws, ed->view_id);
    if (status == STATUS_ERR_BUSY) {
        return action_quit(ed, dispatch, "unsaved changes: Ctrl-w q again to quit");
    }
    return status;
}

/**
 * commits any open insert group and splits the focused view horizontally or
 * vertically.
 *
 * @param ed active edit context, must not be null.
 * @param kind split direction.
 * @return success on completion, or a commit or split error.
 */
[[nodiscard]] static ExecStatus action_window_split(EditCtx* ed, SplitKind kind) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ws_split(ed->ws, ed->view_id, kind, BUFFER_NULL, nullptr);
}

/**
 * commits any open insert group and moves focus toward the requested split
 * neighbor.
 *
 * @param ed active edit context, must not be null.
 * @param dir directional focus target.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] static ExecStatus action_window_focus(EditCtx* ed, FocusDir dir) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status == STATUS_OK) {
        (void)ws_focus_direction(ed->ws, dir);
    }
    return status;
}

/**
 * commits any open insert group and cycles focus to the next split view.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or an insert commit error.
 */
[[nodiscard]] static ExecStatus action_window_next(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status == STATUS_OK) {
        ws_focus_cycle(ed->ws, true);
    }
    return status;
}

/**
 * commits any open insert group and closes all split views except the focused
 * view.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a commit or layout error.
 */
[[nodiscard]] static ExecStatus action_window_only(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ws_only(ed->ws, ed->view_id);
}

/**
 * commits any open insert group and switches the focused view to the next or
 * previous buffer in the workspace ring.
 *
 * @param ed active edit context, must not be null.
 * @param forward true for next buffer, false for previous buffer.
 * @return success on completion, or a commit or view buffer switch error.
 */
[[nodiscard]] static ExecStatus action_buffer_cycle(EditCtx* ed, bool forward) {
    assert(ed != nullptr);

    ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    const BufferId next_buffer = ws_buffer_cycle(ed->ws, ed->view->buffer, forward);
    status = ws_set_view_buffer(ed->ws, ed->view_id, next_buffer);
    if (status == STATUS_OK) {
        feedback_buffer_switched(ed->ws);
    }
    return status;
}

/**
 * runs a motion either as an insert-mode cursor step or as a normal/select
 * motion command with the current prefix count.
 *
 * @param ed active edit context, must not be null.
 * @param kind motion kind to execute.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] static ExecStatus action_motion(EditCtx* ed, MotionKind kind) {
    assert(ed != nullptr);

    if (ed->ws->mode == MODE_INSERT) {
        return ins_move(ed, kind);
    }
    return cmd_motion(ed, kind, ed->ws->count, slice_empty());
}

/**
 * scrolls up or down by one viewport height multiplied by the current prefix
 * count.
 *
 * @param ed active edit context, must not be null.
 * @param down true to page downward, false to page upward.
 * @return success on completion, or a motion error.
 */
[[nodiscard]] static ExecStatus action_page(EditCtx* ed, bool down) {
    assert(ed != nullptr);

    const uint64_t rows = max_u64(editor_view_rows(ed), 1U);
    const uint64_t steps = rows * max_u32(ed->ws->count, 1U);
    const uint32_t count = u32_from_u64(min_u64(steps, EDITOR_COUNT_MAX));
    return cmd_motion(ed, down ? MOTION_DOWN : MOTION_UP, count, slice_empty());
}

/**
 * commits any open insert group and opens the interactive regex search prompt.
 *
 * @param ed active edit context, must not be null.
 * @param dir initial search direction.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] static ExecStatus action_search_open(EditCtx* ed, RegexDir dir) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return search_prompt_open(ed->ws, dir, ed->ws->count);
}

/**
 * commits any open insert group and opens a structural selection prompt.
 *
 * @param ed active edit context, must not be null.
 * @param kind structural prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] static ExecStatus action_structural_open(EditCtx* ed, PromptKind kind) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return structural_prompt_open(ed->ws, kind);
}

/**
 * commits any open insert group and opens an external shell filter prompt.
 *
 * @param ed active edit context, must not be null.
 * @param kind filter prompt kind.
 * @return success on completion, or a commit or prompt open error.
 */
[[nodiscard]] static ExecStatus action_filter_open(EditCtx* ed, PromptKind kind) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return filter_prompt_open(ed->ws, kind);
}

/**
 * commits any open insert group and executes a bound ex command string,
 * suppressing non-OOM command errors because ex reports them on the status line.
 *
 * @param ed active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena, must not be null.
 * @param command ex command text to evaluate.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus action_ex_command(
    EditCtx* ed,
    const Dispatch* dispatch,
    ByteSlice command
) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);

    ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    status = ex_exec_line(ed->ws, dispatch->frame, command);
    return status == STATUS_ERR_OOM ? status : STATUS_OK;
}

/**
 * commits any open insert group and opens the workspace file picker,
 * translating directory errors into a status line message.
 *
 * @param ed active edit context, must not be null.
 * @param dispatch dispatch context carrying the frame arena, must not be null.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus action_picker_files(EditCtx* ed, const Dispatch* dispatch) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);

    ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    status = picker_open_files(ed->ws, dispatch->frame, slice_empty());
    if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        ws_set_message(ed->ws, "cannot open directory");
        return STATUS_OK;
    }
    return status;
}

/**
 * commits any open insert group and issues an LSP symbol navigation request.
 *
 * @param ed active edit context, must not be null.
 * @param kind LSP navigation target kind.
 * @return success on completion, or a commit or LSP request error.
 */
[[nodiscard]] static ExecStatus action_lsp_navigate(EditCtx* ed, LfeatNav kind) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return lfeat_navigate(&ed->ws->lsp, kind);
}

/**
 * commits any open insert group and dispatches a parameterless workspace-level
 * prompt, picker, diagnostic, git hunk, LSP, or jump operation.
 *
 * @param ed active edit context, must not be null.
 * @param op workspace operation to invoke after committing insert state.
 * @return success on completion, or a commit or operation error.
 */
[[nodiscard]] static ExecStatus action_commit_op(EditCtx* ed, CommitOp op) {
    assert(ed != nullptr);

    const ExecStatus status = ins_commit(ed);
    if (status != STATUS_OK) {
        return status;
    }
    switch (op) {
    case COMMIT_CMD_PROMPT:
        return ex_prompt_open(ed->ws, PROMPT_COMMAND);
    case COMMIT_PICKER_BUFFERS:
        return picker_open_buffers(ed->ws);
    case COMMIT_PICKER_DIAGNOSTICS:
        return picker_open_diagnostics(ed->ws);
    case COMMIT_DIAG_NEXT:
        return lcmd_diag_goto(ed->ws, true);
    case COMMIT_DIAG_PREV:
        return lcmd_diag_goto(ed->ws, false);
    case COMMIT_GIT_NEXT:
        return gsigns_goto(ed->ws, true);
    case COMMIT_GIT_PREV:
        return gsigns_goto(ed->ws, false);
    case COMMIT_LSP_HOVER:
        return lfeat_hover(&ed->ws->lsp);
    case COMMIT_LSP_SIGNATURE:
        return lfeat_signature(&ed->ws->lsp);
    case COMMIT_LSP_FORMAT:
        return lfeat_format(&ed->ws->lsp);
    case COMMIT_LSP_RENAME:
        return lfeat_rename_prompt(&ed->ws->lsp);
    case COMMIT_LSP_CODE_ACTION:
        return lfeat_code_actions(&ed->ws->lsp);
    case COMMIT_JUMP_BACK:
        return lcmd_jump_step(ed->ws, false);
    case COMMIT_JUMP_FORWARD:
        return lcmd_jump_step(ed->ws, true);
    }
    return STATUS_OK;
}

/**
 * cancels active background jobs, shell filters, and grammar installations,
 * posting a cancellation notice if anything was running.
 *
 * @param ed active edit context, must not be null.
 */
static void action_cancel(EditCtx* ed) {
    assert(ed != nullptr);

    const bool had_work =
        editor_has_jobs(ed->ws) || editor_has_filter(ed->ws) || ginst_has_active(ed->ws);
    if (editor_has_jobs(ed->ws)) {
        job_cancel(ed->ws);
    }
    if (editor_has_filter(ed->ws)) {
        filter_cancel(ed->ws);
    }
    if (ginst_has_active(ed->ws)) {
        ginst_cancel(ed->ws);
    }
    if (had_work) {
        ws_set_message(ed->ws, "cancelled");
    }
}

/**
 * handles escape in the active editor mode, returning from insert, select,
 * command prompt, or picker mode back toward normal mode.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or an insert escape or prompt cancel error.
 */
[[nodiscard]] static ExecStatus action_escape(EditCtx* ed) {
    assert(ed != nullptr);

    switch (ed->ws->mode) {
    case MODE_INSERT:
        return ins_escape(ed);
    case MODE_SELECT:
        ed->ws->mode = MODE_NORMAL;
        return STATUS_OK;
    case MODE_COMMAND:
        return ex_prompt_cancel(ed->ws);
    case MODE_PICKER:
        picker_close(ed->ws);
        return STATUS_OK;
    case MODE_NORMAL:
        return STATUS_OK;
    }
    return STATUS_OK;
}

/**
 * maps a prefix or single-character action to the pending input state it
 * initiates.
 *
 * @param action prefix or character-taking action.
 * @return corresponding pending kind.
 */
[[nodiscard]] static PendingKind pending_for_action(Action action) {
    typedef struct {
        Action action;
        PendingKind kind;
    } PendingEntry;
    constexpr PendingEntry TABLE[] = {
        { ACT_FIND_NEXT, PENDING_FIND_NEXT },
        { ACT_TILL_NEXT, PENDING_TILL_NEXT },
        { ACT_FIND_PREV, PENDING_FIND_PREV },
        { ACT_TILL_PREV, PENDING_TILL_PREV },
        { ACT_TEXTOBJ_INSIDE, PENDING_TEXTOBJ_INSIDE },
        { ACT_TEXTOBJ_AROUND, PENDING_TEXTOBJ_AROUND },
        { ACT_SURROUND_ADD, PENDING_SURROUND_ADD },
        { ACT_SURROUND_DELETE, PENDING_SURROUND_DELETE },
        { ACT_SURROUND_REPLACE, PENDING_SURROUND_REPLACE_FROM },
        { ACT_REPLACE, PENDING_REPLACE },
        { ACT_PREFIX_GOTO, PENDING_GOTO },
        { ACT_PREFIX_MATCH, PENDING_MATCH },
        { ACT_PREFIX_SPACE, PENDING_SPACE },
        { ACT_PREFIX_WINDOW, PENDING_WINDOW },
        { ACT_PREFIX_NEXT, PENDING_NEXT },
        { ACT_PREFIX_PREV, PENDING_PREV },
        { ACT_SELECT_REGISTER, PENDING_REGISTER },
    };
    constexpr uint64_t ENTRY_COUNT = sizeof(TABLE) / sizeof(TABLE[0]);
    for (uint64_t index = 0; index < ENTRY_COUNT; index += 1U) {
        if (TABLE[index].action == action) {
            return TABLE[index].kind;
        }
    }
    assert(false);
    return PENDING_NONE;
}

/**
 * maps a pending character-search state to its corresponding motion kind.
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
 * maps a pending prefix-key state to its corresponding sub-keymap identifier.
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
 * executes one resolved keybinding action against the active edit context.
 *
 * @param ed active edit context, must not be null.
 * @param lookup resolved action and optional command slice.
 * @param dispatch dispatch context carrying arena and armed flags, must not be null.
 * @return success on completion, or the action's execution error.
 */
[[nodiscard]] static ExecStatus run_action(
    EditCtx* ed,
    KeyLookupResult lookup,
    const Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);

    switch (lookup.action) {
    case ACT_NONE:
        return STATUS_OK;
    case ACT_MOVE_LEFT:
        return action_motion(ed, MOTION_LEFT);
    case ACT_MOVE_RIGHT:
        return action_motion(ed, MOTION_RIGHT);
    case ACT_MOVE_UP:
        return action_motion(ed, MOTION_UP);
    case ACT_MOVE_DOWN:
        return action_motion(ed, MOTION_DOWN);
    case ACT_PAGE_UP:
        return action_page(ed, false);
    case ACT_PAGE_DOWN:
        return action_page(ed, true);
    case ACT_WORD_NEXT_START:
        return action_motion(ed, MOTION_WORD_NEXT_START);
    case ACT_WORD_NEXT_END:
        return action_motion(ed, MOTION_WORD_NEXT_END);
    case ACT_WORD_PREV_START:
        return action_motion(ed, MOTION_WORD_PREV_START);
    case ACT_LONG_WORD_NEXT_START:
        return action_motion(ed, MOTION_LONG_WORD_NEXT_START);
    case ACT_LONG_WORD_NEXT_END:
        return action_motion(ed, MOTION_LONG_WORD_NEXT_END);
    case ACT_LONG_WORD_PREV_START:
        return action_motion(ed, MOTION_LONG_WORD_PREV_START);
    case ACT_FIND_NEXT:
    case ACT_TILL_NEXT:
    case ACT_FIND_PREV:
    case ACT_TILL_PREV:
    case ACT_TEXTOBJ_INSIDE:
    case ACT_TEXTOBJ_AROUND:
    case ACT_SURROUND_ADD:
    case ACT_SURROUND_DELETE:
    case ACT_SURROUND_REPLACE:
    case ACT_REPLACE:
    case ACT_PREFIX_GOTO:
    case ACT_PREFIX_MATCH:
    case ACT_PREFIX_SPACE:
    case ACT_PREFIX_WINDOW:
    case ACT_PREFIX_NEXT:
    case ACT_PREFIX_PREV:
    case ACT_SELECT_REGISTER:
        set_pending(ed, pending_for_action(lookup.action), dispatch->key);
        return STATUS_OK;
    case ACT_SELECT_LINE:
        return action_motion(ed, MOTION_SELECT_LINE);
    case ACT_GOTO_LINE:
        return action_motion(ed, MOTION_GOTO_LINE);
    case ACT_GOTO_LAST_LINE:
        return action_motion(ed, MOTION_GOTO_LAST_LINE);
    case ACT_GOTO_LINE_START:
        return action_motion(ed, MOTION_GOTO_LINE_START);
    case ACT_GOTO_LINE_END:
        return action_motion(ed, MOTION_GOTO_LINE_END);
    case ACT_GOTO_FIRST_NONBLANK:
        return action_motion(ed, MOTION_GOTO_FIRST_NONBLANK);
    case ACT_VISUAL_DOWN:
        return cmd_visual_rows(ed, true, ed->ws->count);
    case ACT_VISUAL_UP:
        return cmd_visual_rows(ed, false, ed->ws->count);
    case ACT_SELECT_ALL:
        return cmd_select_all(ed);
    case ACT_COLLAPSE:
        return cmd_collapse(ed);
    case ACT_KEEP_PRIMARY:
        return cmd_keep_primary(ed);
    case ACT_FLIP:
        return cmd_flip(ed);
    case ACT_COPY_DOWN:
        return cmd_copy_lines(ed, true, ed->ws->count);
    case ACT_COPY_UP:
        return cmd_copy_lines(ed, false, ed->ws->count);
    case ACT_MATCH_BRACKET:
        return cmd_match_bracket(ed);
    case ACT_DELETE:
        return cmd_delete(ed);
    case ACT_CHANGE:
        return cmd_change(ed);
    case ACT_YANK:
        return cmd_yank(ed);
    case ACT_PASTE_AFTER:
        return cmd_paste(ed, true, dispatch->frame);
    case ACT_PASTE_BEFORE:
        return cmd_paste(ed, false, dispatch->frame);
    case ACT_UNDO:
        return cmd_history(ed, false, ed->ws->count);
    case ACT_REDO:
        return cmd_history(ed, true, ed->ws->count);
    case ACT_INDENT:
        return cmd_indent(ed, false, ed->ws->count, dispatch->frame);
    case ACT_DEDENT:
        return cmd_indent(ed, true, ed->ws->count, dispatch->frame);
    case ACT_INSERT:
        return ins_enter(ed, INSERT_AT_START, dispatch->frame);
    case ACT_APPEND:
        return ins_enter(ed, INSERT_AT_END, dispatch->frame);
    case ACT_INSERT_LINE_START:
        return ins_enter(ed, INSERT_LINE_START, dispatch->frame);
    case ACT_APPEND_LINE_END:
        return ins_enter(ed, INSERT_LINE_END, dispatch->frame);
    case ACT_OPEN_BELOW:
        return ins_enter(ed, INSERT_OPEN_BELOW, dispatch->frame);
    case ACT_OPEN_ABOVE:
        return ins_enter(ed, INSERT_OPEN_ABOVE, dispatch->frame);
    case ACT_TOGGLE_SELECT:
        ed->ws->mode = ed->ws->mode == MODE_SELECT ? MODE_NORMAL : MODE_SELECT;
        return STATUS_OK;
    case ACT_ESCAPE:
        return action_escape(ed);
    case ACT_WIN_VSPLIT:
        return action_window_split(ed, SPLIT_VERTICAL);
    case ACT_WIN_HSPLIT:
        return action_window_split(ed, SPLIT_HORIZONTAL);
    case ACT_WIN_LEFT:
        return action_window_focus(ed, FOCUS_LEFT);
    case ACT_WIN_DOWN:
        return action_window_focus(ed, FOCUS_DOWN);
    case ACT_WIN_UP:
        return action_window_focus(ed, FOCUS_UP);
    case ACT_WIN_RIGHT:
        return action_window_focus(ed, FOCUS_RIGHT);
    case ACT_WIN_NEXT:
        return action_window_next(ed);
    case ACT_WIN_CLOSE:
        return action_window_close(ed, dispatch);
    case ACT_WIN_ONLY:
        return action_window_only(ed);
    case ACT_BUFFER_NEXT:
        return action_buffer_cycle(ed, true);
    case ACT_BUFFER_PREV:
        return action_buffer_cycle(ed, false);
    case ACT_INSERT_NEWLINE:
        return autopair_newline(ed);
    case ACT_INSERT_TAB:
        return ins_tab(ed, dispatch->frame);
    case ACT_DELETE_BACKWARD:
        return ins_delete(ed, true);
    case ACT_DELETE_FORWARD:
        return ins_delete(ed, false);
    case ACT_SAVE:
        return action_save(ed, dispatch);
    case ACT_QUIT:
        return action_quit(ed, dispatch, "unsaved changes: Ctrl-Q again to quit");
    case ACT_TOGGLE_WRAP:
        toggle_wrap(ed);
        return STATUS_OK;
    case ACT_ENTER_COMMAND:
        return action_commit_op(ed, COMMIT_CMD_PROMPT);
    case ACT_SEARCH_FORWARD:
        return action_search_open(ed, REGEX_DIR_FORWARD);
    case ACT_SEARCH_BACKWARD:
        return action_search_open(ed, REGEX_DIR_BACKWARD);
    case ACT_SEARCH_NEXT:
        return search_repeat(ed, false, max_u32(ed->ws->count, 1U));
    case ACT_SEARCH_PREV:
        return search_repeat(ed, true, max_u32(ed->ws->count, 1U));
    case ACT_SEARCH_SELECTION:
        return search_selection(ed, dispatch->frame);
    case ACT_SELECT_REGEX:
        return action_structural_open(ed, PROMPT_SELECT);
    case ACT_SPLIT_REGEX:
        return action_structural_open(ed, PROMPT_SPLIT);
    case ACT_KEEP_MATCHING:
        return action_structural_open(ed, PROMPT_KEEP);
    case ACT_REMOVE_MATCHING:
        return action_structural_open(ed, PROMPT_REMOVE);
    case ACT_CANCEL:
        action_cancel(ed);
        return STATUS_OK;
    case ACT_PIPE:
        return action_filter_open(ed, PROMPT_PIPE);
    case ACT_INSERT_OUTPUT:
        return action_filter_open(ed, PROMPT_INSERT_OUTPUT);
    case ACT_APPEND_OUTPUT:
        return action_filter_open(ed, PROMPT_APPEND_OUTPUT);
    case ACT_EX_COMMAND:
        return action_ex_command(ed, dispatch, lookup.command);
    case ACT_TREE_FOCUS:
        return tree_space_e(ed->ws, dispatch->frame);
    case ACT_PICKER_FILES:
        return action_picker_files(ed, dispatch);
    case ACT_PICKER_BUFFERS:
        return action_commit_op(ed, COMMIT_PICKER_BUFFERS);
    case ACT_PICKER_DIAGNOSTICS:
        return action_commit_op(ed, COMMIT_PICKER_DIAGNOSTICS);
    case ACT_DIAG_NEXT:
        return action_commit_op(ed, COMMIT_DIAG_NEXT);
    case ACT_DIAG_PREV:
        return action_commit_op(ed, COMMIT_DIAG_PREV);
    case ACT_GIT_HUNK_NEXT:
        return action_commit_op(ed, COMMIT_GIT_NEXT);
    case ACT_GIT_HUNK_PREV:
        return action_commit_op(ed, COMMIT_GIT_PREV);
    case ACT_LSP_HOVER:
        return action_commit_op(ed, COMMIT_LSP_HOVER);
    case ACT_LSP_DEFINITION:
        return action_lsp_navigate(ed, LFEAT_NAV_DEFINITION);
    case ACT_LSP_DECLARATION:
        return action_lsp_navigate(ed, LFEAT_NAV_DECLARATION);
    case ACT_LSP_TYPE_DEFINITION:
        return action_lsp_navigate(ed, LFEAT_NAV_TYPE_DEFINITION);
    case ACT_LSP_REFERENCES:
        return action_lsp_navigate(ed, LFEAT_NAV_REFERENCES);
    case ACT_LSP_IMPLEMENTATION:
        return action_lsp_navigate(ed, LFEAT_NAV_IMPLEMENTATION);
    case ACT_LSP_SIGNATURE:
        return action_commit_op(ed, COMMIT_LSP_SIGNATURE);
    case ACT_LSP_FORMAT:
        return action_commit_op(ed, COMMIT_LSP_FORMAT);
    case ACT_LSP_RENAME:
        return action_commit_op(ed, COMMIT_LSP_RENAME);
    case ACT_LSP_CODE_ACTION:
        return action_commit_op(ed, COMMIT_LSP_CODE_ACTION);
    case ACT_JUMP_BACK:
        return action_commit_op(ed, COMMIT_JUMP_BACK);
    case ACT_JUMP_FORWARD:
        return action_commit_op(ed, COMMIT_JUMP_FORWARD);
    case ACT_LSP_COMPLETE:
        return comp_open(ed->ws, true);
    }
    return STATUS_OK;
}

/**
 * reports whether a key chord represents plain character input without ctrl,
 * alt, or super modifiers.
 *
 * @param chord key chord to inspect, must not be null.
 * @return true when the chord carries a plain codepoint.
 */
[[nodiscard]] static bool is_text_key(const KeyChord* chord) {
    assert(chord != nullptr);

    constexpr uint8_t BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    return chord->code == KEY_CODEPOINT && (chord->mods & BLOCKING_MODS) == 0;
}

/**
 * reports whether a unicode scalar is printable text outside ASCII control
 * characters, C1 controls, and UTF-16 surrogates.
 *
 * @param scalar candidate unicode scalar value.
 * @return true when the scalar can be inserted as text.
 */
[[nodiscard]] static bool is_scalar_text(uint32_t scalar) {
    const bool is_control = scalar < 0x20U || (scalar >= 0x7FU && scalar <= 0x9FU);
    const bool is_surrogate = scalar >= 0xD800U && scalar <= 0xDFFFU;
    return !is_control && !is_surrogate && scalar <= MAX_SCALAR;
}

/**
 * runs an insert-mode keybinding and notifies completion and LSP hooks when
 * deletions or cursor movement occur.
 *
 * @param ed active edit context, must not be null.
 * @param lookup resolved insert-mode action.
 * @param dispatch dispatch context carrying arena and armed flags, must not be null.
 * @return success on completion, or an action, completion, or LSP error.
 */
[[nodiscard]] static ExecStatus insert_action(
    EditCtx* ed,
    KeyLookupResult lookup,
    const Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(dispatch != nullptr);

    ExecStatus status = run_action(ed, lookup, dispatch);
    if (status != STATUS_OK || ed->ws->mode != MODE_INSERT) {
        return status;
    }

    const Action action = lookup.action;
    const bool is_delete = action == ACT_DELETE_BACKWARD || action == ACT_DELETE_FORWARD;
    if (is_delete) {
        status = comp_on_deleted(ed->ws);
        return status == STATUS_OK ? lfeat_text_deleted(&ed->ws->lsp) : status;
    }

    const bool closes_popups = action == ACT_INSERT_NEWLINE || action == ACT_INSERT_TAB
                               || action == ACT_MOVE_LEFT || action == ACT_MOVE_RIGHT
                               || action == ACT_MOVE_UP || action == ACT_MOVE_DOWN
                               || action == ACT_GOTO_LINE_START || action == ACT_GOTO_LINE_END;
    if (closes_popups) {
        comp_close_popups(ed->ws);
    }
    return STATUS_OK;
}

/**
 * handles one key chord in insert mode, dispatching bound actions first and
 * otherwise inserting printable scalars with automatic pairing and completion.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying arena and armed flags, must not be null.
 * @return success on completion, or an edit, completion, or LSP error.
 */
[[nodiscard]] static ExecStatus insert_key(
    EditCtx* ed,
    const KeyChord* chord,
    const Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const KeyLookupResult lookup = keymap_lookup_binding(&ed->ws->keymap, KEYMAP_INSERT, *chord);
    if (lookup.action != ACT_NONE) {
        return insert_action(ed, lookup, dispatch);
    }
    if (!is_text_key(chord) || !is_scalar_text(chord->codepoint)) {
        return STATUS_OK;
    }
    ExecStatus status = autopair_type(ed, chord->codepoint);
    if (status == STATUS_OK) {
        status = comp_on_typed(ed->ws, chord->codepoint);
    }
    return status == STATUS_OK ? lfeat_text_typed(&ed->ws->lsp, chord->codepoint) : status;
}

/**
 * handles one key chord in normal or select mode when no prefix is pending,
 * accumulating repeat counts and dispatching matched actions.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context updated with the pressed key, must not be null.
 * @return success on completion, or an action execution error.
 */
[[nodiscard]] static ExecStatus base_key(EditCtx* ed, const KeyChord* chord, Dispatch* dispatch) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const bool is_digit = is_text_key(chord) && chord->codepoint >= '0' && chord->codepoint <= '9';
    const bool extends_count = is_digit && (chord->codepoint != '0' || ed->ws->count > 0);
    if (extends_count) {
        const uint32_t next_count = ed->ws->count * 10U + (chord->codepoint - '0');
        ed->ws->count = min_u32(next_count, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }

    KeyLookupResult lookup = { 0 };
    if (ed->ws->mode == MODE_SELECT) {
        lookup = keymap_lookup_binding(&ed->ws->keymap, KEYMAP_SELECT, *chord);
    }
    if (lookup.action == ACT_NONE) {
        lookup = keymap_lookup_binding(&ed->ws->keymap, KEYMAP_NORMAL, *chord);
    }
    dispatch->key = chord->codepoint;
    const ExecStatus status = run_action(ed, lookup, dispatch);
    if (ed->ws->pending == PENDING_NONE) {
        ws_reset_command_state(ed->ws);
    }
    return status;
}

/**
 * dispatches the second key of a two-key prefix binding using the active
 * sub-keymap and clears command state if no new pending state started.
 *
 * @param ed active edit context, must not be null.
 * @param map sub-keymap corresponding to the active prefix.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context updated with the pressed key, must not be null.
 * @return success on completion, or an action execution error.
 */
[[nodiscard]] static ExecStatus prefix_key(
    EditCtx* ed,
    KeymapId map,
    const KeyChord* chord,
    Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const KeyLookupResult lookup = keymap_lookup_binding(&ed->ws->keymap, map, *chord);
    ed->ws->pending = PENDING_NONE;
    dispatch->key = chord->codepoint;
    const ExecStatus status = run_action(ed, lookup, dispatch);
    if (ed->ws->pending == PENDING_NONE) {
        ws_reset_command_state(ed->ws);
    }
    return status;
}

/**
 * resolves a pending register selection key into the workspace register or
 * resets command state when the key is not a valid register name.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @return always returns success after updating workspace state.
 */
[[nodiscard]] static ExecStatus register_key(EditCtx* ed, const KeyChord* chord) {
    assert(ed != nullptr);
    assert(chord != nullptr);

    RegId id = REG_DEFAULT;
    ed->ws->pending = PENDING_NONE;
    if (!is_text_key(chord) || !reg_from_char(chord->codepoint, &id)) {
        ws_set_message(ed->ws, "invalid register");
        ws_reset_command_state(ed->ws);
        return STATUS_OK;
    }
    ed->ws->reg = id;
    ed->ws->reg_char = u8_from_u32(chord->codepoint);
    ed->ws->pending_len = 0;
    return STATUS_OK;
}

/**
 * extracts an accepted scalar argument for single-character pending commands,
 * accepting printable scalars, enter as newline, and plain tab.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param out_scalar output scalar value on success, must not be null.
 * @return true if the chord yielded a valid target scalar.
 */
[[nodiscard]] static bool take_char(EditCtx* ed, const KeyChord* chord, uint32_t* out_scalar) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(out_scalar != nullptr);

    ed->ws->pending = PENDING_NONE;
    if (is_text_key(chord)) {
        *out_scalar = chord->codepoint;
        return is_scalar_text(*out_scalar);
    }
    if (chord->code == KEY_ENTER) {
        *out_scalar = '\n';
        return true;
    }
    if (chord->code == KEY_TAB && chord->mods == 0) {
        *out_scalar = '\t';
        return true;
    }
    return false;
}

/**
 * completes a pending single-character command such as character search,
 * replace, text object, or surround operation.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying the frame arena, must not be null.
 * @return success on completion, or the executed command's error.
 */
[[nodiscard]] static ExecStatus char_key(
    EditCtx* ed,
    const KeyChord* chord,
    const Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    const PendingKind kind = ed->ws->pending;
    uint32_t scalar = 0;
    if (!take_char(ed, chord, &scalar)) {
        ws_reset_command_state(ed->ws);
        return STATUS_OK;
    }

    uint8_t bytes[4];
    const ByteSlice target = slice_from_parts(bytes, utf8_encode(scalar, bytes));
    const uint32_t count = ed->ws->count;
    ExecStatus status = STATUS_OK;

    switch (kind) {
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
        status = cmd_motion(ed, motion_for_pending(kind), count, target);
        break;
    case PENDING_REPLACE:
        status = cmd_replace(ed, target, dispatch->frame);
        break;
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
        status = cmd_textobj(ed, scalar, kind == PENDING_TEXTOBJ_AROUND, count);
        break;
    case PENDING_SURROUND_ADD:
        status = cmd_surround_add(ed, scalar);
        break;
    case PENDING_SURROUND_DELETE:
        status = cmd_surround_delete(ed, scalar);
        break;
    case PENDING_SURROUND_REPLACE_FROM:
        ed->ws->surround_from = scalar;
        set_pending(ed, PENDING_SURROUND_REPLACE_TO, scalar);
        return STATUS_OK;
    case PENDING_SURROUND_REPLACE_TO:
        status = cmd_surround_replace(ed, ed->ws->surround_from, scalar);
        break;
    case PENDING_NONE:
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
    case PENDING_REGISTER:
        break;
    }
    ws_reset_command_state(ed->ws);
    return status;
}

/**
 * routes a key chord while a prefix, register, or character-taking command
 * is pending, cancelling pending state on escape.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying arena and armed flags, must not be null.
 * @return success on completion, or the completed command's error.
 */
[[nodiscard]] static ExecStatus pending_key(
    EditCtx* ed,
    const KeyChord* chord,
    Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    if (chord->code == KEY_ESC) {
        ws_reset_command_state(ed->ws);
        return STATUS_OK;
    }
    switch (ed->ws->pending) {
    case PENDING_NONE:
        return STATUS_OK;
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_SPACE:
    case PENDING_WINDOW:
    case PENDING_NEXT:
    case PENDING_PREV:
        return prefix_key(ed, keymap_for_pending(ed->ws->pending), chord, dispatch);
    case PENDING_REGISTER:
        return register_key(ed, chord);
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
        return char_key(ed, chord, dispatch);
    }
    return STATUS_OK;
}

/**
 * dispatches a key chord according to insert, pending, or normal/select mode.
 *
 * @param ed active edit context, must not be null.
 * @param chord incoming key chord, must not be null.
 * @param dispatch dispatch context carrying arena and armed flags, must not be null.
 * @return success on completion, or the dispatched action's error.
 */
[[nodiscard]] static ExecStatus dispatch_key(
    EditCtx* ed,
    const KeyChord* chord,
    Dispatch* dispatch
) {
    assert(ed != nullptr);
    assert(chord != nullptr);
    assert(dispatch != nullptr);

    if (ed->ws->mode == MODE_INSERT) {
        return insert_key(ed, chord, dispatch);
    }
    if (ed->ws->pending != PENDING_NONE) {
        return pending_key(ed, chord, dispatch);
    }
    return base_key(ed, chord, dispatch);
}

/**
 * routes a terminal key event across prompt, picker, file tree, popup, and
 * main buffer keymaps while preserving armed quit/save state across prefixes.
 *
 * @param ed active edit context, must not be null.
 * @param event decoded key input event, must not be null.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or the active handler's error.
 */
[[nodiscard]] static ExecStatus handle_key(EditCtx* ed, const InputEvent* event, Arena* frame) {
    assert(ed != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    Workspace* ws = ed->ws;
    Dispatch dispatch = {
        .frame = frame,
        .key = 0,
        .quit_was = ws->quit_armed,
        .save_was = ws->save_armed,
    };
    ws->quit_armed = false;
    ws->save_armed = false;
    ws->message_len = 0;

    switch (ws->mode) {
    case MODE_COMMAND:
        return ex_prompt_handle_key(ws, frame, event);
    case MODE_PICKER:
        return picker_handle_key(ws, frame, event);
    case MODE_NORMAL:
    case MODE_SELECT:
    case MODE_INSERT:
        break;
    }

    if (ws->tree.focused) {
        return tree_handle_key(ws, frame, event);
    }
    const KeyChord chord = keymap_chord_from_event(event);
    ExecStatus popup_status = STATUS_OK;
    if (popup_key(ed, &chord, &popup_status)) {
        return popup_status;
    }
    const ExecStatus status = dispatch_key(ed, &chord, &dispatch);
    if (status == STATUS_OK && ws->pending != PENDING_NONE) {
        ws->quit_armed = dispatch.quit_was;
        ws->save_armed = dispatch.save_was;
    }
    return status;
}

/**
 * routes a bracketed paste data chunk to the active prompt, picker, or insert
 * cursors, ignoring paste chunks in normal and select modes.
 *
 * @param ed active edit context, must not be null.
 * @param event paste chunk input event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or a prompt, picker, or insert error.
 */
[[nodiscard]] static ExecStatus handle_paste_chunk(
    EditCtx* ed,
    const InputEvent* event,
    uint64_t now_ns,
    Arena* frame
) {
    assert(ed != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    Workspace* ws = ed->ws;
    switch (ws->mode) {
    case MODE_COMMAND:
        return ex_prompt_handle_key(ws, frame, event);
    case MODE_PICKER:
        return picker_handle_key(ws, frame, event);
    case MODE_NORMAL:
    case MODE_SELECT:
        ws_set_message(ws, "paste ignored outside insert mode");
        return STATUS_OK;
    case MODE_INSERT:
        ws->last_edit_ns = now_ns;
        comp_close_popups(ws);
        return ins_text(ed, event->as.data.bytes);
    }
    return STATUS_OK;
}

/**
 * dispatches one decoded terminal input event into the focused workspace.
 *
 * @param ws active workspace, must not be null.
 * @param event decoded input event, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or an input handler error.
 */
[[nodiscard]] static ExecStatus handle_event(
    Workspace* ws,
    const InputEvent* event,
    uint64_t now_ns,
    Arena* frame
) {
    assert(ws != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    EditCtx ed = editor_focus(ws);
    switch (event->kind) {
    case INPUT_EVENT_KEY:
        ws->last_edit_ns = now_ns;
        return handle_key(&ed, event, frame);
    case INPUT_EVENT_PASTE_CHUNK:
        return handle_paste_chunk(&ed, event, now_ns, frame);
    case INPUT_EVENT_PASTE_START:
    case INPUT_EVENT_PASTE_END:
    case INPUT_EVENT_KITTY_CAPS:
    case INPUT_EVENT_DA1:
    case INPUT_EVENT_DEC_MODE_REPORT:
    case INPUT_EVENT_CURSOR_POS:
    case INPUT_EVENT_OSC52_CLIPBOARD:
        return STATUS_OK;
    case INPUT_EVENT_MOUSE:
        return mouse_handle(ws, event, now_ns, frame);
    }
    return STATUS_OK;
}

/**
 * dispatches one terminal input event through the pure editor state machine
 * and synchronizes the file tree view afterward.
 *
 * @param ws active workspace, must not be null.
 * @param event decoded input event to process, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds used for insert idle tracking.
 * @param frame frame scratch arena, must not be null.
 * @return success on completion, or a command, edit, or tree sync error.
 */
[[nodiscard]] ExecStatus editor_handle_event(
    Workspace* ws,
    const InputEvent* event,
    uint64_t now_ns,
    Arena* frame
) {
    assert(ws != nullptr);
    assert(event != nullptr);
    assert(frame != nullptr);

    const ExecStatus status = handle_event(ws, event, now_ns, frame);
    if (status != STATUS_OK) {
        return status;
    }
    return tree_sync(ws, frame);
}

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
) {
    assert(ws != nullptr);
    assert(frame != nullptr);

    EditCtx ed = editor_focus(ws);
    const Dispatch dispatch = {
        .frame = frame,
        .key = 0,
        .quit_was = false,
        .save_was = false,
    };
    const KeyLookupResult lookup = { .action = action, .command = command };
    const ExecStatus status = run_action(&ed, lookup, &dispatch);
    if (ws->pending == PENDING_NONE) {
        ws_reset_command_state(ws);
    }
    return status;
}

/**
 * advances completion timers and commits any open insert-mode undo group once
 * the insert idle timeout has elapsed.
 *
 * @param ws active workspace, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return success on completion, or a completion or undo commit error.
 */
[[nodiscard]] ExecStatus editor_tick(Workspace* ws, uint64_t now_ns) {
    assert(ws != nullptr);

    const ExecStatus comp_status = comp_tick(ws, now_ns);
    if (comp_status != STATUS_OK) {
        return comp_status;
    }
    EditCtx ed = editor_focus(ws);
    if (ws->mode != MODE_INSERT || !ed.slot->group_open) {
        return STATUS_OK;
    }
    const bool idle_elapsed =
        now_ns >= ws->last_edit_ns && now_ns - ws->last_edit_ns >= EDITOR_IDLE_COMMIT_NS;
    if (!idle_elapsed) {
        return STATUS_OK;
    }
    return ed_group_commit(&ed);
}

/**
 * computes milliseconds until the next completion tick or insert-mode idle
 * commit is due.
 *
 * @param ws active workspace to inspect, must not be null.
 * @param now_ns monotonic timestamp in nanoseconds.
 * @return milliseconds until the next timer fires, or negative one when idle.
 */
[[nodiscard]] int32_t editor_idle_timeout_ms(const Workspace* ws, uint64_t now_ns) {
    assert(ws != nullptr);

    const int32_t complete_ms = comp_timeout_ms(ws, now_ns);
    if (ws->mode != MODE_INSERT || !ws_focused_buffer_const(ws)->group_open) {
        return complete_ms;
    }
    const uint64_t deadline = ws->last_edit_ns + EDITOR_IDLE_COMMIT_NS;
    int32_t commit_ms = 0;
    if (now_ns < deadline) {
        commit_ms = i32_from_u64((deadline - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
    }
    return complete_ms >= 0 && complete_ms < commit_ms ? complete_ms : commit_ms;
}
