/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-10
 */
#include "editor/editor.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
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
#include "editor/popup.h"
#include "editor/picker.h"
#include "editor/registers.h"
#include "editor/search.h"
#include "editor/structural.h"
#include "editor/theme.h"
#include "editor/tree.h"
#include "editor/workspace.h"
#include "lsp/feature.h"
#include "lsp/ui.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t MAX_SCALAR = 0x10FFFFU;
constexpr uint64_t NS_PER_MS = 1000000ULL;

typedef struct {
    Arena* frame;
    uint32_t key;
    bool quit_was;
    bool save_was;
} Dispatch;

EditCtx editor_focus(Workspace* ws) {
    assert(ws != nullptr);
    View* view = ws_focused_view(ws);
    BufferSlot* slot = ws_buffer(ws, view->buffer);
    return (EditCtx){
        .ws = ws,
        .view_id = ws->focus,
        .view = view,
        .slot = slot,
        .buf = &slot->buf,
    };
}

MotionCtx editor_motion_ctx(const EditCtx* ed) {
    return (MotionCtx){
        .buf = ed->buf,
        .tabstop = ed->view->cfg.tabstop,
        .width_mode = ed->view->cfg.width_mode,
    };
}

uint16_t editor_view_rows(const EditCtx* ed) {
    return ws_view_text_rect(ed->view).h;
}

ViewRect editor_view_rect(const EditCtx* ed) {
    ViewRect rect = ws_view_text_rect(ed->view);
    return (ViewRect){
        .x = rect.x,
        .y = rect.y,
        .w = rect.w > 0 ? rect.w : 1U,
        .h = rect.h > 0 ? rect.h : 1U,
    };
}

constexpr uint32_t EDITOR_GUIDE_WIDTH_MAX = 32;

LayoutEnv editor_layout_env(EditCtx* ed) {
    LayoutEnv env =
        layout_env_make(&ed->view->cache, ed->buf, &ed->view->cfg, editor_view_rect(ed));
    const Theme* theme = &ed->ws->theme;
    env.fg = theme->fg;
    env.bg = theme->bg;
    env.gutter_fg = theme->gutter_fg;
    env.gutter_bg = theme->gutter_bg;
    env.gutter_active_fg = theme->gutter_active_fg;
    env.gutter_active_attrs = CELL_ATTR_BOLD;
    const UiOptions* ui = &ed->ws->options.ui;
    if (ui->cursorline && view_id_eq(ed->view_id, ed->ws->focus)) {
        env.cursorline_bg = theme->cursorline_bg;
    }
    if (ui->inlay_hints) {
        const LspHints* hints = &ed->slot->lsp.hints;
        env.virt = lsp_hints_items(hints);
        env.virt_text = hints->text.data;
        env.virt_count = lsp_hints_count(hints);
        env.virt_epoch = hints->epoch;
        env.virt_fg = theme->inlay_hint_fg;
        env.virt_bg = theme->inlay_hint_bg;
        env.virt_attrs = CELL_ATTR_ITALIC;
        env.virt_cursor_before = ed->ws->mode == MODE_INSERT;
    }
    if (ui->indent_guides) {
        uint32_t width = ws_buffer_indent_width(ed->ws, ed->slot, ed->view->cfg.tabstop);
        env.guide_width = u8_from_u32(min_u32(max_u32(width, 1U), EDITOR_GUIDE_WIDTH_MAX));
        env.guide_fg = theme->indent_guide_fg;
        env.guide_ascii = !ui->icons;
    }
    return env;
}

static void toggle_wrap(EditCtx* ed) {
    ed->view->cfg.wrap = !ed->view->cfg.wrap;
    ed->view->anchor.top_visual_row = 0;
    ed->view->anchor.horiz_col = 0;
    layout_cache_invalidate_all(&ed->view->cache);
}

static void set_pending(EditCtx* ed, PendingKind kind, uint32_t key) {
    uint8_t bytes[4];
    uint8_t len = utf8_encode(key, bytes);
    if ((uint32_t)ed->ws->pending_len + len <= EDITOR_PENDING_CAP) {
        core_memcpy(ed->ws->pending_keys + ed->ws->pending_len, bytes, len);
        ed->ws->pending_len = u8_from_u32((uint32_t)ed->ws->pending_len + len);
    }
    ed->ws->pending = kind;
}

static void report_save(EditCtx* ed, ExecStatus st, bool forced) {
    switch (st) {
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

static ExecStatus action_save(EditCtx* ed, const Dispatch* d) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    st = ws_save_buffer(ed->ws, ed->view->buffer, d->frame, slice_empty(), d->save_was);
    report_save(ed, st, d->save_was);
    return STATUS_OK;
}

static ExecStatus action_quit(EditCtx* ed, const Dispatch* d, const char* armed_message) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    if (!ws_try_quit(ed->ws, d->quit_was)) {
        ed->ws->quit_armed = true;
        ws_set_message(ed->ws, armed_message);
    }
    return STATUS_OK;
}

static ExecStatus action_window_close(EditCtx* ed, const Dispatch* d) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    Workspace* ws = ed->ws;
    st = ws_close_view(ws, ed->view_id);
    if (st == STATUS_ERR_BUSY) {
        return action_quit(ed, d, "unsaved changes: Ctrl-w q again to quit");
    }
    return st;
}

static ExecStatus action_window_split(EditCtx* ed, SplitKind kind) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return ws_split(ed->ws, ed->view_id, kind, BUFFER_NULL, nullptr);
}

static ExecStatus action_window_focus(EditCtx* ed, FocusDir dir) {
    ExecStatus st = ins_commit(ed);
    if (st == STATUS_OK) {
        (void)ws_focus_direction(ed->ws, dir);
    }
    return st;
}

static ExecStatus action_window_next(EditCtx* ed) {
    ExecStatus st = ins_commit(ed);
    if (st == STATUS_OK) {
        ws_focus_cycle(ed->ws, true);
    }
    return st;
}

static ExecStatus action_window_only(EditCtx* ed) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return ws_only(ed->ws, ed->view_id);
}

static ExecStatus action_motion(EditCtx* ed, MotionKind kind) {
    if (ed->ws->mode == MODE_INSERT) {
        return ins_move(ed, kind);
    }
    return cmd_motion(ed, kind, ed->ws->count, slice_empty());
}

static ExecStatus action_page(EditCtx* ed, bool down) {
    uint64_t rows = max_u64(editor_view_rows(ed), 1U);
    uint64_t steps = rows * max_u32(ed->ws->count, 1U);
    uint32_t count = u32_from_u64(min_u64(steps, EDITOR_COUNT_MAX));
    return cmd_motion(ed, down ? MOTION_DOWN : MOTION_UP, count, slice_empty());
}

static ExecStatus action_search_open(EditCtx* ed, RegexDir dir) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return search_prompt_open(ed->ws, dir, ed->ws->count);
}

static ExecStatus action_structural_open(EditCtx* ed, PromptKind kind) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return structural_prompt_open(ed->ws, kind);
}

static ExecStatus action_filter_open(EditCtx* ed, PromptKind kind) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    return filter_prompt_open(ed->ws, kind);
}

static void action_cancel(EditCtx* ed) {
    bool had_work =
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

static ExecStatus action_escape(EditCtx* ed) {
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

static PendingKind pending_for_action(Action action) {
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
    for (uint64_t i = 0; i < sizeof(TABLE) / sizeof(TABLE[0]); i += 1U) {
        if (TABLE[i].action == action) {
            return TABLE[i].kind;
        }
    }
    assert(false);
    return PENDING_NONE;
}

static MotionKind motion_for_pending(PendingKind kind) {
    constexpr MotionKind TABLE[] = {
        [PENDING_FIND_NEXT - PENDING_FIND_NEXT] = MOTION_FIND_NEXT,
        [PENDING_TILL_NEXT - PENDING_FIND_NEXT] = MOTION_TILL_NEXT,
        [PENDING_FIND_PREV - PENDING_FIND_NEXT] = MOTION_FIND_PREV,
        [PENDING_TILL_PREV - PENDING_FIND_NEXT] = MOTION_TILL_PREV,
    };
    assert(kind >= PENDING_FIND_NEXT && kind <= PENDING_TILL_PREV);
    return TABLE[kind - PENDING_FIND_NEXT];
}

static KeymapId keymap_for_pending(PendingKind kind) {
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

static ExecStatus run_action(EditCtx* ed, KeyLookupResult res, const Dispatch* d) {
    switch (res.action) {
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
        set_pending(ed, pending_for_action(res.action), d->key);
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
        return cmd_paste(ed, true, d->frame);
    case ACT_PASTE_BEFORE:
        return cmd_paste(ed, false, d->frame);
    case ACT_UNDO:
        return cmd_history(ed, false, ed->ws->count);
    case ACT_REDO:
        return cmd_history(ed, true, ed->ws->count);
    case ACT_INDENT:
        return cmd_indent(ed, false, ed->ws->count, d->frame);
    case ACT_DEDENT:
        return cmd_indent(ed, true, ed->ws->count, d->frame);
    case ACT_INSERT:
        return ins_enter(ed, INSERT_AT_START, d->frame);
    case ACT_APPEND:
        return ins_enter(ed, INSERT_AT_END, d->frame);
    case ACT_INSERT_LINE_START:
        return ins_enter(ed, INSERT_LINE_START, d->frame);
    case ACT_APPEND_LINE_END:
        return ins_enter(ed, INSERT_LINE_END, d->frame);
    case ACT_OPEN_BELOW:
        return ins_enter(ed, INSERT_OPEN_BELOW, d->frame);
    case ACT_OPEN_ABOVE:
        return ins_enter(ed, INSERT_OPEN_ABOVE, d->frame);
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
        return action_window_close(ed, d);
    case ACT_WIN_ONLY:
        return action_window_only(ed);
    case ACT_BUFFER_NEXT:
    case ACT_BUFFER_PREV: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        BufferId next = ws_buffer_cycle(ed->ws, ed->view->buffer, res.action == ACT_BUFFER_NEXT);
        st = ws_set_view_buffer(ed->ws, ed->view_id, next);
        if (st == STATUS_OK) {
            feedback_buffer_switched(ed->ws);
        }
        return st;
    }
    case ACT_INSERT_NEWLINE:
        return autopair_newline(ed);
    case ACT_INSERT_TAB:
        return ins_tab(ed, d->frame);
    case ACT_DELETE_BACKWARD:
        return ins_delete(ed, true);
    case ACT_DELETE_FORWARD:
        return ins_delete(ed, false);
    case ACT_SAVE:
        return action_save(ed, d);
    case ACT_QUIT:
        return action_quit(ed, d, "unsaved changes: Ctrl-Q again to quit");
    case ACT_TOGGLE_WRAP:
        toggle_wrap(ed);
        return STATUS_OK;
    case ACT_ENTER_COMMAND: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        return ex_prompt_open(ed->ws, PROMPT_COMMAND);
    }
    case ACT_SEARCH_FORWARD:
        return action_search_open(ed, REGEX_DIR_FORWARD);
    case ACT_SEARCH_BACKWARD:
        return action_search_open(ed, REGEX_DIR_BACKWARD);
    case ACT_SEARCH_NEXT:
        return search_repeat(ed, false, max_u32(ed->ws->count, 1U));
    case ACT_SEARCH_PREV:
        return search_repeat(ed, true, max_u32(ed->ws->count, 1U));
    case ACT_SEARCH_SELECTION:
        return search_selection(ed, d->frame);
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
    case ACT_EX_COMMAND: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        st = ex_exec_line(ed->ws, d->frame, res.command);
        return st == STATUS_ERR_OOM ? st : STATUS_OK;
    }
    case ACT_TREE_FOCUS:
        return tree_space_e(ed->ws, d->frame);
    case ACT_PICKER_FILES: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        st = picker_open_files(ed->ws, d->frame, slice_empty());
        if (st != STATUS_OK && st != STATUS_ERR_OOM) {
            ws_set_message(ed->ws, "cannot open directory");
            return STATUS_OK;
        }
        return st;
    }
    case ACT_PICKER_BUFFERS: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        return picker_open_buffers(ed->ws);
    }
    case ACT_PICKER_DIAGNOSTICS: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        return picker_open_diagnostics(ed->ws);
    }
    case ACT_DIAG_NEXT:
    case ACT_DIAG_PREV: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        return lcmd_diag_goto(ed->ws, res.action == ACT_DIAG_NEXT);
    }
    case ACT_GIT_HUNK_NEXT:
    case ACT_GIT_HUNK_PREV: {
        ExecStatus st = ins_commit(ed);
        if (st != STATUS_OK) {
            return st;
        }
        return gsigns_goto(ed->ws, res.action == ACT_GIT_HUNK_NEXT);
    }
    case ACT_LSP_HOVER: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_hover(ed->ws);
    }
    case ACT_LSP_DEFINITION: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_navigate(ed->ws, LFEAT_NAV_DEFINITION);
    }
    case ACT_LSP_DECLARATION: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_navigate(ed->ws, LFEAT_NAV_DECLARATION);
    }
    case ACT_LSP_TYPE_DEFINITION: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_navigate(ed->ws, LFEAT_NAV_TYPE_DEFINITION);
    }
    case ACT_LSP_REFERENCES: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_navigate(ed->ws, LFEAT_NAV_REFERENCES);
    }
    case ACT_LSP_IMPLEMENTATION: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_navigate(ed->ws, LFEAT_NAV_IMPLEMENTATION);
    }
    case ACT_LSP_SIGNATURE: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_signature(ed->ws);
    }
    case ACT_LSP_FORMAT: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_format(ed->ws);
    }
    case ACT_LSP_RENAME: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_rename_prompt(ed->ws);
    }
    case ACT_LSP_CODE_ACTION: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lfeat_code_actions(ed->ws);
    }
    case ACT_JUMP_BACK: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lcmd_jump_step(ed->ws, false);
    }
    case ACT_JUMP_FORWARD: {
        ExecStatus st = ins_commit(ed);
        return st != STATUS_OK ? st : lcmd_jump_step(ed->ws, true);
    }
    case ACT_LSP_COMPLETE:
        return comp_open(ed->ws, true);
    }
    return STATUS_OK;
}

static bool is_text_key(const KeyChord* chord) {
    constexpr uint8_t BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    return chord->code == KEY_CODEPOINT && (chord->mods & BLOCKING_MODS) == 0;
}

static bool is_scalar_text(uint32_t cp) {
    return cp >= 0x20U && !(cp >= 0x7FU && cp <= 0x9FU) && !(cp >= 0xD800U && cp <= 0xDFFFU)
           && cp <= MAX_SCALAR;
}

static ExecStatus insert_action(EditCtx* ed, KeyLookupResult res, Dispatch* d) {
    ExecStatus st = run_action(ed, res, d);
    if (st != STATUS_OK || ed->ws->mode != MODE_INSERT) {
        return st;
    }
    Action action = res.action;
    if (action == ACT_DELETE_BACKWARD || action == ACT_DELETE_FORWARD) {
        st = comp_on_deleted(ed->ws);
        return st == STATUS_OK ? lfeat_text_deleted(ed->ws) : st;
    }
    if (action == ACT_INSERT_NEWLINE || action == ACT_INSERT_TAB || action == ACT_MOVE_LEFT
        || action == ACT_MOVE_RIGHT || action == ACT_MOVE_UP || action == ACT_MOVE_DOWN
        || action == ACT_GOTO_LINE_START || action == ACT_GOTO_LINE_END) {
        comp_close_popups(ed->ws);
    }
    return STATUS_OK;
}

static ExecStatus insert_key(EditCtx* ed, const KeyChord* chord, Dispatch* d) {
    KeyLookupResult res = keymap_lookup_binding(&ed->ws->keymap, KEYMAP_INSERT, *chord);
    if (res.action != ACT_NONE) {
        return insert_action(ed, res, d);
    }
    if (!is_text_key(chord) || !is_scalar_text(chord->codepoint)) {
        return STATUS_OK;
    }
    ExecStatus st = autopair_type(ed, chord->codepoint);
    if (st == STATUS_OK) {
        st = comp_on_typed(ed->ws, chord->codepoint);
    }
    return st == STATUS_OK ? lfeat_text_typed(ed->ws, chord->codepoint) : st;
}

static ExecStatus base_key(EditCtx* ed, const KeyChord* chord, Dispatch* d) {
    if (is_text_key(chord) && chord->codepoint >= '0' && chord->codepoint <= '9'
        && (chord->codepoint != '0' || ed->ws->count > 0)) {
        uint32_t next = ed->ws->count * 10U + (chord->codepoint - '0');
        ed->ws->count = min_u32(next, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }
    KeyLookupResult res = { 0 };
    if (ed->ws->mode == MODE_SELECT) {
        res = keymap_lookup_binding(&ed->ws->keymap, KEYMAP_SELECT, *chord);
    }
    if (res.action == ACT_NONE) {
        res = keymap_lookup_binding(&ed->ws->keymap, KEYMAP_NORMAL, *chord);
    }
    d->key = chord->codepoint;
    ExecStatus st = run_action(ed, res, d);
    if (ed->ws->pending == PENDING_NONE) {
        ws_reset_command_state(ed->ws);
    }
    return st;
}

static ExecStatus prefix_key(EditCtx* ed, KeymapId map, const KeyChord* chord, Dispatch* d) {
    KeyLookupResult res = keymap_lookup_binding(&ed->ws->keymap, map, *chord);
    ed->ws->pending = PENDING_NONE;
    d->key = chord->codepoint;
    ExecStatus st = run_action(ed, res, d);
    if (ed->ws->pending == PENDING_NONE) {
        ws_reset_command_state(ed->ws);
    }
    return st;
}

static ExecStatus register_key(EditCtx* ed, const KeyChord* chord) {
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

static bool take_char(EditCtx* ed, const KeyChord* chord, uint32_t* out) {
    ed->ws->pending = PENDING_NONE;
    if (is_text_key(chord)) {
        *out = chord->codepoint;
        return is_scalar_text(*out);
    }
    if (chord->code == KEY_ENTER) {
        *out = '\n';
        return true;
    }
    if (chord->code == KEY_TAB && chord->mods == 0) {
        *out = '\t';
        return true;
    }
    return false;
}

static ExecStatus char_key(EditCtx* ed, const KeyChord* chord, Dispatch* d) {
    PendingKind kind = ed->ws->pending;
    uint32_t cp = 0;
    if (!take_char(ed, chord, &cp)) {
        ws_reset_command_state(ed->ws);
        return STATUS_OK;
    }
    uint8_t bytes[4];
    ByteSlice target = slice_from_parts(bytes, utf8_encode(cp, bytes));
    ExecStatus st = STATUS_OK;
    uint32_t count = ed->ws->count;
    switch (kind) {
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
        st = cmd_motion(ed, motion_for_pending(kind), count, target);
        break;
    case PENDING_REPLACE:
        st = cmd_replace(ed, target, d->frame);
        break;
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
        st = cmd_textobj(ed, cp, kind == PENDING_TEXTOBJ_AROUND, count);
        break;
    case PENDING_SURROUND_ADD:
        st = cmd_surround_add(ed, cp);
        break;
    case PENDING_SURROUND_DELETE:
        st = cmd_surround_delete(ed, cp);
        break;
    case PENDING_SURROUND_REPLACE_FROM:
        ed->ws->surround_from = cp;
        set_pending(ed, PENDING_SURROUND_REPLACE_TO, cp);
        return STATUS_OK;
    case PENDING_SURROUND_REPLACE_TO:
        st = cmd_surround_replace(ed, ed->ws->surround_from, cp);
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
    return st;
}

static ExecStatus pending_key(EditCtx* ed, const KeyChord* chord, Dispatch* d) {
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
        return prefix_key(ed, keymap_for_pending(ed->ws->pending), chord, d);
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
        return char_key(ed, chord, d);
    }
    return STATUS_OK;
}

static ExecStatus dispatch_key(EditCtx* ed, const KeyChord* chord, Dispatch* d) {
    if (ed->ws->mode == MODE_INSERT) {
        return insert_key(ed, chord, d);
    }
    if (ed->ws->pending != PENDING_NONE) {
        return pending_key(ed, chord, d);
    }
    return base_key(ed, chord, d);
}

static ExecStatus handle_key(EditCtx* ed, const InputEvent* ev, Arena* frame) {
    Workspace* ws = ed->ws;
    Dispatch d = {
        .frame = frame,
        .key = 0,
        .quit_was = ws->quit_armed,
        .save_was = ws->save_armed,
    };
    ws->quit_armed = false;
    ws->save_armed = false;
    ws->message_len = 0;
    if (ws->mode == MODE_COMMAND) {
        return ex_prompt_handle_key(ws, frame, ev);
    }
    if (ws->mode == MODE_PICKER) {
        return picker_handle_key(ws, frame, ev);
    }
    if (ws->tree.focused) {
        return tree_handle_key(ws, frame, ev);
    }
    KeyChord chord = keymap_chord_from_event(ev);
    ExecStatus popup_st = STATUS_OK;
    if (popup_key(ed, &chord, &popup_st)) {
        return popup_st;
    }
    ExecStatus st = dispatch_key(ed, &chord, &d);
    if (st == STATUS_OK && ws->pending != PENDING_NONE) {
        ws->quit_armed = d.quit_was;
        ws->save_armed = d.save_was;
    }
    return st;
}

static ExecStatus handle_event(Workspace* ws, const InputEvent* ev, uint64_t now_ns, Arena* frame) {
    EditCtx ed = editor_focus(ws);
    switch (ev->kind) {
    case INPUT_EVENT_KEY:
        ws->last_edit_ns = now_ns;
        return handle_key(&ed, ev, frame);
    case INPUT_EVENT_PASTE_CHUNK:
        if (ws->mode == MODE_COMMAND) {
            return ex_prompt_handle_key(ws, frame, ev);
        }
        if (ws->mode == MODE_PICKER) {
            return picker_handle_key(ws, frame, ev);
        }
        if (ws->mode != MODE_INSERT) {
            ws_set_message(ws, "paste ignored outside insert mode");
            return STATUS_OK;
        }
        ws->last_edit_ns = now_ns;
        comp_close_popups(ws);
        return ins_text(&ed, ev->data);
    case INPUT_EVENT_PASTE_START:
    case INPUT_EVENT_PASTE_END:
    case INPUT_EVENT_KITTY_CAPS:
    case INPUT_EVENT_DA1:
    case INPUT_EVENT_DEC_MODE_REPORT:
    case INPUT_EVENT_CURSOR_POS:
    case INPUT_EVENT_OSC52_CLIPBOARD:
        return STATUS_OK;
    case INPUT_EVENT_MOUSE:
        return mouse_handle(ws, ev, now_ns, frame);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus editor_handle_event(
    Workspace* ws,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame
) {
    assert(ws != nullptr);
    assert(ev != nullptr);
    assert(frame != nullptr);
    ExecStatus st = handle_event(ws, ev, now_ns, frame);
    if (st != STATUS_OK) {
        return st;
    }
    return tree_sync(ws, frame);
}

[[nodiscard]] ExecStatus editor_run_action(
    Workspace* ws,
    Arena* frame,
    Action action,
    ByteSlice command
) {
    assert(ws != nullptr);
    assert(frame != nullptr);
    EditCtx ed = editor_focus(ws);
    Dispatch d = { .frame = frame, .key = 0, .quit_was = false, .save_was = false };
    KeyLookupResult res = { .action = action, .command = command };
    ExecStatus st = run_action(&ed, res, &d);
    if (ws->pending == PENDING_NONE) {
        ws_reset_command_state(ws);
    }
    return st;
}

[[nodiscard]] ExecStatus editor_tick(Workspace* ws, uint64_t now_ns) {
    assert(ws != nullptr);
    ExecStatus comp_st = comp_tick(ws, now_ns);
    if (comp_st != STATUS_OK) {
        return comp_st;
    }
    EditCtx ed = editor_focus(ws);
    if (ws->mode != MODE_INSERT || !ed.slot->group_open) {
        return STATUS_OK;
    }
    if (now_ns < ws->last_edit_ns || now_ns - ws->last_edit_ns < EDITOR_IDLE_COMMIT_NS) {
        return STATUS_OK;
    }
    return ed_group_commit(&ed);
}

int32_t editor_idle_timeout_ms(const Workspace* ws, uint64_t now_ns) {
    assert(ws != nullptr);
    int32_t comp_ms = comp_timeout_ms(ws, now_ns);
    if (ws->mode != MODE_INSERT || !ws_focused_buffer_const(ws)->group_open) {
        return comp_ms;
    }
    uint64_t deadline = ws->last_edit_ns + EDITOR_IDLE_COMMIT_NS;
    int32_t commit_ms = 0;
    if (now_ns < deadline) {
        commit_ms = i32_from_u64((deadline - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
    }
    return comp_ms >= 0 && comp_ms < commit_ms ? comp_ms : commit_ms;
}
