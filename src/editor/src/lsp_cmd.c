/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */

#include "editor/lsp_cmd.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/jump.h"
#include "editor/msgbuf.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "selection/selection.h"

#include <assert.h>

/**
 * joins tokenized command slices with single spaces into a heap buffer.
 *
 * @param args argument slice array to concatenate.
 * @param argc number of slices in args.
 * @param out destination heap buffer, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus join_command(const ByteSlice* args, u32 argc, ByteBuffer* out) {
    for (u32 index = 0; index < argc; index += 1U) {
        if (index > 0) {
            TRY(byte_buffer_append(out, SLICE_LIT(" ")));
        }
        TRY(byte_buffer_append(out, args[index]));
    }
    return STATUS_OK;
}

/**
 * configures a language server shell command for a language from tokenized command arguments.
 *
 * @param workspace active workspace, must not be null.
 * @param args tokenized command arguments starting with language and command words.
 * @param argc number of elements in args.
 * @return success on update, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_lsp(Workspace* workspace, const ByteSlice* args, u32 argc) {
    assert(workspace != nullptr);
    if (argc < 2U) {
        ws_set_message(workspace, "usage: lsp <language> <command...>");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(workspace, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* command = nullptr;
    TRY(byte_buffer_create(allocator_heap(), 0, &command));
    ExecStatus status = join_command(args + 1, argc - 1U, command);
    if (status == STATUS_OK) {
        status = lsp_set_server(&workspace->lsp, args[0], byte_buffer_slice(command));
    }
    byte_buffer_destroy(command);
    return status;
}

/**
 * configures project root marker files or directories for a language from tokenized arguments.
 *
 * @param workspace active workspace, must not be null.
 * @param args tokenized command arguments starting with language and marker names.
 * @param argc number of elements in args.
 * @return success on update, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_lsp_root(Workspace* workspace, const ByteSlice* args, u32 argc) {
    assert(workspace != nullptr);
    if (argc < 2U) {
        ws_set_message(workspace, "usage: lsp_root <language> <marker...>");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(workspace, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    return lsp_set_root_markers(&workspace->lsp, args[0], args + 1, argc - 1U);
}

/**
 * restarts running language servers for an optional language or all configured languages.
 *
 * @param workspace active workspace, must not be null.
 * @param args optional single language argument.
 * @param argc number of elements in args, zero or one.
 * @return success on restart, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_restart(Workspace* workspace, const ByteSlice* args, u32 argc) {
    assert(workspace != nullptr);
    if (argc > 1U) {
        ws_set_message(workspace, "usage: :lsp-restart [language]");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(workspace, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    ByteSlice language = slice_empty();
    if (argc == 1U) {
        language = args[0];
    }
    return lsp_restart(&workspace->lsp, language);
}

/**
 * begins graceful shutdown for running language servers matching an optional language or all.
 *
 * @param workspace active workspace, must not be null.
 * @param args optional single language argument.
 * @param argc number of elements in args, zero or one.
 * @return success on stop, or STATUS_ERR_INVALID on bad arguments or missing support.
 */
[[nodiscard]] ExecStatus lcmd_stop(Workspace* workspace, const ByteSlice* args, u32 argc) {
    assert(workspace != nullptr);
    if (argc > 1U) {
        ws_set_message(workspace, "usage: :lsp-stop [language]");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(workspace, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    ByteSlice language = slice_empty();
    if (argc == 1U) {
        language = args[0];
    }
    lsp_stop(&workspace->lsp, language);
    return STATUS_OK;
}

/**
 * appends a byte slice to the report heap buffer.
 *
 * @param out destination heap buffer, must not be null.
 * @param text byte slice to append.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus put(ByteBuffer* out, ByteSlice text) {
    return byte_buffer_append(out, text);
}

/**
 * appends a null-terminated string literal to the report heap buffer.
 *
 * @param out destination heap buffer, must not be null.
 * @param text null-terminated C string to append, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus put_cstr(ByteBuffer* out, const char* text) {
    return put(out, slice_from_cstr(text));
}

/**
 * appends an unsigned 64-bit integer formatted in decimal to the report heap buffer.
 *
 * @param out destination heap buffer, must not be null.
 * @param value integer value to format.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus put_u64(ByteBuffer* out, u64 value) {
    u8 digits[20];
    u32 count = 0;
    do {
        digits[count] = u8_from_u64(static_cast(u64, '0') + (value % 10U));
        value /= 10U;
        count += 1U;
    } while (value > 0);
    while (count > 0) {
        count -= 1U;
        TRY(byte_buffer_append(out, slice_from_parts(&digits[count], 1)));
    }
    return STATUS_OK;
}

/**
 * maps a server lifecycle state enum value to its display label.
 *
 * @param state server lifecycle state to describe.
 * @return static lowercase state name string.
 */
[[nodiscard]] static const char* state_name(LspServerState state) {
    switch (state) {
    case LSP_SRV_FREE:
        return "free";
    case LSP_SRV_STARTING:
        return "starting";
    case LSP_SRV_RUNNING:
        return "running";
    case LSP_SRV_STOPPING:
        return "stopping";
    }
    return "?";
}

/**
 * appends the configured, runtime, and diagnostic details for one live server slot.
 *
 * @param workspace active workspace, must not be null.
 * @param index non-free server slot index.
 * @param out destination heap buffer, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus report_server(
    const Workspace* workspace,
    u32 index,
    ByteBuffer* out
) {
    const LspServer* server = &workspace->lsp.servers[index];
    const LspConfig* config = &workspace->lsp.configs[server->config];
    TRY(put(out, slice_from_parts(config->lang, config->lang_len)));
    TRY(put_cstr(out, ": "));
    TRY(put_cstr(out, state_name(server->state)));
    ByteSlice name = byte_buffer_slice(server->name);
    if (name.len > 0) {
        TRY(put_cstr(out, " ("));
        TRY(put(out, name));
        TRY(put_cstr(out, ")"));
    }
    TRY(put_cstr(out, "\n  root: "));
    TRY(put(out, byte_buffer_slice(server->root)));
    TRY(put_cstr(out, "\n  command: "));
    TRY(put(out, byte_buffer_slice(server->command)));
    TRY(put_cstr(out, "\n  encoding: "));
    TRY(put(out, lsp_encoding_name(server->enc)));
    TRY(put_cstr(out, "\n  pending requests: "));
    TRY(put_u64(out, byte_buffer_length(server->pending) / static_cast(u64, sizeof(LspPending))));
    TRY(put_cstr(out, "\n"));
    ByteSlice log = byte_buffer_slice(server->log);
    if (log.len > 0) {
        TRY(put_cstr(out, "  log:\n"));
        TRY(put(out, log));
        if (log.ptr[log.len - 1U] != '\n') {
            TRY(put_cstr(out, "\n"));
        }
    }
    return STATUS_OK;
}

/**
 * appends capability status lines for a live running language server attached to a document.
 *
 * @param workspace active workspace, must not be null.
 * @param server running server attached to the document, must not be null.
 * @param out destination heap buffer, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus report_capabilities(
    const Workspace* workspace,
    const LspServer* server,
    ByteBuffer* out
) {
    bool hover = (server->caps & LSP_CAP_HOVER) != 0;
    bool inlay = (server->caps & LSP_CAP_INLAY_HINT) != 0;
    if (hover) {
        TRY(put_cstr(out, "  symbol hover: supported\n"));
    } else {
        TRY(put_cstr(out, "  symbol hover: not supported\n"));
    }
    if (!inlay) {
        return put_cstr(out, "  inlay hints: server does not support them\n");
    }
    if (workspace->options.ui.inlay_hints) {
        TRY(put_cstr(out, "  inlay hints: supported and display enabled\n"));
    } else {
        TRY(put_cstr(out, "  inlay hints: server supports them, display is disabled\n"));
    }
    return put_cstr(
        out, "  hint metadata: server support does not guarantee a particular hint has tooltip or "
             "location metadata\n"
    );
}

/**
 * describes the focused named document without synchronizing buffers or starting processes.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer focused buffer identifier.
 * @param out destination heap buffer, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus report_focused(
    const Workspace* workspace,
    BufferId buffer,
    ByteBuffer* out
) {
    const BufferSlot* slot = ws_buffer_const(workspace, buffer);
    ByteSlice path = byte_buffer_slice(slot->real_path);
    if (path.len == 0) {
        return put_cstr(out, "focused document: unnamed\n");
    }
    TRY(put_cstr(out, "focused document: "));
    TRY(put(out, path));
    TRY(put_cstr(out, "\n"));
    ByteSlice language = slice_empty();
    if (!lsp_buffer_language(&workspace->lsp, buffer.raw, &language)) {
        return put_cstr(out, "  language server: no matching configured server\n");
    }
    u32 config = lsp_config_find(&workspace->lsp, language);
    bool no_cmd = config == LSP_CONFIG_NONE
                  || byte_buffer_length(workspace->lsp.configs[config].command) == 0;
    if (no_cmd) {
        return put_cstr(out, "  language server: no matching configured server\n");
    }
    const LspDoc* doc = &slot->lsp;
    if (doc->server == 0) {
        return put_cstr(out, "  language server: configured, not attached or running\n");
    }
    const LspServer* server = &workspace->lsp.servers[doc->server - 1U];
    if (server->state == LSP_SRV_STARTING || doc->state == LSP_DOC_PENDING) {
        return put_cstr(out, "  language server: configured, starting; capabilities pending\n");
    }
    if (server->state != LSP_SRV_RUNNING || doc->state != LSP_DOC_OPEN) {
        return put_cstr(out, "  language server: configured, not attached or running\n");
    }
    return report_capabilities(workspace, server, out);
}

/**
 * builds the configuration, focused-document, and live-server report from a view snapshot.
 *
 * @param workspace active workspace, must not be null.
 * @param focused focused buffer identifier captured before opening the scratch view.
 * @param out destination heap buffer, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus build_report(
    const Workspace* workspace,
    BufferId focused,
    ByteBuffer* out
) {
    TRY(report_focused(workspace, focused, out));
    TRY(put_cstr(out, "\n"));
    u32 shown = 0;
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        const LspConfig* config = &workspace->lsp.configs[index];
        if (!config->used) {
            continue;
        }
        TRY(put_cstr(out, "configured "));
        TRY(put(out, slice_from_parts(config->lang, config->lang_len)));
        TRY(put_cstr(out, ": "));
        TRY(put(out, byte_buffer_slice(config->command)));
        if (config->crashes > 0) {
            TRY(put_cstr(out, " (crashes: "));
            TRY(put_u64(out, config->crashes));
            TRY(put_cstr(out, ")"));
        }
        TRY(put_cstr(out, "\n"));
        shown += 1U;
    }
    if (shown == 0) {
        TRY(put_cstr(out, "no language servers configured; see the lsp directive\n"));
    }
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        if (workspace->lsp.servers[index].state != LSP_SRV_FREE) {
            TRY(put_cstr(out, "\n"));
            TRY(report_server(workspace, index, out));
        }
    }
    return STATUS_OK;
}

/**
 * opens a scratch buffer summarizing the focused document, configured servers, and active servers.
 *
 * @param workspace active workspace, must not be null.
 * @param args unused command arguments.
 * @param argc number of elements in args, must be zero.
 * @return success on completion, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_info(
    Workspace* workspace,
    [[maybe_unused]] const ByteSlice* args,
    u32 argc
) {
    assert(workspace != nullptr);
    if (argc != 0) {
        ws_set_message(workspace, "usage: :lsp-info");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(workspace, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    const View* focused_view = ws_focused_view_const(workspace);
    BufferId focused_buffer = focused_view->buffer;
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(allocator_heap(), 0, &text));
    ExecStatus status = build_report(workspace, focused_buffer, text);
    BufferId id = BUFFER_NULL;
    if (status == STATUS_OK) {
        status = ws_new_scratch(workspace, &id);
    }
    if (status == STATUS_OK) {
        BufferApplySpec spec = { .text = byte_buffer_slice(text) };
        status = buffer_apply_edit(ws_buffer(workspace, id)->buf, spec, nullptr);
    }
    byte_buffer_destroy(text);
    if (status == STATUS_OK) {
        status = ws_set_view_buffer(workspace, workspace->focus, id);
    }
    return status;
}

/**
 * sets the focused view cursor to a clamped byte offset and clears other selections.
 *
 * @param workspace active workspace, must not be null.
 * @param offset requested byte offset within the focused buffer.
 * @return success on update, or an allocation error.
 */
[[nodiscard]] ExecStatus lcmd_jump_to(Workspace* workspace, u64 offset) {
    View* view = ws_focused_view(workspace);
    u64 total = buffer_total_bytes(ws_buffer(workspace, view->buffer)->buf);
    TRY(sel_set_assign_single(view->sel, sel_point(min_u64(offset, total))));
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

/**
 * moves the focused view cursor to the next or previous diagnostic in the active buffer, wrapping.
 *
 * @param workspace active workspace, must not be null.
 * @param forward true to jump forward, false to jump backward.
 * @return success on completion or when no diagnostics exist, or an allocation error.
 */
[[nodiscard]] ExecStatus lcmd_diag_goto(Workspace* workspace, bool forward) {
    assert(workspace != nullptr);
    const View* view = ws_focused_view_const(workspace);
    const LspDiagSet* set = &ws_buffer_const(workspace, view->buffer)->lsp.diags;
    if (lsp_diags_count(set) == 0) {
        ws_set_message(workspace, "no diagnostics");
        return STATUS_OK;
    }
    u64 head = sel_set_primary(view->sel).head;
    u64 index = lsp_diags_neighbor(set, head, forward);
    if (index == UINT64_MAX) {
        return STATUS_OK;
    }
    const LspDiag* diag = &lsp_diags_items(set)[index];
    TRY(lcmd_jump_to(workspace, diag->start));
    MsgBuf message = { 0 };
    msgbuf_append(&message, lsp_severity_name(diag->severity));
    msgbuf_append(&message, slice_from_cstr(": "));
    ByteSlice text = lsp_diag_message(set, diag);
    u64 eol = text.len;
    static_cast(void, slice_find_byte(text, '\n', &eol));
    msgbuf_append(&message, slice_take(text, eol));
    msgbuf_publish(workspace, &message);
    return STATUS_OK;
}

/**
 * captures the focused view's current buffer and primary cursor byte offset as a jump entry.
 *
 * @param workspace active workspace, must not be null.
 * @return jump entry representing the focused cursor location.
 */
[[nodiscard]] static JumpEntry jump_here(const Workspace* workspace) {
    const View* view = ws_focused_view_const(workspace);
    return (JumpEntry){ .pos = sel_set_primary(view->sel).head, .buffer = view->buffer.raw };
}

/**
 * switches the focused view buffer if needed and sets its cursor to the target byte offset.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer destination buffer identifier.
 * @param offset clamped byte offset in the destination buffer.
 * @return success on update, or a buffer-switch or cursor-update error.
 */
[[nodiscard]] static ExecStatus jump_move(Workspace* workspace, BufferId buffer, u64 offset) {
    View* view = ws_focused_view(workspace);
    if (!buffer_id_eq(view->buffer, buffer)) {
        TRY(ws_show_opened_buffer(workspace, workspace->focus, buffer));
    }
    return lcmd_jump_to(workspace, offset);
}

/**
 * jumps to a buffer and byte offset, recording jump history and reporting whether the jump ran.
 *
 * refuses the jump when an insert edit group is open and leaves out_jumped false.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer destination buffer identifier.
 * @param offset requested byte offset, clamped to the buffer length.
 * @param notify whether a refused jump publishes its ordinary status message.
 * @param out_jumped receives true only after the destination move completes, must not be null.
 * @return navigation status; handled no-ops return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer_result(
    Workspace* workspace,
    BufferId buffer,
    u64 offset,
    bool notify,
    bool* out_jumped
) {
    assert(workspace != nullptr);
    assert(out_jumped != nullptr);
    *out_jumped = false;
    if (ws_focused_buffer(workspace)->group_open) {
        if (notify) {
            ws_set_message(workspace, "cannot jump while an edit is open");
        }
        return STATUS_OK;
    }
    u64 total = buffer_total_bytes(ws_buffer(workspace, buffer)->buf);
    JumpEntry to = { .pos = min_u64(offset, total), .buffer = buffer.raw };
    TRY(jumps_leave(&workspace->jumps, jump_here(workspace), to));
    TRY(jump_move(workspace, buffer, to.pos));
    *out_jumped = true;
    return STATUS_OK;
}

/**
 * jumps to a buffer and byte offset, recording jump history and publishing refusal messages.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer destination buffer identifier.
 * @param offset requested byte offset, clamped to the buffer length.
 * @return navigation status; handled no-ops return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer(Workspace* workspace, BufferId buffer, u64 offset) {
    bool jumped = false;
    return lcmd_jump_buffer_result(workspace, buffer, offset, true, &jumped);
}

/**
 * opens a file if needed and jumps to the requested byte offset while recording jump history.
 *
 * @param workspace active workspace, must not be null.
 * @param frame frame scratch arena used for path resolution, must not be null.
 * @param path file path slice to open and navigate to.
 * @param offset requested byte offset, clamped to the buffer length.
 * @return navigation status; non-OOM open errors set a status message and return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_path(
    Workspace* workspace,
    Arena* frame,
    ByteSlice path,
    u64 offset
) {
    BufferId buffer = BUFFER_NULL;
    ExecStatus status = ws_open_file(workspace, frame, path, &buffer);
    if (status != STATUS_OK) {
        if (status != STATUS_ERR_OOM) {
            ws_set_message(workspace, "open failed");
            return STATUS_OK;
        }
        return status;
    }
    return lcmd_jump_buffer(workspace, buffer, offset);
}

/**
 * steps backward or forward in the workspace jump list and moves the focused view cursor.
 *
 * @param workspace active workspace, must not be null.
 * @param forward true to step to a newer jump, false to step to an older jump.
 * @return success on completion or when blocked at a boundary, or an allocation error.
 */
[[nodiscard]] ExecStatus lcmd_jump_step(Workspace* workspace, bool forward) {
    assert(workspace != nullptr);
    if (ws_focused_buffer(workspace)->group_open) {
        return STATUS_OK;
    }
    JumpEntry target = { 0 };
    if (!jumps_step(&workspace->jumps, forward, jump_here(workspace), &target)) {
        if (forward) {
            ws_set_message(workspace, "no newer jump");
        } else {
            ws_set_message(workspace, "no older jump");
        }
        return STATUS_OK;
    }
    BufferId buffer = { .raw = target.buffer };
    return jump_move(workspace, buffer, target.pos);
}
