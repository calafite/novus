/*
 * author: Walter Linhares
 * created: 2026-10-24
 * modified: 2026-12-30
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
#include "core/fs.h"
#include "core/mem.h"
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
#include "msgbuf.h"
#include "picker.h"
#include "picker_preview.h"
#include "registers.h"
#include "script_bridge.h"
#include "tree.h"
#include "words.h"
#include "grammar/catalog.h"
#include "lsp/host.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "syntax/lex.h"
#include "syntax/language_defaults.h"
#include "syntax/syntax.h"
#include "term/layout.h"
#include "text/width.h"
#include "ui/theme.h"

#include <assert.h>

static constexpr u64 WS_MMAP_THRESHOLD = 256ULL * 1024ULL;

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
[[nodiscard]] static ExecStatus attach_bus_obs(Workspace* workspace) {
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

/**
 * compute the effective layout configuration for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return layout configuration incorporating per-language tab width overrides.
 */
LayoutConfig ws_buffer_layout(const Workspace* workspace, const BufferSlot* slot) {
    assert(workspace != nullptr);
    LayoutConfig layout = workspace->options.layout;
    if (slot->indent.set) {
        layout.tabstop = slot->indent.tab_width;
    }
    return layout;
}

/**
 * use the configured tab width as a space indentation unit.
 *
 * @param slot non-null target buffer slot.
 */
static void set_space_indent(BufferSlot* slot) {
    u32 unit_width = min_u32(slot->indent.tab_width, LANGCONF_UNIT_CAPACITY);
    slot->indent.unit_len = narrow_u8(unit_width);
    core_memset(slot->indent.unit, ' ', unit_width);
}

/**
 * apply language configuration indentation and auto-pair rules onto a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 */
static void apply_lang_opts(Workspace* workspace, BufferSlot* slot) {
    ByteSlice name = slice_empty();
    const LangEntry* entry = nullptr;
    if (ws_buffer_language(workspace, slot, &name)) {
        entry = langconf_find(workspace->langconf, name);
    }
    slot->pairs = (LangPairs){ 0 };
    if (entry != nullptr) {
        slot->pairs = langconf_entry_pairs(entry);
    }
    slot->indent = (LangIndent){ 0 };
    bool explicit_unit = false;
    const BuiltinLanguage* language = language_defaults_find(name);
    if (language != nullptr && language->indent_unit != nullptr) {
        bool valid = langconf_indent_make(
            &slot->indent, language->tab_width, slice_from_cstr(language->indent_unit)
        );
        assert(valid);
        static_cast(void, valid);
    }
    if (entry != nullptr) {
        LangIndent configured = langconf_entry_indent(entry);
        if (configured.set) {
            if (!slot->indent.set) {
                bool valid = langconf_indent_make(&slot->indent, 4U, SLICE_LIT("    "));
                assert(valid);
                static_cast(void, valid);
            }
            if (configured.tab_width_set) {
                slot->indent.tab_width = configured.tab_width;
                slot->indent.tab_width_set = true;
            }
            if (configured.unit_set) {
                slot->indent.expandtab = configured.expandtab;
                slot->indent.unit_len = configured.unit_len;
                core_memcpy(slot->indent.unit, configured.unit, configured.unit_len);
                slot->indent.unit_set = true;
                explicit_unit = true;
            }
        }
    }
    if (slot->indent.set && workspace->options.tabstop_overridden) {
        slot->indent.tab_width = workspace->options.layout.tabstop;
        bool preserve_unit = explicit_unit && workspace->options.tabstop_from_rc;
        if (slot->indent.expandtab && !preserve_unit) {
            set_space_indent(slot);
        }
    }
    if (slot->indent.set && workspace->options.expandtab_overridden) {
        bool was_expandtab = slot->indent.expandtab;
        bool wants_expandtab = workspace->options.expandtab;
        bool tab_unit = slot->indent.unit_len == 1U && slot->indent.unit[0] == '\t';
        bool makefile = slice_eq(name, SLICE_LIT("makefile"));
        bool preserve_unit =
            explicit_unit && tab_unit && makefile && workspace->options.expandtab_from_rc;
        bool convert_to_spaces = !was_expandtab && wants_expandtab && !preserve_unit;
        slot->indent.expandtab = wants_expandtab && !preserve_unit;
        if (was_expandtab && !wants_expandtab) {
            slot->indent.unit_len = 1U;
            slot->indent.unit[0] = '\t';
        } else if (convert_to_spaces) {
            set_space_indent(slot);
        }
    }
    session_sync_tabstop(workspace->session, slot, ws_buffer_layout(workspace, slot).tabstop);
}

/**
 * refresh indentation and auto-pair options across all open buffers from language config.
 *
 * @param workspace non-null workspace handle.
 */
void ws_refresh_language(Workspace* workspace) {
    assert(workspace != nullptr);
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        apply_lang_opts(workspace, ws_slot_mut(workspace, id));
    }
}

/**
 * return whether a buffer slot expands tabs to spaces.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return true when spaces should be inserted for indentation.
 */
bool ws_buffer_expandtab(const Workspace* workspace, const BufferSlot* slot) {
    assert(workspace != nullptr);
    if (slot->indent.set) {
        return slot->indent.expandtab;
    }
    return workspace->options.expandtab;
}

/**
 * return the effective indentation width in columns for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @param tabstop fallback tabstop width when expandtab indentation is not overridden.
 * @return effective indentation width in columns.
 */
u32 ws_indent_width(const Workspace* workspace, const BufferSlot* slot, u32 tabstop) {
    assert(workspace != nullptr);
    static_cast(void, workspace);
    if (slot->indent.set && slot->indent.expandtab) {
        return slot->indent.unit_len;
    }
    return tabstop;
}

/**
 * configure highlighting on a buffer slot using a grammar identifier or built-in lexer.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param grammar grammar identifier to attach, or GRAMMAR_NULL for built-in lexing.
 * @param kind built-in lexer kind used when grammar is GRAMMAR_NULL.
 * @return success status STATUS_OK, or a grammar attach error.
 */
[[nodiscard]] ExecStatus ws_set_language(
    Workspace* workspace,
    BufferSlot* slot,
    GrammarId grammar,
    LexerKind kind
) {
    assert(workspace != nullptr);
    assert(slot != nullptr);
    if (grammar_id_is_null(grammar)) {
        if (grammar_parse_is_active(slot->gparse)) {
            TRY(grammar_parse_attach(slot->gparse, workspace->grammars, GRAMMAR_NULL));
            syntax_cache_reset(slot->syntax);
        }
        if (kind != syntax_cache_kind(slot->syntax)) {
            syntax_cache_set_kind(slot->syntax, kind);
        }
        apply_lang_opts(workspace, slot);
        return STATUS_OK;
    }
    if (!grammar_id_eq(grammar_parse_lang(slot->gparse), grammar)) {
        TRY(grammar_parse_attach(slot->gparse, workspace->grammars, grammar));
    }
    syntax_cache_set_kind(slot->syntax, LEXER_PLAIN);
    apply_lang_opts(workspace, slot);
    return STATUS_OK;
}

/**
 * read up to GRAMMAR_SHEBANG_LINE_MAX bytes from the first line of a buffer.
 *
 * @param buffer non-null buffer to inspect.
 * @param scratch caller-owned buffer of at least GRAMMAR_SHEBANG_LINE_MAX bytes.
 * @return slice covering the first line excluding LF.
 */
static ByteSlice first_line(const Buffer* buffer, u8* scratch) {
    u64 read_len = min_u64(buffer_total_bytes(buffer), GRAMMAR_SHEBANG_LINE_MAX);
    u64 end = 0;
    if (read_len > 0 && buffer_read(buffer, 0, read_len, scratch) == STATUS_OK) {
        while (end < read_len && scratch[end] != '\n') {
            end += 1U;
        }
    }
    return slice_from_parts(scratch, end);
}

/**
 * find an explicit registry rule match before applying built-in fallbacks.
 */
[[nodiscard]] static GrammarId detect_configured_grammar(
    const Workspace* workspace,
    ByteSlice path,
    ByteSlice line
) {
    return grammar_detect_explicit(workspace->grammars, path, line);
}

/**
 * find a loaded grammar that belongs to the detected built-in language.
 *
 * @param workspace active workspace with a grammar registry.
 * @param language detected built-in language row.
 * @param path detected file path.
 * @param line first line, currently unused by grammar lookup.
 * @return the matching loaded grammar or GRAMMAR_NULL.
 */
[[nodiscard]] static GrammarId detect_builtin_grammar(
    const Workspace* workspace,
    const BuiltinLanguage* language,
    ByteSlice path,
    ByteSlice line
) {
    const char* language_name = language->name;
    if (language->grammar != nullptr) {
        language_name = language->grammar;
    }
    GrammarId language_id = grammar_find(workspace->grammars, slice_from_cstr(language_name));
    bool language_declared = !grammar_id_is_null(language_id);
    bool has_extension_rule =
        language_declared && grammar_ext_rule_matches(workspace->grammars, language_id, path);
    bool has_explicit_extensions = false;
    if (language_declared) {
        has_explicit_extensions = grammar_has_ext_rule(workspace->grammars, language_id);
    }
    const BuiltinLanguage* path_language = language_defaults_detect(path, slice_empty());
    const BuiltinLanguage* line_language = language_defaults_detect(path, line);
    bool selected_by_shebang = line_language == language && path_language != language;
    if (has_explicit_extensions) {
        if (!has_extension_rule) {
            return GRAMMAR_NULL;
        }
    }
    bool explicit_shebang_missing =
        grammar_id_is_null(grammar_detect_explicit(workspace->grammars, path, line));
    bool configured_shebang = language_declared && selected_by_shebang;
    if (configured_shebang && explicit_shebang_missing) {
        return GRAMMAR_NULL;
    }
    bool is_typescript = slice_eq(slice_from_cstr(language->name), SLICE_LIT("typescript"));
    bool is_tsx_path = slice_ends_with(path, SLICE_LIT(".tsx"));
    if (is_typescript && is_tsx_path) {
        GrammarId tsx = grammar_find(workspace->grammars, SLICE_LIT("tsx"));
        bool limited = !grammar_id_is_null(tsx) && grammar_has_ext_rule(workspace->grammars, tsx);
        if (limited && !grammar_ext_rule_matches(workspace->grammars, tsx, path)) {
            tsx = GRAMMAR_NULL;
        }
        if (!grammar_id_is_null(tsx) && grammar_lang_is_loaded(workspace->grammars, tsx)) {
            return tsx;
        }
    }
    const char* grammar_name = language->name;
    if (language->grammar != nullptr) {
        grammar_name = language->grammar;
    }
    GrammarId grammar = grammar_find(workspace->grammars, slice_from_cstr(grammar_name));
    bool grammar_has_extension =
        !grammar_id_is_null(grammar) && grammar_has_ext_rule(workspace->grammars, grammar);
    bool grammar_extension_matches = false;
    if (!grammar_id_is_null(grammar)) {
        grammar_extension_matches = grammar_ext_rule_matches(workspace->grammars, grammar, path);
    }
    bool grammar_extension_rejected = grammar_has_extension;
    if (grammar_extension_matches) {
        grammar_extension_rejected = false;
    }
    if (!grammar_id_is_null(grammar) && grammar_extension_rejected) {
        return GRAMMAR_NULL;
    }
    if (!grammar_id_is_null(grammar) && grammar_lang_is_loaded(workspace->grammars, grammar)) {
        return grammar;
    }
    return GRAMMAR_NULL;
}

/**
 * select a loaded grammar when the built-in language matched only by shebang.
 *
 * @param workspace active workspace with a grammar registry.
 * @param language built-in language selected by the first line.
 * @param path detected file path.
 * @param line first line of the file.
 * @return loaded grammar for the shebang language, or GRAMMAR_NULL.
 */
[[nodiscard]] static GrammarId detect_shebang_grammar(
    const Workspace* workspace,
    const BuiltinLanguage* language,
    ByteSlice path,
    ByteSlice line
) {
    const BuiltinLanguage* path_language = language_defaults_detect(path, slice_empty());
    const BuiltinLanguage* line_language = language_defaults_detect(path, line);
    if (path_language == language || line_language != language) {
        return GRAMMAR_NULL;
    }
    GrammarId explicit = grammar_detect_explicit(workspace->grammars, path, line);
    if (!grammar_id_is_null(explicit)) {
        if (grammar_lang_is_loaded(workspace->grammars, explicit)) {
            return explicit;
        }
        return GRAMMAR_NULL;
    }
    const char* grammar_name = language->name;
    if (language->grammar != nullptr) {
        grammar_name = language->grammar;
    }
    GrammarId grammar = grammar_find(workspace->grammars, slice_from_cstr(grammar_name));
    bool limited =
        !grammar_id_is_null(grammar) && grammar_has_ext_rule(workspace->grammars, grammar);
    bool extension_matches = false;
    if (!grammar_id_is_null(grammar)) {
        extension_matches = grammar_ext_rule_matches(workspace->grammars, grammar, path);
    }
    if (limited && !extension_matches) {
        return GRAMMAR_NULL;
    }
    if (grammar_id_is_null(grammar)) {
        return GRAMMAR_NULL;
    }
    if (grammar_has_explicit_rules(workspace->grammars, grammar, GRAMMAR_RULE_SHEBANG)) {
        return GRAMMAR_NULL;
    }
    if (!grammar_id_is_null(grammar) && grammar_lang_is_loaded(workspace->grammars, grammar)) {
        return grammar;
    }
    return GRAMMAR_NULL;
}

[[nodiscard]] static ByteSlice builtin_language_name(const BuiltinLanguage* language);

/**
 * store a language identity in the buffer slot so registry growth cannot invalidate it.
 *
 * @param slot non-null buffer slot owning the language name.
 * @param name language name, at most the grammar name limit.
 */
void ws_set_buffer_language(BufferSlot* slot, ByteSlice name) {
    assert(name.len <= GRAMMAR_NAME_MAX);
    core_memset(slot->language_name, 0, sizeof(slot->language_name));
    if (name.len > 0U) {
        core_memcpy(slot->language_name, name.ptr, name.len);
    }
    slot->language_name_len = narrow_u8(name.len);
}

/**
 * resolve the configuration language name for a buffer slot when known.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot to inspect.
 * @param out_name non-null output receiving the borrowed language name slice.
 * @return true when a language name is resolved, false for plain text.
 */
bool ws_buffer_language(const Workspace* workspace, const BufferSlot* slot, ByteSlice* out_name) {
    assert(workspace != nullptr);
    if (slot->language_name_len > 0U) {
        *out_name = slice_from_parts(slot->language_name, slot->language_name_len);
        return true;
    }
    if (grammar_parse_is_active(slot->gparse)) {
        ByteSlice grammar_name =
            grammar_lang_name(workspace->grammars, grammar_parse_lang(slot->gparse));
        *out_name = grammar_name;
        return true;
    }
    if (syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        *out_name = lexer_name(syntax_cache_kind(slot->syntax));
        return true;
    }
    return false;
}

/**
 * return the stable configuration name for a built-in language record.
 */
[[nodiscard]] static ByteSlice builtin_language_name(const BuiltinLanguage* language) {
    return slice_from_cstr(language->name);
}

/**
 * name the language a file path would be highlighted as.
 *
 * @param workspace non-null workspace handle.
 * @param path file path, which need not exist.
 * @param out_name non-null destination for a borrowed language name.
 * @return true when the path is recognised.
 */
bool ws_path_language(const Workspace* workspace, ByteSlice path, ByteSlice* out_name) {
    assert(workspace != nullptr);
    GrammarId configured = detect_configured_grammar(workspace, path, slice_empty());
    if (!grammar_id_is_null(configured)) {
        *out_name = grammar_lang_name(workspace->grammars, configured);
        return true;
    }
    const BuiltinLanguage* language = language_defaults_detect(path, slice_empty());
    if (language != nullptr) {
        *out_name = builtin_language_name(language);
        return true;
    }
    return false;
}

/**
 * detect and apply either a loaded user grammar or built-in lexer for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param path file path used for detection rules.
 * @return success status STATUS_OK, or a language attach error.
 */
static ExecStatus detect_syntax(Workspace* workspace, BufferSlot* slot, ByteSlice path) {
    u8 head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = first_line(slot->buf, head);
    const BuiltinLanguage* language = language_defaults_detect(path, line);
    GrammarId explicit = grammar_detect_explicit(workspace->grammars, path, line);
    GrammarId declared = grammar_detect_declared(workspace->grammars, path, line);
    GrammarId grammar = GRAMMAR_NULL;
    LexerKind kind = LEXER_PLAIN;
    if (!grammar_id_is_null(explicit)) {
        ws_set_buffer_language(slot, grammar_lang_name(workspace->grammars, explicit));
        ByteSlice explicit_name = grammar_lang_name(workspace->grammars, explicit);
        bool is_typescript = slice_eq(explicit_name, SLICE_LIT("typescript"));
        bool is_tsx_path = slice_ends_with(path, SLICE_LIT(".tsx"));
        if (is_typescript && is_tsx_path) {
            GrammarId tsx = grammar_find(workspace->grammars, SLICE_LIT("tsx"));
            bool limited =
                !grammar_id_is_null(tsx) && grammar_has_ext_rule(workspace->grammars, tsx);
            bool matches = !grammar_id_is_null(tsx);
            if (matches && limited) {
                matches = grammar_ext_rule_matches(workspace->grammars, tsx, path);
            }
            if (matches && grammar_lang_is_loaded(workspace->grammars, tsx)) {
                grammar = tsx;
            }
        }
        if (grammar_id_is_null(grammar) && grammar_lang_is_loaded(workspace->grammars, explicit)) {
            grammar = explicit;
        }
        if (grammar_id_is_null(grammar)) {
            const BuiltinLanguage* explicit_language = language_defaults_find(explicit_name);
            if (explicit_language == nullptr) {
                explicit_language =
                    language_defaults_find(grammar_lang_name(workspace->grammars, explicit));
            }
            if (explicit_language != nullptr) {
                kind = explicit_language->lexer;
            } else if (language != nullptr) {
                kind = language->lexer;
            }
        }
    } else if (language != nullptr) {
        ws_set_buffer_language(slot, builtin_language_name(language));
        kind = language->lexer;
        grammar = detect_builtin_grammar(workspace, language, path, line);
        if (grammar_id_is_null(grammar)) {
            grammar = detect_shebang_grammar(workspace, language, path, line);
        }
    } else if (!grammar_id_is_null(declared)) {
        ws_set_buffer_language(slot, grammar_lang_name(workspace->grammars, declared));
        if (grammar_lang_is_loaded(workspace->grammars, declared)) {
            grammar = declared;
        }
    } else {
        grammar = grammar_detect(workspace->grammars, path, line);
        if (!grammar_id_is_null(grammar)) {
            ws_set_buffer_language(slot, grammar_lang_name(workspace->grammars, grammar));
        } else {
            kind = syntax_detect(slot->buf, path);
            ByteSlice name = slice_empty();
            if (kind != LEXER_PLAIN) {
                name = lexer_name(kind);
            }
            ws_set_buffer_language(slot, name);
        }
    }
    return ws_set_language(workspace, slot, grammar, kind);
}

/**
 * clear a stale missing-grammar hint once the focused buffer gains an active grammar.
 *
 * @param workspace non-null workspace handle.
 */
static void clear_grammar_hint(Workspace* workspace) {
    MsgLog* log = workspace->msg_log;
    if (log->message_len == 0 || view_id_is_null(session_focus(workspace->session))) {
        return;
    }
    ByteSlice message = slice_from_parts(log->message, log->message_len);
    if (!slice_starts_with(message, SLICE_LIT("no grammar for "))) {
        return;
    }
    if (grammar_parse_is_active(ws_focused_buffer_const(workspace)->gparse)) {
        log->message_len = 0;
        log->message_is_error = false;
    }
}

/**
 * re-run language detection on every buffer without an explicit syntax override.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or a grammar or LSP sync error.
 */
[[nodiscard]] ExecStatus ws_redetect_syntax(Workspace* workspace) {
    assert(workspace != nullptr);
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        BufferSlot* slot = ws_slot_mut(workspace, id);
        if (slot->syntax_overridden) {
            continue;
        }
        TRY(detect_syntax(workspace, slot, buffer_file_path(slot->buf)));
        TRY(lsp_sync_buffer(workspace->lsp, id.raw));
    }
    clear_grammar_hint(workspace);
    return STATUS_OK;
}

/**
 * cancel buffer-scoped background tasks, detach observers, and destroy a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier to destroy.
 */
static void slot_destroy(Workspace* workspace, BufferId id) {
    if (buffer_id_eq(workspace->msg_log->messages_buffer, id)) {
        workspace->msg_log->messages_buffer = BUFFER_NULL;
    }
    job_cancel_buffer(workspace, id);
    filter_cancel_buffer(workspace, id);
    lsp_detach_buffer(workspace->lsp, id.raw);
    jumps_forget(session_jumps(workspace->session), id.raw);
    session_free_slot(workspace->session, id);
}

/**
 * lazily allocate a byte buffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success status STATUS_OK, or an out-of-memory error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * resolve a target file path to its canonical path, falling back to the raw input path.
 *
 * @param allocator allocator used for temporary and destination buffers.
 * @param scratch scratch arena for filesystem resolution.
 * @param path file path to resolve.
 * @param out_path non-null byte buffer handle receiving the resolved path.
 * @return success status STATUS_OK, or an out-of-memory error.
 */
static ExecStatus resolve_path(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    ByteBuffer** out_path
) {
    ByteBuffer* resolved = nullptr;
    ExecStatus status = byte_buffer_create(allocator, 0, &resolved);
    if (status == STATUS_OK) {
        status = fs_resolve_path(scratch, path, resolved);
    }
    ByteSlice source = path;
    if (status == STATUS_OK) {
        source = byte_buffer_slice(resolved);
    }
    status = ensure_buf(out_path, allocator);
    if (status == STATUS_OK) {
        byte_buffer_clear(*out_path);
        status = byte_buffer_append(*out_path, source);
    }
    byte_buffer_destroy(resolved);
    return status;
}

/**
 * create a new unnamed empty scratch buffer with attached observers.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_new_scratch(Workspace* workspace, BufferId* out_id) {
    assert(workspace != nullptr);
    assert(out_id != nullptr);
    BufferId id = BUFFER_NULL;
    TRY(session_alloc_slot(workspace->session, &id));
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ExecStatus status = buffer_create_empty(workspace->allocator, &slot->buf);
    if (status != STATUS_OK) {
        session_free_slot(workspace->session, id);
        return status;
    }
    status = session_attach_obs(slot, workspace->grammars);
    if (status != STATUS_OK) {
        slot_destroy(workspace, id);
        return status;
    }
    if (workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        status = buffer_cap_undo(slot->buf, workspace->options.undo_limit);
        if (status != STATUS_OK) {
            slot_destroy(workspace, id);
            return status;
        }
    }
    *out_id = id;
    ws_sync_tabline(workspace);
    WsEvent opened = {
        .kind = WS_EVT_BUF_OPENED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &opened);
    return STATUS_OK;
}

/**
 * return the count of live buffers in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open buffers.
 */
u32 ws_buffer_count(const Workspace* workspace) {
    assert(workspace != nullptr);
    return session_buffer_count(workspace->session);
}

/**
 * walk live buffer identifiers in slot order.
 *
 * @param workspace non-null workspace handle.
 * @param after previous buffer identifier, or BUFFER_NULL for the first live buffer.
 * @return next live buffer identifier, or BUFFER_NULL at the end.
 */
BufferId ws_next_buffer(const Workspace* workspace, BufferId after) {
    assert(workspace != nullptr);
    return session_next_buffer(workspace->session, after);
}

/**
 * cycle forward or backward through live buffers, wrapping around ends.
 *
 * @param workspace non-null workspace handle.
 * @param from starting buffer identifier.
 * @param forward true to move forward, false to move backward.
 * @return next buffer identifier in cycle order.
 */
BufferId ws_buffer_cycle(const Workspace* workspace, BufferId from, bool forward) {
    assert(workspace != nullptr);
    return session_buffer_cycle(workspace->session, from, forward);
}

/**
 * find a live buffer matching a resolved real path.
 *
 * @param workspace non-null workspace handle.
 * @param real_path symlink-resolved absolute path to match.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
BufferId ws_find_path(const Workspace* workspace, ByteSlice real_path) {
    assert(workspace != nullptr);
    return session_find_path(workspace->session, real_path);
}

/**
 * report whether a buffer has unsaved edits or format changes.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return true when the buffer is dirty.
 */
bool ws_buffer_dirty(const Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    return session_buffer_dirty(workspace->session, id);
}

/**
 * report whether the focused view's buffer is dirty.
 *
 * @param workspace non-null workspace handle.
 * @return true when the focused buffer is dirty.
 */
bool ws_focused_dirty(const Workspace* workspace) {
    return ws_buffer_dirty(workspace, ws_focused_view_const(workspace)->buffer);
}

/**
 * count how many live buffers are currently dirty.
 *
 * @param workspace non-null workspace handle.
 * @return total number of dirty buffers.
 */
u32 ws_dirty_count(const Workspace* workspace) {
    u32 dirty = 0;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        if (ws_buffer_dirty(workspace, id)) {
            dirty += 1U;
        }
    }
    return dirty;
}

/**
 * publish an informational hint when a known catalog grammar is missing for path.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot opened from path.
 * @param path file path used for catalog matching.
 */
static void hint_missing_grammar(Workspace* workspace, const BufferSlot* slot, ByteSlice path) {
    if (!grammar_supported() || grammar_parse_is_active(slot->gparse)) {
        return;
    }
    if (syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        return;
    }
    u8 head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = first_line(slot->buf, head);
    GrammarId explicit = grammar_detect_explicit(workspace->grammars, path, line);
    if (!grammar_id_is_null(explicit)) {
        return;
    }
    const BuiltinLanguage* language = language_defaults_detect(path, line);
    const GrammarSpec* spec = nullptr;
    if (language != nullptr && language->grammar != nullptr) {
        spec = grammar_catalog_find(slice_from_cstr(language->grammar));
    } else if (language == nullptr) {
        spec = grammar_catalog_match(path, line);
    }
    if (spec == nullptr) {
        return;
    }
    ByteSlice name = slice_from_cstr(spec->name);
    GrammarId grammar = grammar_find(workspace->grammars, name);
    if (!grammar_id_is_null(grammar) && grammar_lang_is_loaded(workspace->grammars, grammar)) {
        return;
    }
    GrammarId declared = grammar_detect_declared(workspace->grammars, path, line);
    if (!grammar_id_is_null(declared) && grammar_lang_is_loaded(workspace->grammars, declared)) {
        return;
    }
    MsgBuf text = { 0 };
    msgbuf_append(&text, SLICE_LIT("no grammar for "));
    msgbuf_append(&text, name);
    msgbuf_append(&text, SLICE_LIT("; run :grammar-install "));
    msgbuf_append(&text, name);
    msgbuf_publish(workspace, &text);
}

/**
 * populate a freshly allocated buffer slot from disk, attach observers, and sync LSP.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path non-empty file path slice.
 * @param real destination pointer owning the resolved path buffer, consumed on success.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
static ExecStatus load_new_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    ByteBuffer** real,
    BufferId* out_id
) {
    BufferId id = BUFFER_NULL;
    TRY(session_alloc_slot(workspace->session, &id));
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ExecStatus status =
        buffer_open_file(workspace->allocator, scratch, path, WS_MMAP_THRESHOLD, &slot->buf);
    if (status != STATUS_OK) {
        session_free_slot(workspace->session, id);
        return status;
    }
    status = session_attach_obs(slot, workspace->grammars);
    if (status == STATUS_OK && workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        status = buffer_cap_undo(slot->buf, workspace->options.undo_limit);
    }
    if (status != STATUS_OK) {
        slot_destroy(workspace, id);
        return status;
    }
    byte_buffer_destroy(slot->real_path);
    slot->real_path = *real;
    *real = nullptr;
    status = detect_syntax(workspace, slot, path);
    if (status == STATUS_OK) {
        status = lsp_sync_buffer(workspace->lsp, id.raw);
    }
    if (status != STATUS_OK) {
        slot_destroy(workspace, id);
        return status;
    }
    *out_id = id;
    return STATUS_OK;
}

/**
 * open a file into a buffer, reusing an existing buffer with the same real path.
 *
 * attaches buffer observers for syntax caching and grammar parsing after creation.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path non-empty file path slice.
 * @param out_id non-null output receiving the opened or reused buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_open_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    BufferId* out_id
) {
    assert(workspace != nullptr);
    assert(out_id != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* real = nullptr;
    ExecStatus status = resolve_path(workspace->allocator, scratch, path, &real);
    if (status != STATUS_OK) {
        byte_buffer_destroy(real);
        return status;
    }
    BufferId found = ws_find_path(workspace, byte_buffer_slice(real));
    if (!buffer_id_is_null(found)) {
        byte_buffer_destroy(real);
        *out_id = found;
        return STATUS_OK;
    }
    BufferId id = BUFFER_NULL;
    status = load_new_file(workspace, scratch, path, &real, &id);
    byte_buffer_destroy(real);
    if (status != STATUS_OK) {
        return status;
    }
    hint_missing_grammar(workspace, ws_slot_ref(workspace, id), path);
    *out_id = id;
    ws_sync_tabline(workspace);
    WsEvent opened = {
        .kind = WS_EVT_BUF_OPENED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = byte_buffer_slice(ws_slot_ref(workspace, id)->real_path),
    };
    ws_bus_emit(workspace->bus, &opened);
    return STATUS_OK;
}

/**
 * save a buffer to disk, optionally renaming it to override_path.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param override_path non-empty destination path to rename on save, or empty to save in place.
 * @param force true to overwrite despite external disk conflicts.
 * @return success status STATUS_OK, STATUS_ERR_CONFLICT on disk conflict without force, or an
 * error.
 */
[[nodiscard]] ExecStatus ws_save_buffer(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice override_path,
    bool force
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    bool was_dirty = ws_buffer_dirty(workspace, id);
    u64 identity = slot->identity;
    ByteSlice path = buffer_file_path(slot->buf);
    if (override_path.len > 0) {
        path = override_path;
    }
    ByteSlice event_path = slice_empty();
    TRY(arena_copy_slice(scratch, path, &event_path));
    TRY(buffer_save(slot->buf, scratch, override_path, force));
    WsEvent saved = {
        .kind = WS_EVT_BUF_SAVED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = event_path,
    };
    ws_bus_emit(workspace->bus, &saved);
    if (!session_buffer_live(workspace->session, id.raw)) {
        return STATUS_OK;
    }
    slot = ws_slot_mut(workspace, id);
    if (slot->identity != identity) {
        return STATUS_OK;
    }
    if (was_dirty && !ws_buffer_dirty(workspace, id)) {
        WsEvent dirty_evt = {
            .kind = WS_EVT_DIRTY_CHANGED,
            .buffer = id,
            .view = VIEW_NULL,
            .path = event_path,
        };
        ws_bus_emit(workspace->bus, &dirty_evt);
        if (!session_buffer_live(workspace->session, id.raw)) {
            return STATUS_OK;
        }
        slot = ws_slot_mut(workspace, id);
        if (slot->identity != identity) {
            return STATUS_OK;
        }
    }
    if (override_path.len == 0) {
        lsp_on_saved(workspace->lsp, id.raw);
        return STATUS_OK;
    }
    lsp_detach_buffer(workspace->lsp, id.raw);
    if (!slot->syntax_overridden) {
        TRY(detect_syntax(workspace, slot, override_path));
    }
    TRY(resolve_path(workspace->allocator, scratch, override_path, &slot->real_path));
    return lsp_sync_buffer(workspace->lsp, id.raw);
}

/**
 * open a fresh replacement buffer handle from disk for reload.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path file path copy residing in scratch.
 * @param out_buf non-null output receiving the reloaded buffer handle.
 * @param out_real non-null output receiving the resolved real path.
 * @return success status STATUS_OK, or a file or allocation error.
 */
static ExecStatus open_reload_buf(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    Buffer** out_buf,
    ByteBuffer** out_real
) {
    Buffer* next = nullptr;
    TRY(buffer_open_file(workspace->allocator, scratch, path, WS_MMAP_THRESHOLD, &next));
    if (workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        ExecStatus status = buffer_cap_undo(next, workspace->options.undo_limit);
        if (status != STATUS_OK) {
            buffer_destroy(next);
            return status;
        }
    }
    ExecStatus status = resolve_path(workspace->allocator, scratch, path, out_real);
    if (status != STATUS_OK) {
        byte_buffer_destroy(*out_real);
        *out_real = nullptr;
        buffer_destroy(next);
        return status;
    }
    *out_buf = next;
    return STATUS_OK;
}

/**
 * release an unattached replacement buffer and its parser state.
 *
 * @param replacement replacement slot whose resources are owned by the caller.
 */
static void reload_discard(BufferSlot* replacement) {
    session_detach_obs(replacement);
    syntax_cache_destroy(replacement->syntax);
    grammar_parse_destroy(replacement->gparse);
    byte_buffer_destroy(replacement->real_path);
    buffer_destroy(replacement->buf);
    *replacement = (BufferSlot){ 0 };
}

/**
 * prepare replacement contents, language state, and observers before publication.
 *
 * @param workspace active workspace.
 * @param identity stable identity copied from the live buffer.
 * @param scratch scratch arena for disk path resolution.
 * @param path file path to reopen.
 * @param replacement receives owned resources on success.
 * @return success or an error while the live buffer remains untouched.
 */
[[nodiscard]] static ExecStatus reload_prepare(
    Workspace* workspace,
    u64 identity,
    Arena* scratch,
    ByteSlice path,
    BufferSlot* replacement
) {
    *replacement = (BufferSlot){ .identity = identity };
    ExecStatus status =
        open_reload_buf(workspace, scratch, path, &replacement->buf, &replacement->real_path);
    if (status == STATUS_OK) {
        status = syntax_cache_create(workspace->allocator, LEXER_PLAIN, &replacement->syntax);
    }
    if (status == STATUS_OK) {
        status = grammar_parse_create(workspace->allocator, &replacement->gparse);
    }
    if (status == STATUS_OK) {
        status = detect_syntax(workspace, replacement, path);
    }
    if (status == STATUS_OK) {
        status = session_attach_obs(replacement, workspace->grammars);
    }
    if (status != STATUS_OK) {
        reload_discard(replacement);
    }
    return status;
}

/**
 * publish prepared resources into the live slot and destroy its old state.
 *
 * @param slot live buffer slot receiving the prepared state.
 * @param replacement prepared resources transferred into the live slot.
 */
static void reload_publish(BufferSlot* slot, BufferSlot* replacement) {
    session_detach_obs(slot);
    buffer_destroy(slot->buf);
    byte_buffer_destroy(slot->real_path);
    syntax_cache_destroy(slot->syntax);
    grammar_parse_destroy(slot->gparse);
    slot->buf = replacement->buf;
    slot->real_path = replacement->real_path;
    slot->syntax = replacement->syntax;
    slot->gparse = replacement->gparse;
    slot->syntax_obs = replacement->syntax_obs;
    slot->grammar_obs = replacement->grammar_obs;
    slot->syntax_attached = replacement->syntax_attached;
    slot->grammar_attached = replacement->grammar_attached;
    ws_set_buffer_language(
        slot, slice_from_parts(replacement->language_name, replacement->language_name_len)
    );
    slot->indent = replacement->indent;
    slot->pairs = replacement->pairs;
    replacement->buf = nullptr;
    replacement->real_path = nullptr;
    replacement->syntax = nullptr;
    replacement->gparse = nullptr;
    replacement->syntax_attached = false;
    replacement->grammar_attached = false;
}

/**
 * reload a buffer's contents from disk and reattach observers to the new buffer handle.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param force true to reload even when the buffer has unsaved changes.
 * @return success status STATUS_OK, STATUS_ERR_BUSY when dirty without force, or an error status.
 */
[[nodiscard]] ExecStatus ws_reload_buffer(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    bool force
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    assert(!slot->group_open);
    if (buffer_file_path(slot->buf).len == 0) {
        return STATUS_ERR_INVALID;
    }
    if (!force && ws_buffer_dirty(workspace, id)) {
        return STATUS_ERR_BUSY;
    }
    bool was_dirty = ws_buffer_dirty(workspace, id);
    ByteSlice path_copy = slice_empty();
    TRY(arena_copy_slice(scratch, buffer_file_path(slot->buf), &path_copy));
    BufferSlot replacement = { 0 };
    TRY(reload_prepare(workspace, slot->identity, scratch, path_copy, &replacement));
    const ExecStatus identity_status = session_refresh_identity(workspace->session, id);
    if (identity_status != STATUS_OK) {
        reload_discard(&replacement);
        return identity_status;
    }
    job_cancel_buffer(workspace, id);
    filter_cancel_buffer(workspace, id);
    lsp_detach_buffer(workspace->lsp, id.raw);
    reload_publish(slot, &replacement);
    slot->syntax_overridden = false;
    picker_preview_clear(workspace->picker.preview);
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            TRY(ws_bind_buffer(workspace, view_id, id));
        }
    }
    WsEvent reloaded = {
        .kind = WS_EVT_BUF_RELOADED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = byte_buffer_slice(slot->real_path),
    };
    ws_bus_emit(workspace->bus, &reloaded);
    if (was_dirty && !ws_buffer_dirty(workspace, id)) {
        WsEvent dirty_evt = {
            .kind = WS_EVT_DIRTY_CHANGED,
            .buffer = id,
            .view = VIEW_NULL,
            .path = byte_buffer_slice(slot->real_path),
        };
        ws_bus_emit(workspace->bus, &dirty_evt);
    }
    return lsp_sync_buffer(workspace->lsp, id.raw);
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
 * switch a view to show another buffer with a fresh selection at byte zero.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier.
 * @param buffer live buffer identifier to display.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_bind_buffer(Workspace* workspace, ViewId view, BufferId buffer) {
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
        WsEvent focus_evt = {
            .kind = WS_EVT_FOCUS_CHANGED,
            .buffer = buffer,
            .view = view,
            .path = slice_empty(),
        };
        ws_bus_emit(workspace->bus, &focus_evt);
    } else {
        slot->git_fresh = false;
        gsign_slot_mark_stale(&slot->signs);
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
    TRY(ws_bind_buffer(workspace, view, buffer));
    if (buffer_id_eq(previous, buffer) || !pristine_scratch(workspace, previous)) {
        return STATUS_OK;
    }
    return ws_close_buffer(workspace, previous, false);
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
        TRY(detect_syntax(workspace, slot, new_path));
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
    ExecStatus status = resolve_path(workspace->allocator, scratch, new_path, &real);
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
 * close a buffer, switching views to another buffer or a fresh scratch buffer.
 *
 * detaches buffer observers before destroying the buffer or its highlighting state.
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
    BufferId replacement = ws_buffer_cycle(workspace, id, true);
    if (buffer_id_eq(replacement, id)) {
        TRY(ws_new_scratch(workspace, &replacement));
    }
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            TRY(ws_bind_buffer(workspace, view_id, replacement));
        }
    }
    WsEvent closed = {
        .kind = WS_EVT_BUF_CLOSED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = byte_buffer_slice(ws_slot_ref(workspace, id)->real_path),
    };
    ws_bus_emit(workspace->bus, &closed);
    slot_destroy(workspace, id);
    ws_sync_tabline(workspace);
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
    TRY(lsp_on_changes(workspace->lsp, buffer.raw, changes));
    TRY(words_on_changes(&slot->words, slot->buf, changes));
    jumps_map(session_jumps(workspace->session), buffer.raw, changes);
    lsp_ui_close_hover(workspace->lspui);
    if (workspace->comp.open && workspace->comp.buffer == buffer.raw) {
        workspace->comp.line_start =
            change_map_pos(changes, workspace->comp.line_start, ASSOC_BEFORE);
    }
    TRY(job_remap_changes(workspace, buffer, changes));
    TRY(filter_remap_changes(workspace, buffer, changes));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        View* view = ws_view(workspace, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        TRY(remap_one(workspace, view, changes));
    }
    return STATUS_OK;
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
    TRY(lsp_on_steps(workspace->lsp, buffer.raw, steps, count));
    TRY(words_on_steps(&slot->words, slot->buf, steps, count));
    jumps_map_steps(
        session_jumps(workspace->session), buffer.raw, buffer_undo_tree(slot->buf), steps, count
    );
    comp_close_popups(workspace);
    TRY(job_remap_steps(workspace, buffer, steps, count));
    TRY(filter_remap_steps(workspace, buffer, steps, count));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        View* view = ws_view(workspace, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        TRY(remap_one_steps(workspace, view, steps, count));
    }
    return STATUS_OK;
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
    TRY(attach_bus_obs(workspace));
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
