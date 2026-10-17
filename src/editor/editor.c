#include "editor/editor.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/command.h"
#include "editor/edit_ops.h"
#include "editor/insert.h"
#include "editor/keymap.h"
#include "editor/registers.h"
#include "editor/theme.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t EDITOR_MMAP_THRESHOLD = 256ULL * 1024ULL;
constexpr uint32_t MAX_SCALAR = 0x10FFFFU;
constexpr uint64_t NS_PER_MS = 1000000ULL;

typedef struct {
    Arena* frame;
    uint32_t key;
    bool quit_was;
    bool save_was;
} Dispatch;

void editor_set_message(Editor* ed, const char* text) {
    ByteSlice src = slice_from_cstr(text);
    uint64_t len = min_u64(src.len, (uint64_t)EDITOR_MESSAGE_CAP);
    core_memcpy(ed->message, src.ptr, len);
    ed->message_len = u16_from_u64(len);
}

bool editor_is_dirty(const Editor* ed) {
    assert(ed != nullptr);
    if (ed->group_open && change_set_count(&ed->buf.open_changes) > 0) {
        return true;
    }
    return !undo_id_eq(ed->buf.undo.current, ed->buf.saved_undo_id);
}

ByteSlice editor_output(const Editor* ed) {
    return slice_from_parts(ed->output.data, ed->output.len);
}

void editor_clear_output(Editor* ed) {
    ed->output.len = 0;
}

MotionCtx editor_motion_ctx(const Editor* ed) {
    return (MotionCtx){
        .buf = &ed->buf,
        .tabstop = ed->cfg.tabstop,
        .width_mode = ed->cfg.width_mode,
    };
}

uint16_t editor_view_rows(const Editor* ed) {
    return ed->rows > 0 ? u16_from_u32((uint32_t)ed->rows - 1U) : 0U;
}

ViewRect editor_view_rect(const Editor* ed) {
    return (ViewRect){
        .x = 0,
        .y = 0,
        .w = ed->cols > 0 ? ed->cols : 1U,
        .h = editor_view_rows(ed) > 0 ? editor_view_rows(ed) : 1U,
    };
}

LayoutEnv editor_layout_env(Editor* ed) {
    return layout_env_make(&ed->cache, &ed->buf, &ed->cfg, editor_view_rect(ed));
}

[[nodiscard]] ExecStatus editor_open(
    Editor* ed,
    Arena* scratch,
    ByteSlice path,
    uint16_t rows,
    uint16_t cols
) {
    assert(ed != nullptr);
    *ed = (Editor){ .rows = rows, .cols = cols, .expandtab = true };
    ExecStatus st = path.len == 0
        ? buffer_init_empty(&ed->buf)
        : buffer_open_file(&ed->buf, scratch, path, EDITOR_MMAP_THRESHOLD);
    if (st != STATUS_OK) {
        return st;
    }
    sel_set_init(&ed->sel);
    goal_cols_init(&ed->goals);
    reg_init(&ed->regs);
    layout_cache_init(&ed->cache);
    heap_buf_init(&ed->undo_steps);
    heap_buf_init(&ed->output);
    change_set_init(&ed->changes);
    ed->cfg = layout_config_default();
    ed->theme = theme_default();
    ed->reg = REG_DEFAULT;
    st = keymap_init_default(&ed->keymap);
    if (st == STATUS_OK) {
        st = sel_set_push(&ed->sel, sel_point(0));
    }
    if (st == STATUS_OK) {
        st = sel_collapse_to_cursor(&ed->buf, &ed->sel);
    }
    if (st == STATUS_OK) {
        st = ed_reset_goals(ed);
    }
    if (st != STATUS_OK) {
        editor_destroy(ed);
    }
    return st;
}

void editor_destroy(Editor* ed) {
    assert(ed != nullptr);
    change_set_destroy(&ed->changes);
    heap_buf_destroy(&ed->output);
    heap_buf_destroy(&ed->undo_steps);
    layout_cache_destroy(&ed->cache);
    keymap_destroy(&ed->keymap);
    reg_destroy(&ed->regs);
    goal_cols_destroy(&ed->goals);
    sel_set_destroy(&ed->sel);
    buffer_destroy(&ed->buf);
}

void editor_resize(Editor* ed, uint16_t rows, uint16_t cols) {
    assert(ed != nullptr);
    ed->rows = rows;
    ed->cols = cols;
    layout_cache_invalidate_all(&ed->cache);
}

void editor_set_width_mode(Editor* ed, WidthMode mode) {
    assert(ed != nullptr);
    ed->cfg.width_mode = mode;
    layout_cache_invalidate_all(&ed->cache);
}

static void toggle_wrap(Editor* ed) {
    ed->cfg.wrap = !ed->cfg.wrap;
    ed->anchor.top_visual_row = 0;
    ed->anchor.horiz_col = 0;
    layout_cache_invalidate_all(&ed->cache);
}

static void reset_command_state(Editor* ed) {
    ed->count = 0;
    ed->reg = REG_DEFAULT;
    ed->reg_char = 0;
    ed->pending = PENDING_NONE;
    ed->pending_len = 0;
}

static void set_pending(Editor* ed, PendingKind kind, uint32_t key) {
    uint8_t bytes[4];
    uint8_t len = utf8_encode(key, bytes);
    if ((uint32_t)ed->pending_len + len <= EDITOR_PENDING_CAP) {
        core_memcpy(ed->pending_keys + ed->pending_len, bytes, len);
        ed->pending_len = u8_from_u32((uint32_t)ed->pending_len + len);
    }
    ed->pending = kind;
}

static void report_save(Editor* ed, ExecStatus st, bool forced) {
    switch (st) {
    case STATUS_OK:
        editor_set_message(ed, "saved");
        break;
    case STATUS_ERR_CONFLICT:
        editor_set_message(ed, "file changed on disk: Ctrl-S again to overwrite");
        ed->save_armed = !forced;
        break;
    case STATUS_ERR_INVALID:
        editor_set_message(ed, "save failed: no usable file name");
        break;
    case STATUS_ERR_NOT_FOUND:
        editor_set_message(ed, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        editor_set_message(ed, "save failed: out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        editor_set_message(ed, "save failed: I/O error");
        break;
    }
}

static ExecStatus action_save(Editor* ed, const Dispatch* d) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    st = buffer_save(&ed->buf, d->frame, slice_empty(), d->save_was);
    report_save(ed, st, d->save_was);
    return STATUS_OK;
}

static ExecStatus action_quit(Editor* ed, const Dispatch* d) {
    ExecStatus st = ins_commit(ed);
    if (st != STATUS_OK) {
        return st;
    }
    if (!editor_is_dirty(ed) || d->quit_was) {
        ed->quit_requested = true;
        return STATUS_OK;
    }
    ed->quit_armed = true;
    editor_set_message(ed, "unsaved changes: Ctrl-Q again to quit");
    return STATUS_OK;
}

static ExecStatus action_motion(Editor* ed, MotionKind kind) {
    if (ed->mode == MODE_INSERT) {
        return ins_move(ed, kind);
    }
    return cmd_motion(ed, kind, ed->count, slice_empty());
}

static ExecStatus action_page(Editor* ed, bool down) {
    uint64_t rows = max_u64(editor_view_rows(ed), 1U);
    uint64_t steps = rows * max_u32(ed->count, 1U);
    uint32_t count = u32_from_u64(min_u64(steps, EDITOR_COUNT_MAX));
    return cmd_motion(ed, down ? MOTION_DOWN : MOTION_UP, count, slice_empty());
}

static ExecStatus action_escape(Editor* ed) {
    switch (ed->mode) {
    case MODE_INSERT:
        return ins_escape(ed);
    case MODE_SELECT:
        ed->mode = MODE_NORMAL;
        return STATUS_OK;
    case MODE_NORMAL:
        return STATUS_OK;
    }
    return STATUS_OK;
}

static ExecStatus run_action(Editor* ed, Action action, const Dispatch* d) {
    switch (action) {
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
        set_pending(ed, PENDING_FIND_NEXT, d->key);
        return STATUS_OK;
    case ACT_TILL_NEXT:
        set_pending(ed, PENDING_TILL_NEXT, d->key);
        return STATUS_OK;
    case ACT_FIND_PREV:
        set_pending(ed, PENDING_FIND_PREV, d->key);
        return STATUS_OK;
    case ACT_TILL_PREV:
        set_pending(ed, PENDING_TILL_PREV, d->key);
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
        return cmd_visual_rows(ed, true, ed->count);
    case ACT_VISUAL_UP:
        return cmd_visual_rows(ed, false, ed->count);
    case ACT_SELECT_ALL:
        return cmd_select_all(ed);
    case ACT_COLLAPSE:
        return cmd_collapse(ed);
    case ACT_KEEP_PRIMARY:
        return cmd_keep_primary(ed);
    case ACT_FLIP:
        return cmd_flip(ed);
    case ACT_COPY_DOWN:
        return cmd_copy_lines(ed, true, ed->count);
    case ACT_COPY_UP:
        return cmd_copy_lines(ed, false, ed->count);
    case ACT_MATCH_BRACKET:
        return cmd_match_bracket(ed);
    case ACT_TEXTOBJ_INSIDE:
        set_pending(ed, PENDING_TEXTOBJ_INSIDE, d->key);
        return STATUS_OK;
    case ACT_TEXTOBJ_AROUND:
        set_pending(ed, PENDING_TEXTOBJ_AROUND, d->key);
        return STATUS_OK;
    case ACT_SURROUND_ADD:
        set_pending(ed, PENDING_SURROUND_ADD, d->key);
        return STATUS_OK;
    case ACT_SURROUND_DELETE:
        set_pending(ed, PENDING_SURROUND_DELETE, d->key);
        return STATUS_OK;
    case ACT_SURROUND_REPLACE:
        set_pending(ed, PENDING_SURROUND_REPLACE_FROM, d->key);
        return STATUS_OK;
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
        return cmd_history(ed, false, ed->count);
    case ACT_REDO:
        return cmd_history(ed, true, ed->count);
    case ACT_REPLACE:
        set_pending(ed, PENDING_REPLACE, d->key);
        return STATUS_OK;
    case ACT_INDENT:
        return cmd_indent(ed, false, ed->count, d->frame);
    case ACT_DEDENT:
        return cmd_indent(ed, true, ed->count, d->frame);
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
        ed->mode = ed->mode == MODE_SELECT ? MODE_NORMAL : MODE_SELECT;
        return STATUS_OK;
    case ACT_ESCAPE:
        return action_escape(ed);
    case ACT_PREFIX_GOTO:
        set_pending(ed, PENDING_GOTO, d->key);
        return STATUS_OK;
    case ACT_PREFIX_MATCH:
        set_pending(ed, PENDING_MATCH, d->key);
        return STATUS_OK;
    case ACT_SELECT_REGISTER:
        set_pending(ed, PENDING_REGISTER, d->key);
        return STATUS_OK;
    case ACT_INSERT_NEWLINE:
        return ins_text(ed, slice_from_cstr("\n"));
    case ACT_INSERT_TAB:
        return ins_tab(ed, d->frame);
    case ACT_DELETE_BACKWARD:
        return ins_delete(ed, true);
    case ACT_DELETE_FORWARD:
        return ins_delete(ed, false);
    case ACT_SAVE:
        return action_save(ed, d);
    case ACT_QUIT:
        return action_quit(ed, d);
    case ACT_TOGGLE_WRAP:
        toggle_wrap(ed);
        return STATUS_OK;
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

static ExecStatus insert_key(Editor* ed, const KeyChord* chord, Dispatch* d) {
    Action action = keymap_lookup(&ed->keymap, KEYMAP_INSERT, *chord);
    if (action != ACT_NONE) {
        return run_action(ed, action, d);
    }
    if (!is_text_key(chord) || !is_scalar_text(chord->codepoint)) {
        return STATUS_OK;
    }
    uint8_t bytes[4];
    uint8_t len = utf8_encode(chord->codepoint, bytes);
    return ins_text(ed, slice_from_parts(bytes, len));
}

static ExecStatus base_key(Editor* ed, const KeyChord* chord, Dispatch* d) {
    if (is_text_key(chord) && chord->codepoint >= '0' && chord->codepoint <= '9'
        && (chord->codepoint != '0' || ed->count > 0)) {
        uint32_t next = ed->count * 10U + (chord->codepoint - '0');
        ed->count = min_u32(next, EDITOR_COUNT_MAX);
        return STATUS_OK;
    }
    Action action = keymap_lookup(&ed->keymap, KEYMAP_NORMAL, *chord);
    d->key = chord->codepoint;
    ExecStatus st = run_action(ed, action, d);
    if (ed->pending == PENDING_NONE) {
        reset_command_state(ed);
    }
    return st;
}

static ExecStatus prefix_key(Editor* ed, KeymapId map, const KeyChord* chord, Dispatch* d) {
    Action action = keymap_lookup(&ed->keymap, map, *chord);
    ed->pending = PENDING_NONE;
    d->key = chord->codepoint;
    ExecStatus st = run_action(ed, action, d);
    if (ed->pending == PENDING_NONE) {
        reset_command_state(ed);
    }
    return st;
}

static ExecStatus register_key(Editor* ed, const KeyChord* chord) {
    RegId id = REG_DEFAULT;
    ed->pending = PENDING_NONE;
    if (!is_text_key(chord) || !reg_from_char(chord->codepoint, &id)) {
        editor_set_message(ed, "invalid register");
        reset_command_state(ed);
        return STATUS_OK;
    }
    ed->reg = id;
    ed->reg_char = u8_from_u32(chord->codepoint);
    ed->pending_len = 0;
    return STATUS_OK;
}

static bool take_char(Editor* ed, const KeyChord* chord, uint32_t* out) {
    ed->pending = PENDING_NONE;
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

static ExecStatus char_key(Editor* ed, const KeyChord* chord, Dispatch* d) {
    PendingKind kind = ed->pending;
    uint32_t cp = 0;
    if (!take_char(ed, chord, &cp)) {
        reset_command_state(ed);
        return STATUS_OK;
    }
    uint8_t bytes[4];
    ByteSlice target = slice_from_parts(bytes, utf8_encode(cp, bytes));
    ExecStatus st = STATUS_OK;
    uint32_t count = ed->count;
    switch (kind) {
    case PENDING_FIND_NEXT:
        st = cmd_motion(ed, MOTION_FIND_NEXT, count, target);
        break;
    case PENDING_TILL_NEXT:
        st = cmd_motion(ed, MOTION_TILL_NEXT, count, target);
        break;
    case PENDING_FIND_PREV:
        st = cmd_motion(ed, MOTION_FIND_PREV, count, target);
        break;
    case PENDING_TILL_PREV:
        st = cmd_motion(ed, MOTION_TILL_PREV, count, target);
        break;
    case PENDING_REPLACE:
        st = cmd_replace(ed, target, d->frame);
        break;
    case PENDING_TEXTOBJ_INSIDE:
        st = cmd_textobj(ed, cp, false, count);
        break;
    case PENDING_TEXTOBJ_AROUND:
        st = cmd_textobj(ed, cp, true, count);
        break;
    case PENDING_SURROUND_ADD:
        st = cmd_surround_add(ed, cp);
        break;
    case PENDING_SURROUND_DELETE:
        st = cmd_surround_delete(ed, cp);
        break;
    case PENDING_SURROUND_REPLACE_FROM:
        ed->surround_from = cp;
        set_pending(ed, PENDING_SURROUND_REPLACE_TO, cp);
        return STATUS_OK;
    case PENDING_SURROUND_REPLACE_TO:
        st = cmd_surround_replace(ed, ed->surround_from, cp);
        break;
    case PENDING_NONE:
    case PENDING_GOTO:
    case PENDING_MATCH:
    case PENDING_REGISTER:
        break;
    }
    reset_command_state(ed);
    return st;
}

static ExecStatus pending_key(Editor* ed, const KeyChord* chord, Dispatch* d) {
    if (chord->code == KEY_ESC) {
        reset_command_state(ed);
        return STATUS_OK;
    }
    switch (ed->pending) {
    case PENDING_NONE:
        return STATUS_OK;
    case PENDING_GOTO:
        return prefix_key(ed, KEYMAP_GOTO, chord, d);
    case PENDING_MATCH:
        return prefix_key(ed, KEYMAP_MATCH, chord, d);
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

static ExecStatus handle_key(Editor* ed, const InputEvent* ev, Arena* frame) {
    Dispatch d = {
        .frame = frame,
        .key = 0,
        .quit_was = ed->quit_armed,
        .save_was = ed->save_armed,
    };
    ed->quit_armed = false;
    ed->save_armed = false;
    ed->message_len = 0;
    KeyChord chord = keymap_chord_from_event(ev);
    if (ed->mode == MODE_INSERT) {
        return insert_key(ed, &chord, &d);
    }
    if (ed->pending != PENDING_NONE) {
        return pending_key(ed, &chord, &d);
    }
    return base_key(ed, &chord, &d);
}

[[nodiscard]] ExecStatus editor_handle_event(
    Editor* ed,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame
) {
    assert(ed != nullptr);
    assert(ev != nullptr);
    assert(frame != nullptr);
    switch (ev->kind) {
    case INPUT_EVENT_KEY:
        ed->last_edit_ns = now_ns;
        return handle_key(ed, ev, frame);
    case INPUT_EVENT_PASTE_CHUNK:
        if (ed->mode != MODE_INSERT) {
            editor_set_message(ed, "paste ignored outside insert mode");
            return STATUS_OK;
        }
        ed->last_edit_ns = now_ns;
        return ins_text(ed, ev->data);
    case INPUT_EVENT_PASTE_START:
    case INPUT_EVENT_PASTE_END:
    case INPUT_EVENT_KITTY_CAPS:
    case INPUT_EVENT_DA1:
    case INPUT_EVENT_DEC_MODE_REPORT:
    case INPUT_EVENT_CURSOR_POS:
    case INPUT_EVENT_OSC52_CLIPBOARD:
        return STATUS_OK;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus editor_tick(Editor* ed, uint64_t now_ns) {
    assert(ed != nullptr);
    if (ed->mode != MODE_INSERT || !ed->group_open) {
        return STATUS_OK;
    }
    if (now_ns < ed->last_edit_ns || now_ns - ed->last_edit_ns < EDITOR_IDLE_COMMIT_NS) {
        return STATUS_OK;
    }
    return ed_group_commit(ed);
}

int32_t editor_idle_timeout_ms(const Editor* ed, uint64_t now_ns) {
    assert(ed != nullptr);
    if (ed->mode != MODE_INSERT || !ed->group_open) {
        return -1;
    }
    uint64_t deadline = ed->last_edit_ns + EDITOR_IDLE_COMMIT_NS;
    if (now_ns >= deadline) {
        return 0;
    }
    return i32_from_u64((deadline - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
}
