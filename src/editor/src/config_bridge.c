/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-30
 */
#include "config_bridge.h"

#include "config/config_port.h"
#include "config/format.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "filter.h"
#include "grammar_cmd.h"
#include "keymap.h"
#include "picker.h"
#include "workspace_internal.h"
#include "ws_bus.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/feature.h"
#include "msgbuf.h"
#include "lsp/lsp.h"
#include "term/layout.h"
#include "ui/theme.h"

#include <assert.h>

/**
 * reset keymaps, options, theme, command state, and view layout caches.
 */
[[nodiscard]] static ExecStatus bridge_reset_defaults(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    keymap_destroy(&workspace->keymap);
    TRY(keymap_init_default(&workspace->keymap, workspace->allocator));
    WsOptions previous = workspace->options;
    workspace->options = ws_options_default();
    workspace->options.width_mode_overridden = previous.width_mode_overridden;
    workspace->options.layout.width_mode = previous.layout.width_mode;
    theme_reset_default(workspace->theme);
    ws_reset_command(workspace);
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        View* view = ws_view(workspace, view_id);
        view->cfg = ws_buffer_layout(workspace, ws_buffer_const(workspace, view->buffer));
        layout_cache_invalidate_all(view->cache);
    }
    WsEvent opts_evt = {
        .kind = WS_EVT_OPTIONS_CHANGED,
        .buffer = BUFFER_NULL,
        .view = VIEW_NULL,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &opts_evt);
    WsEvent theme_evt = {
        .kind = WS_EVT_THEME_CHANGED,
        .buffer = BUFFER_NULL,
        .view = VIEW_NULL,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &theme_evt);
    return STATUS_OK;
}

/**
 * load the editor rc file through the ex command engine.
 */
[[nodiscard]] static ExecStatus bridge_load_rc(
    void* context,
    Arena* scratch,
    ByteSlice rc_path,
    bool skip_rc
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return ex_load_rc(workspace, scratch, rc_path, skip_rc);
}

/**
 * return the mutable language configuration store owned by workspace.
 */
[[nodiscard]] static LangConf* bridge_langconf(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return workspace->langconf;
}

/**
 * return the read-only language configuration store owned by workspace.
 */
[[nodiscard]] static const LangConf* bridge_langconf_const(void* context) {
    const Workspace* workspace = reinterpret_cast(const Workspace*, context);
    return workspace->langconf;
}

/**
 * return the grammar registry owned by workspace.
 */
[[nodiscard]] static GrammarRegistry* bridge_grammars(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return workspace->grammars;
}

/**
 * return the LSP client state owned by workspace.
 */
[[nodiscard]] static Lsp* bridge_lsp(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return workspace->lsp;
}

/**
 * apply built-in catalog detection rules onto a grammar entry.
 */
[[nodiscard]] static ExecStatus bridge_apply_spec_rules(
    void* context,
    GrammarId grammar_id,
    const GrammarSpec* spec
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return gcmd_apply_spec(workspace, grammar_id, spec);
}

/**
 * load a custom tree-sitter grammar shared library for name.
 */
[[nodiscard]] static ExecStatus bridge_load_grammar(
    void* context,
    Arena* scratch,
    ByteSlice name,
    ByteSlice path
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ByteSlice args[2] = { name, path };
    return gcmd_grammar(workspace, scratch, args, 2U);
}

/**
 * load custom tree-sitter highlight queries for name.
 */
[[nodiscard]] static ExecStatus bridge_load_highlights(
    void* context,
    Arena* scratch,
    ByteSlice name,
    ByteSlice path
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ByteSlice args[2] = { name, path };
    return gcmd_highlights(workspace, scratch, args, 2U);
}

/**
 * load an installed catalog grammar and its default highlights file.
 */
[[nodiscard]] static ExecStatus bridge_load_installed(
    void* context,
    Arena* scratch,
    const ConfigGrammarSpec* spec
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return gcmd_load_installed(
        workspace, scratch, spec->grammar_id, spec->library_path, spec->query_path, false
    );
}

/**
 * re-run syntax detection across all open buffers.
 */
[[nodiscard]] static ExecStatus bridge_redetect_syntax(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return ws_redetect_syntax(workspace);
}

/**
 * propagate updated language options onto all open buffers and views.
 */
static void bridge_refresh_options(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ws_refresh_language(workspace);
}

/**
 * return true when UI icons are enabled in workspace options.
 */
[[nodiscard]] static bool bridge_icons_enabled(void* context) {
    const Workspace* workspace = reinterpret_cast(const Workspace*, context);
    return workspace->options.ui.icons;
}

/**
 * open a location picker populated with formatted configuration issues.
 */
[[nodiscard]] static ExecStatus bridge_show_errors(
    void* context,
    const ConfigErrorItem* items,
    u32 count
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ByteBuffer* strings = nullptr;
    ByteBuffer* picker_items = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &picker_items);
    }
    for (u32 index = 0U; status == STATUS_OK && index < count; index += 1U) {
        status = picker_list_push(
            strings, picker_items, items[index].label, items[index].path, 0U,
            items[index].byte_offset
        );
    }
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_LOCATIONS, &strings, &picker_items);
    }
    byte_buffer_destroy(picker_items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * post a non-error status line message on workspace.
 */
static void bridge_post_message(void* context, ByteSlice text) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ws_post_message(workspace, text);
}

/**
 * post an error status line message on workspace.
 */
static void bridge_post_error(void* context, ByteSlice text) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ws_post_error(workspace, text);
}

/**
 * return the most recent status message slice stored on workspace.
 */
[[nodiscard]] static ByteSlice bridge_last_message(void* context) {
    const Workspace* workspace = reinterpret_cast(const Workspace*, context);
    return slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
}

/**
 * clear the workspace status line message.
 */
static void bridge_clear_message(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    workspace->msg_log->message_len = 0U;
    workspace->msg_log->message_is_error = false;
}

/**
 * return the mutable format-on-save state machine owned by workspace.
 */
[[nodiscard]] static FormatState* bridge_format_state(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return workspace->fmtsave;
}

/**
 * return the read-only format-on-save state machine owned by workspace.
 */
[[nodiscard]] static const FormatState* bridge_format_state_const(void* context) {
    const Workspace* workspace = reinterpret_cast(const Workspace*, context);
    return workspace->fmtsave;
}

/**
 * populate metadata describing the currently focused buffer.
 */
[[nodiscard]] static bool bridge_focused_buffer(void* context, ConfigBufferInfo* out_info) {
    const Workspace* workspace = reinterpret_cast(const Workspace*, context);
    const BufferSlot* slot = ws_focused_buffer_const(workspace);
    ByteSlice language = slice_empty();
    if (!ws_buffer_language(workspace, slot, &language)) {
        return false;
    }
    *out_info = (ConfigBufferInfo){
        .language = language,
        .buffer_id = ws_focused_view_const(workspace)->buffer.raw,
        .group_open = slot->group_open,
    };
    return true;
}

/**
 * return true when buffer_id refers to a live buffer slot.
 */
[[nodiscard]] static bool bridge_is_buffer_live(void* context, u32 buffer_id) {
    const Workspace* workspace = reinterpret_cast(const Workspace*, context);
    return session_buffer_live(workspace->session, buffer_id);
}

/**
 * return true when an attached LSP server supports document formatting.
 */
[[nodiscard]] static bool bridge_can_lsp_format(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return lfeat_can_format(workspace->lsp);
}

/**
 * request immediate LSP document formatting on the focused buffer.
 */
[[nodiscard]] static ExecStatus bridge_lsp_format(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return lfeat_format(workspace->lsp);
}

/**
 * request tracked LSP document formatting for format-on-save.
 */
[[nodiscard]] static ExecStatus bridge_request_lsp_format(void* context, u64* out_request_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return lfeat_format_request(workspace->lsp, out_request_id);
}

/**
 * cancel an in-flight LSP format-on-save request.
 */
static void bridge_cancel_lsp_format(void* context, u32 buffer_id, u64 request_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    lfeat_format_cancel(workspace->lsp, buffer_id, request_id);
}

/**
 * launch an external formatter command through the filter subsystem.
 */
[[nodiscard]] static ExecStatus bridge_start_formatter(
    void* context,
    ByteSlice command,
    bool* out_started
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return filter_start_format(workspace, command, out_started);
}

/**
 * cancel the active external formatter batch.
 */
static void bridge_cancel_formatter(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    filter_cancel(workspace);
}

/**
 * save buffer_id to disk using workspace persistence rules.
 */
[[nodiscard]] static ExecStatus bridge_save_buffer(
    void* context,
    Arena* scratch,
    u32 buffer_id,
    bool force
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return ws_save_buffer(workspace, (BufferId){ .raw = buffer_id }, scratch, slice_empty(), force);
}

/**
 * report whether a buffer save replaced its file without confirming directory durability.
 *
 * @param context workspace owning the buffer
 * @param buffer_id raw live buffer identifier
 * @return true when directory sync failed after replacement
 */
[[nodiscard]] static bool bridge_durability_unknown(void* context, u32 buffer_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    const BufferSlot* slot = ws_buffer_const(workspace, (BufferId){ .raw = buffer_id });
    return slot != nullptr && buffer_durability_unknown(slot->buf);
}

/**
 * append a failed in-place save's retained recovery path to workspace feedback.
 *
 * @param context workspace owning the saved buffer
 * @param buffer_id raw live buffer identifier
 */
static void bridge_report_recovery(void* context, u32 buffer_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    const BufferSlot* slot = ws_buffer_const(workspace, (BufferId){ .raw = buffer_id });
    if (slot == nullptr) {
        return;
    }
    ByteSlice path = buffer_recovery_path(slot->buf);
    if (path.len == 0) {
        return;
    }
    MsgBuf message = { 0 };
    msgbuf_append(&message, SLICE_LIT("save failed; recovery copy: "));
    msgbuf_append(&message, path);
    msgbuf_publish_error(workspace, &message);
}

/**
 * close the focused split or quit the editor after a deferred :wq save.
 */
[[nodiscard]] static ExecStatus bridge_request_quit(void* context, bool force) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    if (ws_view_count(workspace) > 1U) {
        return ws_close_view(workspace, session_focus(workspace->session));
    }
    static_cast(void, ws_try_quit(workspace, force));
    return STATUS_OK;
}

/**
 * build the concrete Workspace adapter implementing ConfigPort.
 */
[[nodiscard]] ConfigPort config_bridge_port(Workspace* workspace) {
    assert(workspace != nullptr);
    return (ConfigPort){
        .context = workspace,
        .runtime = {
            .state = {
                .reset_defaults = bridge_reset_defaults,
                .load_rc = bridge_load_rc,
                .langconf = bridge_langconf,
                .langconf_const = bridge_langconf_const,
                .grammars = bridge_grammars,
                .lsp = bridge_lsp,
                .refresh_options = bridge_refresh_options,
                .icons_enabled = bridge_icons_enabled,
            },
            .grammar = {
                .apply_spec_rules = bridge_apply_spec_rules,
                .load_grammar = bridge_load_grammar,
                .load_highlights = bridge_load_highlights,
                .load_installed = bridge_load_installed,
                .redetect_syntax = bridge_redetect_syntax,
            },
            .feedback = {
                .show_errors = bridge_show_errors,
                .post_message = bridge_post_message,
                .post_error = bridge_post_error,
                .last_message = bridge_last_message,
                .clear_message = bridge_clear_message,
            },
        },
        .format = {
            .state = bridge_format_state,
            .state_const = bridge_format_state_const,
            .focused_buffer = bridge_focused_buffer,
            .is_buffer_live = bridge_is_buffer_live,
            .can_lsp_format = bridge_can_lsp_format,
            .lsp_format = bridge_lsp_format,
            .request_lsp_format = bridge_request_lsp_format,
            .cancel_lsp_format = bridge_cancel_lsp_format,
            .start_formatter = bridge_start_formatter,
            .cancel_formatter = bridge_cancel_formatter,
            .save_buffer = bridge_save_buffer,
            .durability_unknown = bridge_durability_unknown,
            .report_recovery = bridge_report_recovery,
            .request_quit = bridge_request_quit,
        },
    };
}

/**
 * build a read-only ConfigPort adapter backed by a const Workspace pointer.
 */
[[nodiscard]] ConfigPort config_bridge_port_const(const Workspace* workspace) {
    return config_bridge_port(const_cast(Workspace*, workspace));
}
