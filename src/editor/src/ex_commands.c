/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
 */
#include "ex_internal.h"

#include "cmd_registry.h"

#include "buffer/buffer.h"
#include "config/config.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "config_bridge.h"
#include "feedback.h"
#include "grammar_cmd.h"
#include "grammar_install.h"
#include "keyhelp.h"
#include "keymap.h"
#include "lsp_cmd.h"
#include "msgbuf.h"
#include "picker.h"
#include "toggle_comment.h"
#include "tree.h"
#include "workspace_internal.h"
#include "ws_bus.h"
#include "grammar/catalog.h"
#include "ui/theme.h"

typedef struct {
    const char* name;
    const char* alias;
    u8 min_args;
    u8 max_args;
    u8 flags;
    FilterKind filter_kind;
    const char* usage;
    CmdHandler run;
    ExArgKind complete;
} ExCommandSpec;

/**
 * map save error status codes to user-facing statusline error messages.
 *
 * @param workspace active editor workspace.
 * @param status status returned by buffer save.
 */
static void report_save_error(Workspace* workspace, ExecStatus status) {
    switch (status) {
    case STATUS_OK:
        break;
    case STATUS_ERR_CONFLICT:
        ws_set_error(workspace, "file changed on disk: use :w! to overwrite");
        break;
    case STATUS_ERR_INVALID:
        ws_set_error(workspace, "not a regular file");
        break;
    case STATUS_ERR_UNSUPPORTED:
        ws_set_error(workspace, "safe file publication is unsupported");
        break;
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(workspace, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        ws_set_error(workspace, "out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        ws_set_error(workspace, "save failed: I/O error");
        break;
    }
}

/**
 * report a retained recovery copy after an in-place save fails.
 *
 * @param workspace active workspace
 * @param buffer buffer whose recovery path may be populated
 */
static void report_recovery_copy(Workspace* workspace, const Buffer* buffer) {
    ByteSlice path = buffer_recovery_path(buffer);
    if (path.len == 0) {
        return;
    }
    MsgBuf message = { 0 };
    msgbuf_append(
        &message, slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len)
    );
    msgbuf_append(&message, SLICE_LIT("; recovery copy: "));
    msgbuf_append(&message, path);
    msgbuf_publish_error(workspace, &message);
}

/** report the save failure and its recovery copy, when present. */
void ex_report_save_error(Workspace* workspace, const Buffer* buffer, ExecStatus status) {
    report_save_error(workspace, status);
    if (status != STATUS_OK) {
        report_recovery_copy(workspace, buffer);
    }
}

/**
 * verify that saving to path does not collide with another open buffer.
 *
 * @param context command context providing workspace and scratch arena.
 * @param current_id buffer being saved.
 * @param path destination path requested by the user.
 * @return success when safe, or STATUS_ERR_CONFLICT if another buffer owns the file.
 */
static ExecStatus check_write_collision(
    const ExCmdCtx* context,
    BufferId current_id,
    ByteSlice path
) {
    ByteBuffer* real = nullptr;
    TRY(byte_buffer_create(context->workspace->allocator, 0, &real));
    ExecStatus status = fs_resolve_path(context->scratch, path, real);
    ByteSlice key = path;
    if (status == STATUS_OK) {
        key = byte_buffer_slice(real);
    }
    BufferId other = ws_find_path(context->workspace, key);
    byte_buffer_destroy(real);
    if (!buffer_id_is_null(other) && !buffer_id_eq(other, current_id)) {
        ws_set_error(context->workspace, "file already open in another buffer");
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_OK;
}

/**
 * write the focused buffer to its current path or an explicit destination path.
 *
 * @param context command context providing workspace, scratch arena, and parsed command.
 * @param then_quit true when invoked from :wq or :x so deferred config writes can quit later.
 * @param out_deferred destination set to true when the write is deferred asynchronously.
 * @return success on success or deferral, or a save or validation error.
 */
static ExecStatus write_focused(const ExCmdCtx* context, bool then_quit, bool* out_deferred) {
    *out_deferred = false;
    Workspace* workspace = context->workspace;
    const ExCommand* command = context->command;
    BufferId current_id = ws_focused_view_const(workspace)->buffer;
    bool has_path = command->arg_count == 1U;
    ByteSlice path = slice_empty();
    if (has_path) {
        path = command->args[0];
    }
    if (!has_path) {
        if (buffer_file_path(ws_buffer_const(workspace, current_id)->buf).len == 0) {
            ws_set_error(workspace, "no file name");
            return STATUS_ERR_INVALID;
        }
        bool deferred = false;
        ExecStatus cfg_status =
            config_write(config_bridge_port(workspace), command->bang, then_quit, &deferred);
        if (cfg_status != STATUS_OK || deferred) {
            *out_deferred = deferred;
            return cfg_status;
        }
    }
    if (has_path) {
        if (path.len == 0) {
            ws_set_error(workspace, "no file name");
            return STATUS_ERR_INVALID;
        }
        TRY(check_write_collision(context, current_id, path));
    }
    u64 identity = ws_buffer_const(workspace, current_id)->identity;
    ExecStatus status =
        ws_save_buffer(workspace, current_id, context->scratch, path, command->bang);
    if (!session_buffer_live(workspace->session, current_id.raw)) {
        return status;
    }
    if (ws_buffer_const(workspace, current_id)->identity != identity) {
        return status;
    }
    ex_report_save_error(workspace, ws_buffer_const(workspace, current_id)->buf, status);
    if (status == STATUS_OK) {
        const Buffer* buffer = ws_buffer_const(workspace, current_id)->buf;
        const char* verb = "written";
        if (buffer_durability_unknown(buffer)) {
            ws_set_message(workspace, "file replaced; may not survive a power loss");
            return STATUS_OK;
        }
        feedback_file(workspace, current_id, verb);
    }
    return status;
}

/**
 * save every dirty buffer that already has a file path.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used during saves.
 * @param bang true to overwrite externally modified files.
 * @return success when all dirty buffers save cleanly, or the first save error.
 */
[[nodiscard]] ExecStatus ex_write_all_hook(
    Workspace* workspace,
    Arena* scratch,
    bool bang,
    bool* out_warning,
    const ExSaveInjection* injection
) {
    *out_warning = false;
    bool durability_unknown = false;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        bool dirty = ws_buffer_dirty(workspace, id);
        bool named = buffer_file_path(slot->buf).len > 0;
        if (dirty && named) {
            u64 identity = slot->identity;
            ExecStatus status = STATUS_OK;
            if (injection != nullptr) {
                status = injection->hook(injection->context, workspace, id, scratch, bang);
            } else {
                status = ws_save_buffer(workspace, id, scratch, slice_empty(), bang);
            }
            if (!session_buffer_live(workspace->session, id.raw)) {
                if (status != STATUS_OK) {
                    return status;
                }
                continue;
            }
            slot = ws_buffer_const(workspace, id);
            if (slot->identity != identity) {
                if (status != STATUS_OK) {
                    return status;
                }
                continue;
            }
            if (status != STATUS_OK) {
                if (durability_unknown) {
                    ws_set_message(workspace, "files replaced; may not survive a power loss");
                }
                report_save_error(workspace, status);
                report_recovery_copy(workspace, slot->buf);
                return status;
            }
            durability_unknown = durability_unknown || buffer_durability_unknown(slot->buf);
        }
    }
    if (durability_unknown) {
        ws_set_message(workspace, "files replaced; may not survive a power loss");
    } else {
        ws_set_message(workspace, "all saved");
    }
    *out_warning = durability_unknown;
    return STATUS_OK;
}

/** save all dirty named buffers through the normal workspace operation. */
static ExecStatus write_all(Workspace* workspace, Arena* scratch, bool bang, bool* warning) {
    return ex_write_all_hook(workspace, scratch, bang, warning, nullptr);
}

/**
 * report a newly opened buffer or an empty named file using the statusline.
 *
 * @param workspace active editor workspace.
 * @param id buffer identifier that was opened.
 */
static void report_opened(Workspace* workspace, BufferId id) {
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    if (buffer_has_stat(buffer)) {
        feedback_file(workspace, id, "opened");
        return;
    }
    MsgBuf message = { 0 };
    msgbuf_append(&message, SLICE_LIT("\""));
    msgbuf_append(&message, buffer_file_path(buffer));
    msgbuf_append(&message, SLICE_LIT("\" [New]"));
    msgbuf_publish(workspace, &message);
}

/**
 * match a numeric buffer identifier or one-based buffer ordinal.
 *
 * @param workspace active editor workspace.
 * @param target numeric buffer specifier.
 * @param out_id destination receiving the matched buffer id.
 * @return true when a live buffer matched target.
 */
static bool find_buffer_number(Workspace* workspace, ByteSlice target, BufferId* out_id) {
    u64 number = 0;
    if (!ex_parse_u64(target, &number) || number == 0) {
        return false;
    }
    if (number > UINT32_MAX) {
        return false;
    }
    u32 raw_id = narrow_u32(number);
    if (session_buffer_live(workspace->session, raw_id)) {
        *out_id = (BufferId){ .raw = raw_id };
        return true;
    }
    u64 ordinal = 1U;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        if (ordinal == number) {
            *out_id = id;
            return true;
        }
        ordinal += 1U;
    }
    return false;
}

/**
 * match a buffer by exact path, resolved real path, or unique basename/substring.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena for path resolution.
 * @param target user-supplied buffer path or fragment.
 * @param out_id destination receiving the resolved buffer id.
 * @return success, STATUS_ERR_CONFLICT for ambiguity, or STATUS_ERR_NOT_FOUND.
 */
static ExecStatus find_buffer_path(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice target,
    BufferId* out_id
) {
    ByteBuffer* real = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &real));
    bool have_real = fs_resolve_path(scratch, target, real) == STATUS_OK;
    ByteSlice resolved = slice_empty();
    if (have_real) {
        resolved = byte_buffer_slice(real);
    }
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice file_path = buffer_file_path(slot->buf);
        ByteSlice real_path = byte_buffer_slice(slot->real_path);
        bool match_file = file_path.len > 0 && slice_eq(file_path, target);
        bool match_real = real_path.len > 0 && slice_eq(real_path, target);
        bool match_resolved = have_real && real_path.len > 0;
        if (match_resolved) {
            match_resolved = slice_eq(real_path, resolved);
        }
        bool matched = match_file || match_real;
        if (matched || match_resolved) {
            byte_buffer_destroy(real);
            *out_id = id;
            return STATUS_OK;
        }
    }
    byte_buffer_destroy(real);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * resolve a buffer target by matching basename or substring uniqueness.
 *
 * @param workspace active editor workspace.
 * @param target user-supplied basename or substring fragment.
 * @param basename_only true to compare only path basenames.
 * @param out_id destination receiving the unique match.
 * @return success, STATUS_ERR_CONFLICT for multiple matches, or STATUS_ERR_NOT_FOUND.
 */
static ExecStatus find_buffer_fuzzy(
    Workspace* workspace,
    ByteSlice target,
    bool basename_only,
    BufferId* out_id
) {
    BufferId match = BUFFER_NULL;
    u32 matches = 0;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice file_path = buffer_file_path(slot->buf);
        ByteSlice real_path = byte_buffer_slice(slot->real_path);
        bool hit = false;
        if (basename_only) {
            hit = file_path.len > 0 && slice_eq(ex_path_base(file_path), target);
        } else {
            ByteSlice haystack = real_path;
            if (file_path.len > 0) {
                haystack = file_path;
            }
            hit = haystack.len > 0 && ex_slice_contains(haystack, target);
        }
        if (hit) {
            match = id;
            matches += 1U;
        }
    }
    if (matches == 1U) {
        *out_id = match;
        return STATUS_OK;
    }
    if (matches > 1U) {
        ws_set_error(workspace, "ambiguous buffer match");
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_NOT_FOUND;
}

/**
 * resolve a buffer target using id, exact path, basename, then substring matching.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena for path resolution.
 * @param target user-supplied buffer target slice.
 * @param out_id destination receiving the resolved buffer id.
 * @return success, STATUS_ERR_CONFLICT, or STATUS_ERR_NOT_FOUND.
 */
static ExecStatus resolve_buffer(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice target,
    BufferId* out_id
) {
    if (target.len == 0) {
        ws_set_error(workspace, "buffer not found");
        return STATUS_ERR_NOT_FOUND;
    }
    if (find_buffer_number(workspace, target, out_id)) {
        return STATUS_OK;
    }
    if (find_buffer_path(workspace, scratch, target, out_id) == STATUS_OK) {
        return STATUS_OK;
    }
    ExecStatus status = find_buffer_fuzzy(workspace, target, true, out_id);
    if (status != STATUS_ERR_NOT_FOUND) {
        return status;
    }
    status = find_buffer_fuzzy(workspace, target, false, out_id);
    if (status != STATUS_ERR_NOT_FOUND) {
        return status;
    }
    ws_set_error(workspace, "buffer not found");
    return STATUS_ERR_NOT_FOUND;
}

/**
 * handle :e and :edit by reloading the focused buffer or opening a file path.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or a reload or open error.
 */
static ExecStatus cmd_edit(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    const ExCommand* command = context->command;
    if (command->arg_count == 0) {
        BufferId current_id = ws_focused_view_const(workspace)->buffer;
        ExecStatus status =
            ws_reload_buffer(workspace, current_id, context->scratch, command->bang);
        if (status == STATUS_ERR_INVALID) {
            ws_set_error(workspace, "no file name");
        } else if (status == STATUS_ERR_BUSY) {
            ws_set_error(workspace, "unsaved changes: use :e! to reload");
        } else if (status == STATUS_ERR_NOT_FOUND) {
            ws_set_error(workspace, "file not found");
        } else if (status != STATUS_OK) {
            ws_set_error(workspace, "reload failed");
        } else {
            feedback_file(workspace, current_id, "reloaded");
        }
        return status;
    }
    if (command->args[0].len == 0) {
        ws_set_error(workspace, "invalid file name");
        return STATUS_ERR_INVALID;
    }
    BufferId id = BUFFER_NULL;
    ExecStatus status = ws_open_file(workspace, context->scratch, command->args[0], &id);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_INVALID) {
            ws_set_error(workspace, "not a regular file");
        } else {
            ws_set_error(workspace, "open failed");
        }
        return status;
    }
    status = ws_show_opened(workspace, session_focus(workspace->session), id);
    if (status == STATUS_OK && workspace->msg_log->message_len == 0) {
        report_opened(workspace, id);
    }
    return status;
}

/**
 * serialize recorded message history entries into a heap buffer.
 *
 * @param workspace active editor workspace.
 * @param text destination buffer receiving newline-delimited message history.
 * @return success on success, or STATUS_ERR_OOM.
 */
static ExecStatus format_messages(const Workspace* workspace, ByteBuffer* text) {
    for (u32 index = 0; index < workspace->msg_log->history_count; index += 1U) {
        u32 slot_index = (workspace->msg_log->history_head + index) % EDITOR_MSG_HISTORY_CAP;
        const MsgHistoryEntry* entry = &workspace->msg_log->history[slot_index];
        if (entry->is_error) {
            TRY(byte_buffer_append(text, SLICE_LIT("error: ")));
        }
        if (entry->len > 0) {
            TRY(byte_buffer_append(text, slice_from_parts(entry->text, entry->len)));
        }
        TRY(byte_buffer_append(text, SLICE_LIT("\n")));
    }
    return STATUS_OK;
}

/**
 * open or refresh the scratch buffer showing recent workspace messages.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or an allocation or buffer edit error.
 */
static ExecStatus cmd_messages(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    if (workspace->msg_log->history_count == 0) {
        ws_set_message(workspace, "no messages");
        return STATUS_OK;
    }
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &text));
    ExecStatus status = format_messages(workspace, text);
    BufferId id = workspace->msg_log->messages_buffer;
    bool need_new = buffer_id_is_null(id) || !session_buffer_live(workspace->session, id.raw);
    if (status == STATUS_OK && need_new) {
        status = ws_new_scratch(workspace, &id);
        if (status == STATUS_OK) {
            workspace->msg_log->messages_buffer = id;
        }
    }
    if (status == STATUS_OK) {
        BufferSlot* slot = ws_buffer(workspace, id);
        u64 old_len = buffer_total_bytes(slot->buf);
        BufferApplySpec spec = {
            .delete_length = old_len,
            .text = byte_buffer_slice(text),
        };
        status = buffer_apply_edit(slot->buf, spec, nullptr);
        if (status == STATUS_OK) {
            buffer_mark_saved(slot->buf);
        }
    }
    byte_buffer_destroy(text);
    if (status != STATUS_OK) {
        return status;
    }
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        bool same_buf = buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id);
        if (!view_id_eq(view_id, session_focus(workspace->session)) && same_buf) {
            TRY(ws_bind_buffer(workspace, view_id, id));
        }
    }
    return ws_show_opened(workspace, session_focus(workspace->session), id);
}

/**
 * open the interactive keybinding help overlay.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from keyhelp_open.
 */
static ExecStatus cmd_keyhelp(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return keyhelp_open(context->workspace);
}

/**
 * configure language matching rules via the grammar command module.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from gcmd_language.
 */
static ExecStatus cmd_language(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return gcmd_language(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * list all registered languages in the workspace.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from gcmd_languages.
 */
static ExecStatus cmd_languages(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return gcmd_languages(context->workspace);
}

/**
 * manage tree-sitter grammars via the grammar command module.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from gcmd_grammar.
 */
static ExecStatus cmd_grammar(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return gcmd_grammar(
        context->workspace, context->scratch, context->command->args, context->command->arg_count
    );
}

/**
 * install tree-sitter grammars from the builtin catalog.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from ginst_command.
 */
static ExecStatus cmd_grammar_install(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return ginst_command(
        context->workspace, context->scratch, context->command->args, context->command->arg_count
    );
}

/**
 * inspect or reload tree-sitter highlight queries.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from gcmd_highlights.
 */
static ExecStatus cmd_highlights(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return gcmd_highlights(
        context->workspace, context->scratch, context->command->args, context->command->arg_count
    );
}

/**
 * configure or inspect LSP server definitions.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from lcmd_lsp.
 */
static ExecStatus cmd_lsp(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return lcmd_lsp(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * configure root markers for an LSP server.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from lcmd_lsp_root.
 */
static ExecStatus cmd_lsp_root(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return lcmd_lsp_root(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * restart one or all active LSP servers.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from lcmd_restart.
 */
static ExecStatus cmd_lsp_restart(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return lcmd_restart(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * stop one or all active LSP servers.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from lcmd_stop.
 */
static ExecStatus cmd_lsp_stop(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return lcmd_stop(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * display status information for active LSP servers.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from lcmd_info.
 */
static ExecStatus cmd_lsp_info(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return lcmd_info(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * toggle line comments across the active selection.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from toggle_comment.
 */
static ExecStatus cmd_toggle_comment(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return toggle_comment(context->workspace);
}

/**
 * format the focused buffer using the configured formatter.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from config_format.
 */
static ExecStatus cmd_format(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return config_format(config_bridge_port(context->workspace));
}

/**
 * reload user configuration files into the workspace.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from config_reload.
 */
static ExecStatus cmd_config_reload(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return config_reload(config_bridge_port(context->workspace), context->scratch);
}

/**
 * open the recorded configuration error diagnostics view.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from config_show_errors.
 */
static ExecStatus cmd_config_errors(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return config_show_errors(config_bridge_port(context->workspace), context->scratch);
}

/**
 * create a new unnamed scratch buffer and focus it in the active view.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or an allocation error.
 */
static ExecStatus cmd_enew(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    BufferId id = BUFFER_NULL;
    TRY(ws_new_scratch(context->workspace, &id));
    return ws_bind_buffer(context->workspace, session_focus(context->workspace->session), id);
}

/**
 * handle :w and :write for the focused buffer.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from write_focused.
 */
static ExecStatus cmd_write(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    bool deferred = false;
    return write_focused(context, false, &deferred);
}

/**
 * handle :wa and :wall by saving all dirty named buffers.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from write_all.
 */
static ExecStatus cmd_write_all(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    bool warning = false;
    return write_all(context->workspace, context->scratch, context->command->bang, &warning);
}

/**
 * handle :q and :quit for the focused view or workspace.
 * @param user_data unused callback data; @param context active command context.
 * @return status from closing the focused view or workspace.
 */
static ExecStatus cmd_quit(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    ViewId view = session_focus(context->workspace->session);
    return ws_quit_view(context->workspace, view, context->command->bang);
}

/**
 * handle :qa and :qall by requesting full workspace exit.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on exit, or STATUS_ERR_BUSY when unsaved changes exist.
 */
static ExecStatus cmd_quit_all(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    if (!ws_try_quit(context->workspace, context->command->bang)) {
        ws_set_error(context->workspace, "unsaved changes: use :qa! to quit");
        return STATUS_ERR_BUSY;
    }
    return STATUS_OK;
}

/**
 * write the original buffer, then close its view unless saving was deferred.
 *
 * @param user_data unused callback data.
 * @param context active command context.
 * @return status from writing or closing the original view.
 */
static ExecStatus cmd_write_quit(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    ViewId original_view = session_focus(workspace->session);
    BufferId original_buffer = ws_view_const(workspace, original_view)->buffer;
    u64 identity = ws_buffer_const(workspace, original_buffer)->identity;
    bool deferred = false;
    ExecStatus status = write_focused(context, true, &deferred);
    if (status != STATUS_OK || deferred) {
        return status;
    }
    if (!session_buffer_live(workspace->session, original_buffer.raw)) {
        return STATUS_OK;
    }
    const BufferSlot* saved_slot = ws_buffer_const(workspace, original_buffer);
    if (saved_slot->identity != identity) {
        return STATUS_OK;
    }
    if (buffer_durability_unknown(saved_slot->buf)) {
        return STATUS_OK;
    }
    if (!session_view_live(workspace->session, original_view.raw)) {
        return STATUS_OK;
    }
    const View* target_view = ws_view_const(workspace, original_view);
    if (!buffer_id_eq(target_view->buffer, original_buffer)) {
        return STATUS_OK;
    }
    return ws_quit_view(workspace, original_view, context->command->bang);
}

/**
 * handle :wqa and :xa by saving all named dirty buffers then quitting.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on exit, or a save or unsaved-changes error.
 */
static ExecStatus cmd_write_quit_all(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    bool warning = false;
    TRY(write_all(context->workspace, context->scratch, context->command->bang, &warning));
    if (warning) {
        return STATUS_OK;
    }
    if (!ws_try_quit(context->workspace, context->command->bang)) {
        ws_set_error(context->workspace, "unsaved changes: use :wqa! to quit");
        return STATUS_ERR_BUSY;
    }
    return STATUS_OK;
}

/**
 * handle :b and :buffer by switching the focused view to the resolved buffer.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or a buffer lookup error.
 */
static ExecStatus cmd_buffer(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    if (context->command->arg_count == 0) {
        return STATUS_OK;
    }
    BufferId target = BUFFER_NULL;
    TRY(resolve_buffer(context->workspace, context->scratch, context->command->args[0], &target));
    return ws_bind_buffer(context->workspace, session_focus(context->workspace->session), target);
}

/**
 * handle :bn and :bnext by cycling forward through open buffers.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from ws_bind_buffer.
 */
static ExecStatus cmd_bnext(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    BufferId current = ws_focused_view_const(context->workspace)->buffer;
    BufferId next = ws_buffer_cycle(context->workspace, current, true);
    return ws_bind_buffer(context->workspace, session_focus(context->workspace->session), next);
}

/**
 * handle :bp and :bprev by cycling backward through open buffers.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from ws_bind_buffer.
 */
static ExecStatus cmd_bprev(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    BufferId current = ws_focused_view_const(context->workspace)->buffer;
    BufferId prev = ws_buffer_cycle(context->workspace, current, false);
    return ws_bind_buffer(context->workspace, session_focus(context->workspace->session), prev);
}

/**
 * handle :bd and :bdelete by closing the focused or targeted buffer.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or a lookup or dirty-buffer error.
 */
static ExecStatus cmd_bdelete(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    BufferId target = ws_focused_view_const(workspace)->buffer;
    if (context->command->arg_count == 1U) {
        TRY(resolve_buffer(workspace, context->scratch, context->command->args[0], &target));
    }
    ExecStatus status = ws_close_buffer(workspace, target, context->command->bang);
    if (status == STATUS_ERR_BUSY) {
        ws_set_error(workspace, "unsaved changes: use :bd! to force");
    }
    return status;
}

/**
 * open a vertical or horizontal split showing either the current buffer or a file.
 *
 * @param context active command context.
 * @param vertical true for a vertical split, false for horizontal.
 * @return success on success, or an open or split error.
 */
static ExecStatus open_split(const ExCmdCtx* context, bool vertical) {
    Workspace* workspace = context->workspace;
    BufferId target = BUFFER_NULL;
    if (context->command->arg_count == 1U) {
        ByteSlice path = context->command->args[0];
        if (path.len == 0) {
            ws_set_error(workspace, "invalid file name");
            return STATUS_ERR_INVALID;
        }
        ExecStatus status = ws_open_file(workspace, context->scratch, path, &target);
        if (status != STATUS_OK) {
            if (status == STATUS_ERR_INVALID) {
                ws_set_error(workspace, "not a regular file");
            } else {
                ws_set_error(workspace, "open failed");
            }
            return status;
        }
    }
    SplitKind direction = SPLIT_HORIZONTAL;
    if (vertical) {
        direction = SPLIT_VERTICAL;
    }
    return ws_split(workspace, session_focus(workspace->session), direction, target, nullptr);
}

/**
 * handle :vs and :vsplit commands.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from open_split.
 */
static ExecStatus cmd_vsplit(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return open_split(context, true);
}

/**
 * handle :sp and :split commands.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from open_split.
 */
static ExecStatus cmd_split(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return open_split(context, false);
}

/**
 * close every split except the currently focused view.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from ws_only.
 */
static ExecStatus cmd_only(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return ws_only(context->workspace, session_focus(context->workspace->session));
}

/**
 * delegate :set option updates to the declarative option module.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from ex_option_set.
 */
static ExecStatus cmd_set(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return ex_option_set(context->workspace, context->command->args, context->command->arg_count);
}

/**
 * bind a key sequence to an action or ex command string.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or a parse or lookup error.
 */
static ExecStatus cmd_map(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    const ByteSlice* args = context->command->args;
    KeymapId base_map = KEYMAP_NORMAL;
    if (!keymap_id_from_name(args[0], &base_map)) {
        ws_set_error(workspace, "unknown keymap mode");
        return STATUS_ERR_INVALID;
    }
    KeymapId target_map = KEYMAP_NORMAL;
    KeyChord chord = { 0 };
    if (!keymap_parse_lhs(base_map, args[1], &target_map, &chord)) {
        ws_set_error(workspace, "invalid key binding");
        return STATUS_ERR_INVALID;
    }
    if (args[2].len > 0 && args[2].ptr[0] == ':') {
        return keymap_bind_command(&workspace->keymap, target_map, chord, args[2]);
    }
    Action action = ACT_NONE;
    if (!keymap_action_from_name(args[2], &action)) {
        ws_set_error(workspace, "unknown action");
        return STATUS_ERR_INVALID;
    }
    return keymap_bind(&workspace->keymap, target_map, chord, action);
}

/**
 * remove an existing key binding from the specified keymap mode.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or an invalid or not-found error.
 */
static ExecStatus cmd_unmap(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    const ByteSlice* args = context->command->args;
    KeymapId base_map = KEYMAP_NORMAL;
    if (!keymap_id_from_name(args[0], &base_map)) {
        ws_set_error(workspace, "unknown keymap mode");
        return STATUS_ERR_INVALID;
    }
    KeymapId target_map = KEYMAP_NORMAL;
    KeyChord chord = { 0 };
    if (!keymap_parse_lhs(base_map, args[1], &target_map, &chord)) {
        ws_set_error(workspace, "invalid key binding");
        return STATUS_ERR_INVALID;
    }
    if (!keymap_unbind(&workspace->keymap, target_map, chord)) {
        ws_set_error(workspace, "mapping not found");
        return STATUS_ERR_NOT_FOUND;
    }
    return STATUS_OK;
}

/**
 * load a theme preset or override a single palette slot color.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or STATUS_ERR_INVALID on unknown preset, slot, or color.
 */
static ExecStatus cmd_palette(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    const ExCommand* command = context->command;
    if (command->arg_count == 1U) {
        if (!theme_load_preset(workspace->theme, command->args[0])) {
            ws_set_error(workspace, "unknown theme preset");
            return STATUS_ERR_INVALID;
        }
        WsEvent theme_evt = {
            .kind = WS_EVT_THEME_CHANGED,
            .buffer = BUFFER_NULL,
            .view = VIEW_NULL,
            .path = command->args[0],
        };
        ws_bus_emit(workspace->bus, &theme_evt);
        return STATUS_OK;
    }
    CellColor color = color_default();
    if (!theme_parse_color(command->args[1], &color)) {
        ws_set_error(workspace, "invalid color (expected #RRGGBB or default)");
        return STATUS_ERR_INVALID;
    }
    if (!theme_set_slot(workspace->theme, command->args[0], color)) {
        ws_set_error(workspace, "unknown palette slot");
        return STATUS_ERR_INVALID;
    }
    WsEvent slot_evt = {
        .kind = WS_EVT_THEME_CHANGED,
        .buffer = BUFFER_NULL,
        .view = VIEW_NULL,
        .path = command->args[0],
    };
    ws_bus_emit(workspace->bus, &slot_evt);
    return STATUS_OK;
}

/**
 * load a named color theme preset into the workspace.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or STATUS_ERR_INVALID for an unknown preset.
 */
static ExecStatus cmd_theme(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    if (!theme_load_preset(context->workspace->theme, context->command->args[0])) {
        ws_set_error(context->workspace, "unknown theme");
        return STATUS_ERR_INVALID;
    }
    WsEvent theme_evt = {
        .kind = WS_EVT_THEME_CHANGED,
        .buffer = BUFFER_NULL,
        .view = VIEW_NULL,
        .path = context->command->args[0],
    };
    ws_bus_emit(context->workspace->bus, &theme_evt);
    return STATUS_OK;
}

/**
 * dispatch file-tree ex commands to the tree module.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from tree_command.
 */
static ExecStatus cmd_tree(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return tree_command(
        context->workspace, context->scratch, context->command->name, context->command->args,
        context->command->arg_count
    );
}

/**
 * open the fuzzy file picker rooted at the workspace or supplied directory.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return success on success, or a directory open error.
 */
static ExecStatus cmd_files(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    Workspace* workspace = context->workspace;
    ByteSlice root = slice_empty();
    if (context->command->arg_count == 1U) {
        if (context->command->args[0].len == 0) {
            ws_set_error(workspace, "invalid directory");
            return STATUS_ERR_INVALID;
        }
        root = context->command->args[0];
    }
    ExecStatus status = picker_open_files(workspace, context->scratch, root);
    if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        if (status == STATUS_ERR_NOT_FOUND) {
            ws_set_error(workspace, "directory not found");
        } else {
            ws_set_error(workspace, "cannot open directory");
        }
    }
    return status;
}

/**
 * open the interactive buffer list picker.
 *
 * @param user_data unused callback context for built-in commands.
 * @param context active command context.
 * @return status from picker_open_buffers.
 */
static ExecStatus cmd_buffers(void* user_data, const ExCmdCtx* context) {
    static_cast(void, user_data);
    return picker_open_buffers(context->workspace);
}

#define TREE_USAGE "usage: :tree [dir], :tree-toggle, :tree-focus, :tree-refresh"

static const ExCommandSpec COMMAND_SPECS[] = {
    { .name = "?", .flags = EX_CMD_CHECK_ARGC, .usage = "usage: :?", .run = cmd_keyhelp },
    { .name = "append-output", .flags = EX_CMD_FILTER, .filter_kind = FILTER_APPEND_OUTPUT },
    {
        .name = "b",
        .alias = "buffer",
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :b [target]",
        .run = cmd_buffer,
        .complete = EX_ARG_BUFFER,
    },
    {
        .name = "bd",
        .alias = "bdelete",
        .max_args = 1U,
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :bd[!] [target]",
        .run = cmd_bdelete,
        .complete = EX_ARG_BUFFER,
    },
    {
        .name = "bn",
        .alias = "bnext",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :bn",
        .run = cmd_bnext,
    },
    {
        .name = "bp",
        .alias = "bprev",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :bp",
        .run = cmd_bprev,
    },
    {
        .name = "buffers",
        .alias = "ls",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :buffers",
        .run = cmd_buffers,
    },
    {
        .name = "config-errors",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :config-errors",
        .run = cmd_config_errors,
    },
    {
        .name = "config-reload",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :config-reload",
        .run = cmd_config_reload,
    },
    {
        .name = "e",
        .alias = "edit",
        .max_args = 1U,
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :e[!] [path]",
        .run = cmd_edit,
        .complete = EX_ARG_PATH,
    },
    { .name = "enew", .flags = EX_CMD_CHECK_ARGC, .usage = "usage: :enew", .run = cmd_enew },
    {
        .name = "files",
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :files [dir]",
        .run = cmd_files,
        .complete = EX_ARG_PATH,
    },
    { .name = "fmt", .alias = "format", .flags = EX_CMD_ALLOW_BANG, .run = cmd_format },
    {
        .name = "grammar",
        .flags = EX_CMD_ALLOW_BANG,
        .run = cmd_grammar,
        .complete = EX_ARG_LANG,
    },
    {
        .name = "grammar-install",
        .usage = "usage: :grammar-install [lang]",
        .run = cmd_grammar_install,
        .complete = EX_ARG_GRAMMAR_CAT,
    },
    {
        .name = "highlights",
        .flags = EX_CMD_ALLOW_BANG,
        .run = cmd_highlights,
        .complete = EX_ARG_LANG,
    },
    { .name = "insert-output", .flags = EX_CMD_FILTER, .filter_kind = FILTER_INSERT_OUTPUT },
    {
        .name = "language",
        .flags = EX_CMD_ALLOW_BANG,
        .run = cmd_language,
        .complete = EX_ARG_LANG_SUB,
    },
    {
        .name = "languages",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :languages",
        .run = cmd_languages,
    },
    { .name = "lsp", .flags = EX_CMD_ALLOW_BANG, .run = cmd_lsp, .complete = EX_ARG_LANG },
    { .name = "lsp-info", .flags = EX_CMD_ALLOW_BANG, .run = cmd_lsp_info },
    {
        .name = "lsp-restart",
        .flags = EX_CMD_ALLOW_BANG,
        .run = cmd_lsp_restart,
        .complete = EX_ARG_LANG,
    },
    {
        .name = "lsp-stop",
        .flags = EX_CMD_ALLOW_BANG,
        .run = cmd_lsp_stop,
        .complete = EX_ARG_LANG,
    },
    {
        .name = "lsp_root",
        .flags = EX_CMD_ALLOW_BANG,
        .run = cmd_lsp_root,
        .complete = EX_ARG_LANG,
    },
    {
        .name = "map",
        .min_args = 3U,
        .max_args = 3U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :map <mode> <lhs> <rhs>",
        .run = cmd_map,
        .complete = EX_ARG_MAP,
    },
    {
        .name = "messages",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :messages",
        .run = cmd_messages,
    },
    { .name = "only", .flags = EX_CMD_CHECK_ARGC, .usage = "usage: :only", .run = cmd_only },
    {
        .name = "palette",
        .min_args = 1U,
        .max_args = 2U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :palette <slot> <color> or :palette <preset>",
        .run = cmd_palette,
        .complete = EX_ARG_PALETTE,
    },
    { .name = "pipe", .flags = EX_CMD_FILTER, .filter_kind = FILTER_PIPE },
    {
        .name = "q",
        .alias = "quit",
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :q[!]",
        .run = cmd_quit,
    },
    {
        .name = "qa",
        .alias = "qall",
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :qa[!]",
        .run = cmd_quit_all,
    },
    { .name = "s", .alias = "substitute" },
    {
        .name = "set",
        .usage = "usage: :set <option> [value]",
        .run = cmd_set,
        .complete = EX_ARG_SET,
    },
    {
        .name = "sp",
        .alias = "split",
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :vs [path] / :sp [path]",
        .run = cmd_split,
        .complete = EX_ARG_PATH,
    },
    {
        .name = "theme",
        .min_args = 1U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :theme <preset>",
        .run = cmd_theme,
        .complete = EX_ARG_THEME,
    },
    {
        .name = "toggle-comment",
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :toggle-comment",
        .run = cmd_toggle_comment,
    },
    { .name = "tree", .usage = TREE_USAGE, .run = cmd_tree, .complete = EX_ARG_PATH },
    { .name = "tree-focus", .usage = TREE_USAGE, .run = cmd_tree },
    { .name = "tree-refresh", .usage = TREE_USAGE, .run = cmd_tree },
    { .name = "tree-toggle", .usage = TREE_USAGE, .run = cmd_tree },
    {
        .name = "unmap",
        .min_args = 2U,
        .max_args = 2U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :unmap <mode> <lhs>",
        .run = cmd_unmap,
        .complete = EX_ARG_UNMAP,
    },
    {
        .name = "vs",
        .alias = "vsplit",
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = "usage: :vs [path] / :sp [path]",
        .run = cmd_vsplit,
        .complete = EX_ARG_PATH,
    },
    {
        .name = "w",
        .alias = "write",
        .max_args = 1U,
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :w[!] [path]",
        .run = cmd_write,
        .complete = EX_ARG_PATH,
    },
    {
        .name = "wa",
        .alias = "wall",
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :wa[!]",
        .run = cmd_write_all,
    },
    {
        .name = "wq",
        .alias = "x",
        .max_args = 1U,
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :wq[!] [path]",
        .run = cmd_write_quit,
    },
    {
        .name = "wqa",
        .alias = "xa",
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = "usage: :wqa[!]",
        .run = cmd_write_quit_all,
    },
};

static constexpr u32 COMMAND_SPEC_COUNT =
    static_cast(u32, sizeof(COMMAND_SPECS) / sizeof(COMMAND_SPECS[0]));

/**
 * convert an optional C string literal into a byte slice.
 *
 * @param text zero-terminated string pointer, or null.
 * @return byte slice viewing text, or an empty slice when null.
 */
static ByteSlice opt_slice(const char* text) {
    if (text == nullptr) {
        return slice_empty();
    }
    return slice_from_cstr(text);
}

/**
 * publish a command usage string or a generic fallback when usage is empty.
 *
 * @param workspace active editor workspace.
 * @param spec command snapshot whose usage string is reported.
 */
static void report_cmd_usage(Workspace* workspace, const CmdView* spec) {
    if (spec->usage.len > 0U) {
        ws_post_error(workspace, spec->usage);
        return;
    }
    ws_set_error(workspace, "invalid command arguments");
}

/**
 * register all built-in ex commands in the supplied command registry.
 *
 * @param registry non-null command registry handle.
 * @return success status STATUS_OK, or a conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus ex_register_builtins(CommandRegistry* registry) {
    for (u32 index = 0U; index < COMMAND_SPEC_COUNT; index += 1U) {
        const ExCommandSpec* item = &COMMAND_SPECS[index];
        CmdSpec spec = {
            .name = opt_slice(item->name),
            .alias = opt_slice(item->alias),
            .min_args = item->min_args,
            .max_args = item->max_args,
            .flags = item->flags,
            .filter_kind = item->filter_kind,
            .usage = opt_slice(item->usage),
            .complete_kind = item->complete,
            .run = item->run,
            .context = nullptr,
            .is_dynamic = false,
        };
        TRY(cmd_reg_add(registry, &spec));
    }
    return STATUS_OK;
}

/**
 * report whether name identifies a shell filter ex command.
 *
 * @param workspace active editor workspace owning the command registry.
 * @param name parsed command name slice.
 * @param out_kind destination receiving the matching filter kind.
 * @return true when name maps to pipe, insert-output, or append-output.
 */
bool ex_cmd_filter_kind(const Workspace* workspace, ByteSlice name, FilterKind* out_kind) {
    const CmdView* spec = cmd_reg_find(ws_commands_const(workspace), name);
    if (spec == nullptr || (spec->flags & EX_CMD_FILTER) == 0U) {
        return false;
    }
    *out_kind = spec->filter_kind;
    return true;
}

/**
 * report whether name identifies a command whose tail should be passed unparsed.
 *
 * @param workspace active editor workspace owning the command registry.
 * @param name parsed command name slice.
 * @return true when the command sets EX_CMD_RAW_TAIL.
 */
bool ex_cmd_raw_tail(const Workspace* workspace, ByteSlice name) {
    const CmdView* spec = cmd_reg_find(ws_commands_const(workspace), name);
    if (spec == nullptr) {
        return false;
    }
    return (spec->flags & EX_CMD_RAW_TAIL) != 0U;
}

/**
 * dispatch one parsed ex command through the declarative command registry.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena for command execution.
 * @param command parsed command name, bang flag, and arguments.
 * @return handler status or a validation error.
 */
[[nodiscard]] ExecStatus ex_cmd_dispatch(
    Workspace* workspace,
    Arena* scratch,
    const ExCommand* command
) {
    const CmdView* spec = cmd_reg_find(ws_commands_const(workspace), command->name);
    if (spec == nullptr || spec->run == nullptr) {
        ws_set_error(workspace, "unknown command");
        return STATUS_ERR_INVALID;
    }
    bool allow_bang = (spec->flags & EX_CMD_ALLOW_BANG) != 0U;
    if (command->bang && !allow_bang) {
        report_cmd_usage(workspace, spec);
        return STATUS_ERR_INVALID;
    }
    if ((spec->flags & EX_CMD_CHECK_ARGC) != 0U) {
        if (command->arg_count < spec->min_args || command->arg_count > spec->max_args) {
            report_cmd_usage(workspace, spec);
            return STATUS_ERR_INVALID;
        }
    }
    ExCmdCtx context = {
        .workspace = workspace,
        .scratch = scratch,
        .command = command,
    };
    return spec->run(spec->context, &context);
}

/**
 * collect sorted command names and aliases matching the completion prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cmd_complete_name(const ExCompleteCtx* context) {
    const CommandRegistry* reg = ws_commands_const(context->workspace);
    u32 room = context->list->capacity - context->list->count;
    if (room == 0U) {
        return STATUS_OK;
    }
    u64 bytes = static_cast(u64, room) * static_cast(u64, sizeof(ByteSlice));
    void* raw = nullptr;
    TRY(arena_alloc(context->frame, bytes, 8U, &raw));
    ByteSlice* matches = static_cast(ByteSlice*, raw);
    u32 count = 0U;
    TRY(cmd_reg_match_prefix(reg, context->prefix, matches, room, &count));
    for (u32 index = 0U; index < count; index += 1U) {
        TRY(ex_cand_push(context->list, context->frame, matches[index]));
    }
    return STATUS_OK;
}

/**
 * format a numeric buffer id as ASCII decimal bytes and append when matching prefix.
 *
 * @param context shared completion state and prefix.
 * @param raw_id live buffer slab id.
 * @return success on success, or an OOM error.
 */
static ExecStatus push_buffer_id(const ExCompleteCtx* context, u32 raw_id) {
    u8 digits[16];
    u32 count = 0;
    u32 remaining = raw_id;
    do {
        digits[count] = narrow_u8('0' + remaining % 10U);
        count += 1U;
        remaining /= 10U;
    } while (remaining > 0);
    u8 ordered[16];
    for (u32 index = 0; index < count; index += 1U) {
        ordered[index] = digits[count - 1U - index];
    }
    ByteSlice text = slice_from_parts(ordered, count);
    if (slice_starts_with(text, context->prefix)) {
        return ex_cand_push(context->list, context->frame, text);
    }
    return STATUS_OK;
}

/**
 * complete open buffer paths, basenames, or numeric ids for unnamed buffers.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_buffers(const ExCompleteCtx* context) {
    const Workspace* workspace = context->workspace;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice file_path = buffer_file_path(slot->buf);
        if (file_path.len > 0) {
            bool match_full = slice_starts_with(file_path, context->prefix);
            bool match_base = slice_starts_with(ex_path_base(file_path), context->prefix);
            if (match_full || match_base) {
                TRY(ex_cand_push(context->list, context->frame, file_path));
            }
        } else {
            TRY(push_buffer_id(context, id.raw));
        }
    }
    return STATUS_OK;
}

/**
 * complete keymap mode names for :map and :unmap.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_keymap_modes(const ExCompleteCtx* context) {
    u32 count = keymap_id_count();
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice name = keymap_id_name(index);
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * complete theme preset names matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_themes(const ExCompleteCtx* context) {
    u32 count = theme_preset_count();
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice name = theme_preset_name(index);
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * complete palette slot names, theme presets, or the default color keyword.
 *
 * @param context shared completion state and prefix.
 * @param token_index argument position inside the :palette command.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_palette(const ExCompleteCtx* context, u32 token_index) {
    if (token_index == 1U) {
        u32 slot_count = theme_slot_count();
        for (u32 index = 0; index < slot_count; index += 1U) {
            ByteSlice name = theme_slot_name(index);
            if (slice_starts_with(name, context->prefix)) {
                TRY(ex_cand_push(context->list, context->frame, name));
            }
        }
        TRY(complete_themes(context));
        ex_sort_slices(context->list->items, context->list->count);
        return STATUS_OK;
    }
    if (token_index == 2U && slice_starts_with(SLICE_LIT("default"), context->prefix)) {
        return ex_cand_push(context->list, context->frame, SLICE_LIT("default"));
    }
    return STATUS_OK;
}

/**
 * complete :map mode names at token one and action names at token three.
 *
 * @param context shared completion state and prefix.
 * @param token_index argument position inside the :map command.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_map(const ExCompleteCtx* context, u32 token_index) {
    if (token_index == 1U) {
        return complete_keymap_modes(context);
    }
    if (token_index != 3U) {
        return STATUS_OK;
    }
    u32 count = keymap_action_count();
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice name = keymap_table_name(index);
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * complete builtin grammar catalog names for :grammar-install.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_catalog(const ExCompleteCtx* context) {
    u32 count = grammar_catalog_count();
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice name = slice_from_cstr(grammar_catalog_at(index)->name);
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * complete :language matcher subcommands at token two.
 *
 * @param context shared completion state and prefix.
 * @param token_index argument position inside the :language command.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_lang_sub(const ExCompleteCtx* context, u32 token_index) {
    if (token_index != 2U) {
        return STATUS_OK;
    }
    static const char* const KEYWORDS[] = { "ext", "name", "shebang" };
    for (u32 index = 0; index < 3U; index += 1U) {
        ByteSlice word = slice_from_cstr(KEYWORDS[index]);
        if (slice_starts_with(word, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, word));
        }
    }
    return STATUS_OK;
}

/**
 * complete argument tokens for :grammar, :highlights, and lsp commands.
 *
 * @param context shared completion state and prefix.
 * @param name command name slice with any trailing bang removed.
 * @param token_index argument position being completed.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_lang_arg(const ExCompleteCtx* context, ByteSlice name, u32 token_index) {
    if (token_index == 1U) {
        return ex_complete_langs(context, false);
    }
    bool is_grammar = slice_eq(name, SLICE_LIT("grammar"));
    bool is_highlights = slice_eq(name, SLICE_LIT("highlights"));
    bool wants_path = is_grammar || is_highlights;
    if (token_index == 2U && wants_path) {
        return ex_complete_paths(context);
    }
    return STATUS_OK;
}

/**
 * collect argument completions for the command in tokens at token_index.
 *
 * @param context shared completion state and prefix.
 * @param tokens tokenized command line prefix.
 * @param token_count number of populated entries in tokens.
 * @param token_index zero-based index of the token being completed.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cmd_complete_arg(
    const ExCompleteCtx* context,
    const ByteSlice* tokens,
    u32 token_count,
    u32 token_index
) {
    if (token_count == 0) {
        return STATUS_OK;
    }
    ByteSlice name = tokens[0];
    if (name.len > 0 && name.ptr[name.len - 1U] == '!') {
        name = slice_take(name, name.len - 1U);
    }
    const CmdView* spec = cmd_reg_find(ws_commands_const(context->workspace), name);
    if (spec == nullptr) {
        return STATUS_OK;
    }
    switch (spec->complete_kind) {
    case EX_ARG_NONE:
        return STATUS_OK;
    case EX_ARG_PATH:
        if (token_index == 1U) {
            return ex_complete_paths(context);
        }
        return STATUS_OK;
    case EX_ARG_BUFFER:
        if (token_index == 1U) {
            return complete_buffers(context);
        }
        return STATUS_OK;
    case EX_ARG_LANG:
        return complete_lang_arg(context, name, token_index);
    case EX_ARG_GRAMMAR_CAT:
        if (token_index == 1U) {
            return complete_catalog(context);
        }
        return STATUS_OK;
    case EX_ARG_LANG_SUB:
        return complete_lang_sub(context, token_index);
    case EX_ARG_SET:
        if (token_index == 1U) {
            return ex_option_complete_name(context);
        }
        if (token_index == 2U && token_count >= 2U) {
            return ex_option_complete_value(context, tokens[1]);
        }
        return STATUS_OK;
    case EX_ARG_MAP:
        return complete_map(context, token_index);
    case EX_ARG_UNMAP:
        if (token_index == 1U) {
            return complete_keymap_modes(context);
        }
        return STATUS_OK;
    case EX_ARG_PALETTE:
        return complete_palette(context, token_index);
    case EX_ARG_THEME:
        if (token_index == 1U) {
            return complete_themes(context);
        }
        return STATUS_OK;
    }
    return STATUS_OK;
}
