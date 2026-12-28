/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */

#include "editor/lsp_cmd.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/jump.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "lsp/diag.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

static ExecStatus join_command(const ByteSlice* args, uint32_t argc, HeapBuf* out) {
    ExecStatus st = STATUS_OK;
    for (uint32_t i = 0; st == STATUS_OK && i < argc; i += 1U) {
        if (i > 0) {
            st = heap_buf_append(out, " ", 1);
        }
        if (st == STATUS_OK) {
            st = heap_buf_append(out, args[i].ptr, args[i].len);
        }
    }
    return st;
}

[[nodiscard]] ExecStatus lcmd_lsp(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    if (argc < 2U) {
        ws_set_message(ws, "usage: lsp <language> <command...>");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(ws, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    HeapBuf command = { 0 };
    heap_buf_init(&command);
    ExecStatus st = join_command(args + 1, argc - 1U, &command);
    if (st == STATUS_OK) {
        st = lsp_set_server(&ws->lsp, args[0], slice_from_parts(command.data, command.len));
    }
    heap_buf_destroy(&command);
    return st;
}

[[nodiscard]] ExecStatus lcmd_lsp_root(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    if (argc < 2U) {
        ws_set_message(ws, "usage: lsp_root <language> <marker...>");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(ws, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    return lsp_set_root_markers(&ws->lsp, args[0], args + 1, argc - 1U);
}

[[nodiscard]] ExecStatus lcmd_restart(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    if (argc > 1U) {
        ws_set_message(ws, "usage: :lsp-restart [language]");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(ws, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    return lsp_restart(&ws->lsp, argc == 1U ? args[0] : slice_empty());
}

[[nodiscard]] ExecStatus lcmd_stop(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    if (argc > 1U) {
        ws_set_message(ws, "usage: :lsp-stop [language]");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(ws, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    lsp_stop(&ws->lsp, argc == 1U ? args[0] : slice_empty());
    return STATUS_OK;
}

static ExecStatus put(HeapBuf* out, ByteSlice text) {
    return heap_buf_append(out, text.ptr, text.len);
}

static ExecStatus put_cstr(HeapBuf* out, const char* text) {
    return put(out, slice_from_cstr(text));
}

static ExecStatus put_u64(HeapBuf* out, uint64_t value) {
    uint8_t digits[20];
    uint32_t n = 0;
    do {
        digits[n] = u8_from_u64('0' + value % 10U);
        value /= 10U;
        n += 1U;
    } while (value > 0);
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && n > 0) {
        n -= 1U;
        st = heap_buf_append(out, &digits[n], 1);
    }
    return st;
}

static const char* state_name(LspServerState state) {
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

/*
 * appends the configured, runtime and diagnostic details for one live server. the server index
 * must identify a non-free slot, and buffer failures are returned to the caller.
 */
static ExecStatus report_server(const Workspace* ws, uint32_t index, HeapBuf* out) {
    const LspServer* srv = &ws->lsp.servers[index];
    const LspConfig* cfg = &ws->lsp.configs[srv->config];
    ExecStatus st = put(out, slice_from_parts(cfg->lang, cfg->lang_len));
    if (st == STATUS_OK) {
        st = put_cstr(out, ": ");
        st = st == STATUS_OK ? put_cstr(out, state_name(srv->state)) : st;
    }
    if (st == STATUS_OK && srv->name.len > 0) {
        st = put_cstr(out, " (");
        st = st == STATUS_OK ? put(out, slice_from_parts(srv->name.data, srv->name.len)) : st;
        st = st == STATUS_OK ? put_cstr(out, ")") : st;
    }
    if (st == STATUS_OK) {
        st = put_cstr(out, "\n  root: ");
        st = st == STATUS_OK ? put(out, slice_from_parts(srv->root.data, srv->root.len)) : st;
        st = st == STATUS_OK ? put_cstr(out, "\n  command: ") : st;
        st = st == STATUS_OK ? put(out, slice_from_parts(srv->command.data, srv->command.len)) : st;
        st = st == STATUS_OK ? put_cstr(out, "\n  encoding: ") : st;
        st = st == STATUS_OK ? put(out, lsp_encoding_name(srv->enc)) : st;
        st = st == STATUS_OK ? put_cstr(out, "\n  pending requests: ") : st;
        st = st == STATUS_OK ? put_u64(out, srv->pending.len / (uint64_t)sizeof(LspPending)) : st;
        st = st == STATUS_OK ? put_cstr(out, "\n") : st;
    }
    if (st == STATUS_OK && srv->log.len > 0) {
        st = put_cstr(out, "  log:\n");
        st = st == STATUS_OK ? put(out, slice_from_parts(srv->log.data, srv->log.len)) : st;
        if (st == STATUS_OK && srv->log.data[srv->log.len - 1U] != '\n') {
            st = put_cstr(out, "\n");
        }
    }
    return st;
}

/*
 * describes the focused named document before listing all configuration and live servers.
 * document state is observed without synchronizing buffers or starting processes.
 */
static ExecStatus report_focused(const Workspace* ws, BufferId buffer, HeapBuf* out) {
    const BufferSlot* slot = ws_buffer_const(ws, buffer);
    ByteSlice path = slice_from_parts(slot->real_path.data, slot->real_path.len);
    if (path.len == 0) {
        return put_cstr(out, "focused document: unnamed\n");
    }
    ExecStatus status = put_cstr(out, "focused document: ");
    if (status == STATUS_OK) {
        status = put(out, path);
    }
    if (status == STATUS_OK) {
        status = put_cstr(out, "\n");
    }
    ByteSlice language = slice_empty();
    if (status != STATUS_OK) {
        return status;
    }
    if (!lsp_buffer_language(&ws->lsp, buffer.raw, &language)) {
        return put_cstr(out, "  language server: no matching configured server\n");
    }
    uint32_t config = lsp_config_find(&ws->lsp, language);
    if (config == LSP_CONFIG_NONE || ws->lsp.configs[config].command.len == 0) {
        status = put_cstr(out, "  language server: no matching configured server\n");
        return status;
    }
    const LspDoc* doc = &slot->lsp;
    if (doc->server == 0) {
        status = put_cstr(out, "  language server: configured, not attached or running\n");
        return status;
    }
    const LspServer* server = &ws->lsp.servers[doc->server - 1U];
    if (server->state == LSP_SRV_STARTING || doc->state == LSP_DOC_PENDING) {
        status = put_cstr(out, "  language server: configured, starting; capabilities pending\n");
        return status;
    }
    if (server->state != LSP_SRV_RUNNING || doc->state != LSP_DOC_OPEN) {
        status = put_cstr(out, "  language server: configured, not attached or running\n");
        return status;
    }
    bool hover = (server->caps & LSP_CAP_HOVER) != 0;
    bool inlay = (server->caps & LSP_CAP_INLAY_HINT) != 0;
    status =
        put_cstr(out, hover ? "  symbol hover: supported\n" : "  symbol hover: not supported\n");
    if (status == STATUS_OK && inlay && !ws->options.ui.inlay_hints) {
        status = put_cstr(out, "  inlay hints: server supports them, display is disabled\n");
    } else if (status == STATUS_OK && inlay) {
        status = put_cstr(out, "  inlay hints: supported and display enabled\n");
    } else if (status == STATUS_OK) {
        status = put_cstr(out, "  inlay hints: server does not support them\n");
    }
    if (status == STATUS_OK && inlay) {
        status = put_cstr(
            out, "  hint metadata: server support does not guarantee a particular hint has tooltip "
                 "or location metadata\n"
        );
    }
    return status;
}

/*
 * builds the configuration, focused-document and live-server report from a stable view snapshot.
 * it performs no language-server synchronization or requests and returns allocation failures.
 */
static ExecStatus build_report(const Workspace* ws, BufferId focused, HeapBuf* out) {
    ExecStatus st = STATUS_OK;
    st = report_focused(ws, focused, out);
    if (st == STATUS_OK) {
        st = put_cstr(out, "\n");
    }
    uint32_t shown = 0;
    for (uint32_t index = 0; st == STATUS_OK && index < LSP_CONFIGS_MAX; index += 1U) {
        const LspConfig* cfg = &ws->lsp.configs[index];
        if (!cfg->used) {
            continue;
        }
        st = put_cstr(out, "configured ");
        st = st == STATUS_OK ? put(out, slice_from_parts(cfg->lang, cfg->lang_len)) : st;
        st = st == STATUS_OK ? put_cstr(out, ": ") : st;
        st = st == STATUS_OK ? put(out, slice_from_parts(cfg->command.data, cfg->command.len)) : st;
        if (st == STATUS_OK && cfg->crashes > 0) {
            st = put_cstr(out, " (crashes: ");
            st = st == STATUS_OK ? put_u64(out, cfg->crashes) : st;
            st = st == STATUS_OK ? put_cstr(out, ")") : st;
        }
        st = st == STATUS_OK ? put_cstr(out, "\n") : st;
        shown += 1U;
    }
    if (st == STATUS_OK && shown == 0) {
        st = put_cstr(out, "no language servers configured; see the lsp directive\n");
    }
    for (uint32_t index = 0; st == STATUS_OK && index < LSP_SERVERS_MAX; index += 1U) {
        if (ws->lsp.servers[index].state != LSP_SRV_FREE) {
            st = put_cstr(out, "\n");
            st = st == STATUS_OK ? report_server(ws, index, out) : st;
        }
    }
    return st;
}

/*
 * opens a scratch report using the currently focused buffer as its capability snapshot. the
 * snapshot is collected before focus changes, and no server is synchronized or queried.
 */
[[nodiscard]] ExecStatus lcmd_info(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    (void)args;
    if (argc != 0) {
        ws_set_message(ws, "usage: :lsp-info");
        return STATUS_ERR_INVALID;
    }
    if (!lsp_supported()) {
        ws_set_message(ws, "lsp support not built");
        return STATUS_ERR_INVALID;
    }
    const View* focused_view = ws_focused_view_const(ws);
    BufferId focused_buffer = focused_view->buffer;
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    ExecStatus st = build_report(ws, focused_buffer, &text);
    BufferId id = BUFFER_NULL;
    if (st == STATUS_OK) {
        st = ws_new_scratch(ws, &id);
    }
    if (st == STATUS_OK) {
        st = buffer_apply_edit(
            ws_buffer(ws, id)->buf, 0, 0, slice_from_parts(text.data, text.len), slice_empty(),
            slice_empty(), nullptr
        );
    }
    heap_buf_destroy(&text);
    if (st == STATUS_OK) {
        st = ws_set_view_buffer(ws, ws->focus, id);
    }
    return st;
}

[[nodiscard]] ExecStatus lcmd_jump_to(Workspace* ws, uint64_t pos) {
    View* view = ws_focused_view(ws);
    uint64_t total = buffer_total_bytes(ws_buffer(ws, view->buffer)->buf);
    ExecStatus st = sel_set_assign_single(view->sel, sel_point(min_u64(pos, total)));
    if (st != STATUS_OK) {
        return st;
    }
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

[[nodiscard]] ExecStatus lcmd_diag_goto(Workspace* ws, bool forward) {
    assert(ws != nullptr);
    const View* view = ws_focused_view_const(ws);
    const LspDiagSet* set = &ws_buffer_const(ws, view->buffer)->lsp.diags;
    if (lsp_diags_count(set) == 0) {
        ws_set_message(ws, "no diagnostics");
        return STATUS_OK;
    }
    uint64_t head = sel_set_primary(view->sel).head;
    uint64_t idx = lsp_diags_neighbor(set, head, forward);
    if (idx == UINT64_MAX) {
        return STATUS_OK;
    }
    const LspDiag* diag = &lsp_diags_items(set)[idx];
    ExecStatus st = lcmd_jump_to(ws, diag->start);
    if (st == STATUS_OK) {
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, lsp_severity_name(diag->severity));
        msgbuf_append(&msg, slice_from_cstr(": "));
        ByteSlice text = lsp_diag_message(set, diag);
        uint64_t eol = text.len;
        (void)slice_find_byte(text, '\n', &eol);
        msgbuf_append(&msg, slice_take(text, eol));
        msgbuf_publish(ws, &msg);
    }
    return st;
}

static JumpEntry jump_here(const Workspace* ws) {
    const View* view = ws_focused_view_const(ws);
    return (JumpEntry){ .pos = sel_set_primary(view->sel).head, .buffer = view->buffer.raw };
}

/*
 * switches the focused view when needed and sets its cursor to the target byte.
 *
 * the view changes before the cursor move when the target buffer differs. failure returns the
 * buffer-switch or cursor-update status.
 */
static ExecStatus jump_move(Workspace* ws, BufferId buffer, uint64_t pos) {
    View* view = ws_focused_view(ws);
    if (!buffer_id_eq(view->buffer, buffer)) {
        ExecStatus st = ws_show_opened_buffer(ws, ws->focus, buffer);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return lcmd_jump_to(ws, pos);
}

/*
 * reports whether a navigation jump completed while preserving the ordinary status behavior.
 *
 * an open edit group is a handled no-op and leaves the result false. a jump to the current byte is
 * still a completed action because completion follows the navigation operation, not cursor change.
 *
 * @param ws active workspace, must not be null.
 * @param buffer destination buffer.
 * @param pos requested byte position, clamped to the buffer length.
 * @param notify whether a refused jump should publish its ordinary status message.
 * @param out_jumped receives true only after the destination move completes.
 * @return the usual navigation status; handled no-ops return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer_result(
    Workspace* ws,
    BufferId buffer,
    uint64_t pos,
    bool notify,
    bool* out_jumped
) {
    assert(ws != nullptr);
    assert(out_jumped != nullptr);
    *out_jumped = false;
    if (ws_focused_buffer(ws)->group_open) {
        if (notify) {
            ws_set_message(ws, "cannot jump while an edit is open");
        }
        return STATUS_OK;
    }
    uint64_t total = buffer_total_bytes(ws_buffer(ws, buffer)->buf);
    JumpEntry to = { .pos = min_u64(pos, total), .buffer = buffer.raw };
    ExecStatus st = jumps_leave(&ws->jumps, jump_here(ws), to);
    if (st == STATUS_OK) {
        st = jump_move(ws, buffer, to.pos);
    }
    *out_jumped = st == STATUS_OK;
    return st;
}

/*
 * performs a navigation jump while preserving the command's ordinary status and message.
 *
 * callers that do not need completion details retain the established command behavior.
 *
 * @param ws active workspace, must not be null.
 * @param buffer destination buffer.
 * @param pos requested byte position.
 * @return the usual navigation status.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer(Workspace* ws, BufferId buffer, uint64_t pos) {
    bool jumped = false;
    return lcmd_jump_buffer_result(ws, buffer, pos, true, &jumped);
}

[[nodiscard]] ExecStatus lcmd_jump_path(Workspace* ws, Arena* frame, ByteSlice path, uint64_t pos) {
    BufferId buffer = BUFFER_NULL;
    ExecStatus st = ws_open_file(ws, frame, path, &buffer);
    if (st != STATUS_OK) {
        if (st != STATUS_ERR_OOM) {
            ws_set_message(ws, "open failed");
            return STATUS_OK;
        }
        return st;
    }
    return lcmd_jump_buffer(ws, buffer, pos);
}

[[nodiscard]] ExecStatus lcmd_jump_step(Workspace* ws, bool forward) {
    assert(ws != nullptr);
    if (ws_focused_buffer(ws)->group_open) {
        return STATUS_OK;
    }
    JumpEntry target = { 0 };
    if (!jumps_step(&ws->jumps, forward, jump_here(ws), &target)) {
        ws_set_message(ws, forward ? "no newer jump" : "no older jump");
        return STATUS_OK;
    }
    BufferId buffer = { .raw = target.buffer };
    return jump_move(ws, buffer, target.pos);
}
