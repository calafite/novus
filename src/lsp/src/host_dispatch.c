/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/host.h"

#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "feature_internal.h"
#include "host_internal.h"
#include "lsp/diag.h"
#include "lsp/encoding.h"
#include "lsp/feature.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/uri.h"
#include "request.h"
#include "server.h"

#include <assert.h>
#include <yyjson.h>

constexpr u32 MESSAGES_PER_PASS = 128;
constexpr u32 CONFIG_ITEMS_MAX = 256;
constexpr i32 RPC_METHOD_NOT_FOUND = -32601;
constexpr u32 SHOW_MESSAGE_ERROR = 1;
constexpr u32 SHOW_MESSAGE_WARNING = 2;
constexpr u32 SHOW_MESSAGE_INFO = 3;

/**
 * complete handshake by moving server to running and opening pending bound documents.
 */
static ExecStatus on_initialized(Workspace* workspace, u32 index, yyjson_val* response) {
    LspServer* server = host_server_at(workspace, index);
    yyjson_val* result = lsp_json_get(response, "result");
    if (lsp_json_get(response, "error") != nullptr || !host_read_capabilities(server, result)) {
        host_server_gone(workspace, index, HOST_DEATH_REJECTED);
        return STATUS_OK;
    }
    TRY(host_send_initialized(server));
    ExecStatus status = lsp_server_transition(&server->state, LSP_SRV_EVT_READY);
    if (status != STATUS_OK) {
        return status;
    }
    server->initialized = true;
    server->deadline_ns = 0;
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        LspDoc* document = host_doc_of(workspace, id);
        if (host_doc_on(document, index) && document->state == LSP_DOC_PENDING) {
            TRY(host_open_doc(workspace, id, index));
        }
    }
    return STATUS_OK;
}

/**
 * route an inbound JSON-RPC response by its recorded request kind.
 */
static void on_response(Workspace* workspace, u32 index, yyjson_val* root) {
    yyjson_val* id_val = lsp_json_get(root, "id");
    if (!yyjson_is_uint(id_val)) {
        return;
    }
    LspServer* server = host_server_at(workspace, index);
    LspPending pending = { 0 };
    if (!lsp_server_take_pending(server, yyjson_get_uint(id_val), &pending) || pending.cancelled) {
        return;
    }
    switch (pending.kind) {
    case LSP_REQ_INITIALIZE:
        static_cast(void, on_initialized(workspace, index, root));
        break;
    case LSP_REQ_SHUTDOWN:
        static_cast(void, host_send_exit(server));
        break;
    case LSP_REQ_HOVER:
    case LSP_REQ_DEFINITION:
    case LSP_REQ_DECLARATION:
    case LSP_REQ_TYPE_DEFINITION:
    case LSP_REQ_REFERENCES:
    case LSP_REQ_IMPLEMENTATION:
    case LSP_REQ_COMPLETION:
    case LSP_REQ_SIGNATURE:
    case LSP_REQ_FORMATTING:
    case LSP_REQ_RENAME:
    case LSP_REQ_CODE_ACTION:
    case LSP_REQ_EXECUTE_COMMAND:
    case LSP_REQ_INLAY_HINT:
    case LSP_REQ_DOCUMENT_SYMBOL:
    case LSP_REQ_SEMANTIC_TOKENS:
        lfeat_on_response(workspace, index, &pending, root);
        break;
    }
}

/**
 * queue a response message and release its JSON builder storage.
 */
static ExecStatus reply(LspServer* server, LspJson* message) {
    ExecStatus status = lsp_server_send(server, message);
    lsp_json_free(message);
    return status;
}

/**
 * traverse dotted JSON object keys matching section inside root.
 */
static yyjson_val* section_value(yyjson_val* root, ByteSlice section) {
    yyjson_val* current = root;
    u64 offset = 0;
    while (current != nullptr && offset < section.len) {
        u64 dot = section.len;
        static_cast(void, slice_find_byte(slice_drop(section, offset), '.', &dot));
        u64 end = section.len;
        if (dot != section.len) {
            end = offset + dot;
        }
        if (!yyjson_is_obj(current)) {
            return nullptr;
        }
        current = yyjson_obj_getn(
            current, reinterpret_cast(const char*, section.ptr + offset),
            static_cast(usize, end - offset)
        );
        offset = end + 1U;
    }
    return current;
}

/**
 * build the response array for a workspace/configuration server request.
 */
static ExecStatus answer_configuration(LspServer* server, yyjson_val* items, LspJson* message) {
    yyjson_doc* settings = nullptr;
    if (server->settings.len > 0) {
        settings = yyjson_read_opts(
            reinterpret_cast(char*, server->settings.data),
            static_cast(usize, server->settings.len), YYJSON_READ_NOFLAG, lsp_json_alc(), nullptr
        );
    }
    yyjson_val* root = nullptr;
    if (settings != nullptr) {
        root = yyjson_doc_get_root(settings);
    }
    u64 count = 0;
    if (yyjson_is_arr(items)) {
        count = static_cast(u64, yyjson_arr_size(items));
    }
    yyjson_mut_val* out = yyjson_mut_arr(message->doc);
    ExecStatus status = STATUS_OK;
    if (out == nullptr) {
        status = STATUS_ERR_OOM;
    }
    u64 limit = min_u64(count, CONFIG_ITEMS_MAX);
    for (u64 index = 0; status == STATUS_OK && index < limit; index += 1U) {
        yyjson_val* item = yyjson_arr_get(items, static_cast(usize, index));
        ByteSlice section = lsp_json_slice(lsp_json_get(item, "section"));
        yyjson_val* found = root;
        if (section.len != 0) {
            found = section_value(root, section);
        }
        yyjson_mut_val* copy = yyjson_mut_null(message->doc);
        if (found != nullptr) {
            copy = yyjson_val_mut_copy(message->doc, found);
        }
        if (copy == nullptr || !yyjson_mut_arr_add_val(out, copy)) {
            status = STATUS_ERR_OOM;
        }
    }
    yyjson_doc_free(settings);
    if (status == STATUS_OK) {
        static_cast(void, yyjson_mut_obj_remove_key(message->root, "result"));
        static_cast(void, yyjson_mut_obj_add_val(message->doc, message->root, "result", out));
    }
    return status;
}

/**
 * build the single-root response array for a workspace/workspaceFolders server request.
 */
static ExecStatus answer_workspace_folders(LspServer* server, LspJson* message) {
    HeapBuf uri = { 0 };
    heap_buf_init(&uri);
    ExecStatus status = lsp_uri_from_path(host_heap_slice(&server->root), &uri);
    yyjson_mut_val* out = yyjson_mut_arr(message->doc);
    yyjson_mut_val* folder = yyjson_mut_arr_add_obj(message->doc, out);
    if (status == STATUS_OK) {
        status = lsp_json_obj_add_str(message, folder, "uri", host_heap_slice(&uri));
    }
    heap_buf_destroy(&uri);
    static_cast(void, yyjson_mut_obj_remove_key(message->root, "result"));
    static_cast(void, yyjson_mut_obj_add_val(message->doc, message->root, "result", out));
    return status;
}

/**
 * execute and encode the result of a workspace/applyEdit server request.
 */
static ExecStatus answer_apply_edit(
    Workspace* workspace,
    u32 index,
    yyjson_val* root,
    LspJson* message
) {
    bool applied = false;
    HeapBuf reason = { 0 };
    heap_buf_init(&reason);
    lfeat_apply_edit_request(workspace, index, lsp_json_get(root, "params"), &applied, &reason);
    yyjson_mut_val* out = yyjson_mut_obj(message->doc);
    yyjson_mut_obj_add_bool(message->doc, out, "applied", applied);
    ExecStatus status = STATUS_OK;
    if (!applied && reason.len > 0) {
        status = lsp_json_obj_add_str(message, out, "failureReason", host_heap_slice(&reason));
    }
    heap_buf_destroy(&reason);
    static_cast(void, yyjson_mut_obj_remove_key(message->root, "result"));
    static_cast(void, yyjson_mut_obj_add_val(message->doc, message->root, "result", out));
    return status;
}

/**
 * mark all open documents bound to server slot index for semantic token refresh.
 */
static void refresh_semantic_tokens(Workspace* workspace, u32 index) {
    for (BufferId buf_id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(buf_id);
         buf_id = ws_buffer_next_id(workspace, buf_id)) {
        LspDoc* document = host_doc_of(workspace, buf_id);
        if (host_doc_on(document, index) && document->state == LSP_DOC_OPEN) {
            document->sem_tokens.stale = true;
            document->sem_tokens.due_ns = 0;
        }
    }
}

/**
 * return true when method is an optional server request acknowledged with a null result.
 */
static bool is_ignored_request(ByteSlice method) {
    static const char* const IGNORED[] = {
        "window/workDoneProgress/create",
        "client/registerCapability",
        "client/unregisterCapability",
        "window/showMessageRequest",
    };
    for (u32 index = 0; index < sizeof(IGNORED) / sizeof(IGNORED[0]); index += 1U) {
        if (slice_eq(method, slice_from_cstr(IGNORED[index]))) {
            return true;
        }
    }
    return false;
}

/**
 * dispatch and reply to a server-initiated JSON-RPC request.
 */
static ExecStatus answer_request(
    Workspace* workspace,
    u32 index,
    yyjson_val* root,
    ByteSlice method
) {
    LspServer* server = host_server_at(workspace, index);
    LspJson message = { 0 };
    TRY(lsp_json_begin_response(&message, lsp_json_get(root, "id")));
    ExecStatus status = STATUS_OK;
    if (slice_eq(method, SLICE_LIT("workspace/configuration"))) {
        yyjson_val* items = lsp_json_get(lsp_json_get(root, "params"), "items");
        status = answer_configuration(server, items, &message);
    } else if (slice_eq(method, SLICE_LIT("workspace/workspaceFolders"))) {
        status = answer_workspace_folders(server, &message);
    } else if (slice_eq(method, SLICE_LIT("workspace/applyEdit"))) {
        status = answer_apply_edit(workspace, index, root, &message);
    } else if (slice_eq(method, SLICE_LIT("workspace/semanticTokens/refresh"))) {
        refresh_semantic_tokens(workspace, index);
    } else if (!is_ignored_request(method)) {
        status = lsp_json_set_error(&message, RPC_METHOD_NOT_FOUND, SLICE_LIT("method not found"));
    }
    if (status != STATUS_OK) {
        lsp_json_free(&message);
        return status;
    }
    return reply(server, &message);
}

/**
 * parse a JSON line and character position object.
 */
static LspPos read_pos(yyjson_val* position, bool* out_ok) {
    LspPos out = { 0 };
    bool ok = lsp_json_u32(lsp_json_get(position, "line"), &out.line);
    if (ok) {
        ok = lsp_json_u32(lsp_json_get(position, "character"), &out.character);
    }
    *out_ok = ok;
    return out;
}

/**
 * parse a diagnostic severity integer, defaulting to LSP_SEV_ERROR.
 */
static LspSeverity read_severity(yyjson_val* value) {
    u32 severity = 0;
    if (!lsp_json_u32(value, &severity)) {
        return LSP_SEV_ERROR;
    }
    if (severity >= LSP_SEV_ERROR && severity <= LSP_SEV_HINT) {
        return static_cast(LspSeverity, severity);
    }
    return LSP_SEV_ERROR;
}

/**
 * find the open buffer bound to server slot index whose URI matches uri.
 */
static BufferId find_doc_by_uri(Workspace* workspace, u32 index, ByteSlice uri) {
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        const LspDoc* document = host_doc_of(workspace, id);
        if (!host_doc_on(document, index) || document->state != LSP_DOC_OPEN) {
            continue;
        }
        if (lsp_uri_equal(host_heap_slice(&document->uri), uri)) {
            return id;
        }
    }
    return BUFFER_NULL;
}

/**
 * replace diagnostics on buffer id from a publishDiagnostics JSON array.
 */
static ExecStatus store_diagnostics(
    Workspace* workspace,
    u32 index,
    BufferId id,
    yyjson_val* list
) {
    LspDoc* document = host_doc_of(workspace, id);
    LspEncoding encoding = host_server_at(workspace, index)->enc;
    lsp_diags_clear(&document->diags);
    yyjson_arr_iter iter = yyjson_arr_iter_with(list);
    yyjson_val* item = nullptr;
    while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
        yyjson_val* range = lsp_json_get(item, "range");
        bool ok_start = false;
        bool ok_end = false;
        LspPos start = read_pos(lsp_json_get(range, "start"), &ok_start);
        LspPos end = read_pos(lsp_json_get(range, "end"), &ok_end);
        if (!ok_start || !ok_end) {
            continue;
        }
        u64 from = lsp_mirror_byte_from_pos(&document->mirror, encoding, start);
        u64 to = lsp_mirror_byte_from_pos(&document->mirror, encoding, end);
        TRY(lsp_diags_push(
            &document->diags, from, to, read_severity(lsp_json_get(item, "severity")),
            lsp_json_slice(lsp_json_get(item, "message"))
        ));
    }
    return lsp_diags_finish(&document->diags);
}

/**
 * handle a textDocument/publishDiagnostics notification when its version is current.
 */
static ExecStatus on_publish(
    Workspace* workspace,
    u32 index,
    yyjson_val* params,
    bool* out_changed
) {
    ByteSlice uri = lsp_json_slice(lsp_json_get(params, "uri"));
    yyjson_val* list = lsp_json_get(params, "diagnostics");
    if (uri.len == 0 || !yyjson_is_arr(list)) {
        return STATUS_OK;
    }
    BufferId id = find_doc_by_uri(workspace, index, uri);
    if (buffer_id_is_null(id)) {
        return STATUS_OK;
    }
    yyjson_val* version = lsp_json_get(params, "version");
    u32 seen = 0;
    if (yyjson_is_int(version)) {
        if (!lsp_json_u32(version, &seen) || seen != host_doc_of(workspace, id)->version) {
            return STATUS_OK;
        }
    } else if (version != nullptr && !yyjson_is_null(version)) {
        return STATUS_OK;
    }
    *out_changed = true;
    return store_diagnostics(workspace, index, id, list);
}

/**
 * log window/logMessage and window/showMessage text and surface user-visible messages.
 */
static void on_show_message(Workspace* workspace, u32 index, yyjson_val* params, bool log_only) {
    ByteSlice text = lsp_json_slice(lsp_json_get(params, "message"));
    u32 type = 0;
    static_cast(void, lsp_json_u32(lsp_json_get(params, "type"), &type));
    LspServer* server = host_server_at(workspace, index);
    lsp_server_log(server, text);
    lsp_server_log(server, SLICE_LIT("\n"));
    if (log_only || type > SHOW_MESSAGE_INFO) {
        return;
    }
    if (type < SHOW_MESSAGE_ERROR) {
        return;
    }
    u64 eol = text.len;
    static_cast(void, slice_find_byte(text, '\n', &eol));
    MsgBuf buffer = { 0 };
    msgbuf_append(&buffer, SLICE_LIT("lsp "));
    msgbuf_append(&buffer, host_server_lang(workspace, server));
    if (type == SHOW_MESSAGE_ERROR) {
        msgbuf_append(&buffer, SLICE_LIT(" error: "));
    } else if (type == SHOW_MESSAGE_WARNING) {
        msgbuf_append(&buffer, SLICE_LIT(" warning: "));
    } else {
        msgbuf_append(&buffer, SLICE_LIT(": "));
    }
    msgbuf_append(&buffer, slice_take(text, eol));
    msgbuf_publish(workspace, &buffer);
}

/**
 * dispatch a server notification without an id field.
 */
static ExecStatus on_notification(
    Workspace* workspace,
    u32 index,
    yyjson_val* root,
    ByteSlice method,
    bool* out_changed
) {
    yyjson_val* params = lsp_json_get(root, "params");
    if (slice_eq(method, SLICE_LIT("textDocument/publishDiagnostics"))) {
        return on_publish(workspace, index, params, out_changed);
    }
    if (slice_eq(method, SLICE_LIT("window/showMessage"))) {
        on_show_message(workspace, index, params, false);
        *out_changed = true;
    } else if (slice_eq(method, SLICE_LIT("window/logMessage"))) {
        on_show_message(workspace, index, params, true);
    }
    return STATUS_OK;
}

/**
 * return true when a JSON-RPC request id is a string or integer.
 */
static bool valid_id(yyjson_val* id) {
    return yyjson_is_str(id) || yyjson_is_int(id);
}

/**
 * route one decoded JSON-RPC message as a notification, server request, or response.
 */
static ExecStatus handle_message(
    Workspace* workspace,
    u32 index,
    yyjson_val* root,
    bool* out_changed
) {
    if (!yyjson_is_obj(root)) {
        return STATUS_OK;
    }
    yyjson_val* method = lsp_json_get(root, "method");
    yyjson_val* id = lsp_json_get(root, "id");
    if (yyjson_is_str(method)) {
        if (id == nullptr) {
            return on_notification(workspace, index, root, lsp_json_slice(method), out_changed);
        }
        if (!valid_id(id)) {
            return STATUS_OK;
        }
        *out_changed = true;
        return answer_request(workspace, index, root, lsp_json_slice(method));
    }
    if (id != nullptr) {
        on_response(workspace, index, root);
        *out_changed = true;
    }
    return STATUS_OK;
}

/**
 * drain up to MESSAGES_PER_PASS buffered messages from server slot index.
 */
static ExecStatus drain_messages(
    Workspace* workspace,
    u32 index,
    bool* out_changed,
    bool* out_gone
) {
    LspServer* server = host_server_at(workspace, index);
    for (u32 count = 0; count < MESSAGES_PER_PASS; count += 1U) {
        LspMessage message = { 0 };
        LspNext next = lsp_server_next(server, &message);
        if (next == LSP_NEXT_NONE) {
            return STATUS_OK;
        }
        if (next == LSP_NEXT_ERR_OOM) {
            return STATUS_ERR_OOM;
        }
        if (next != LSP_NEXT_MESSAGE) {
            host_server_gone(workspace, index, HOST_DEATH_PROTOCOL);
            *out_gone = true;
            return STATUS_OK;
        }
        ExecStatus status = handle_message(workspace, index, message.root, out_changed);
        lsp_message_free(&message);
        if (status != STATUS_OK) {
            return status;
        }
        if (server->state == LSP_SRV_FREE) {
            *out_gone = true;
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * check exit status, broken pipes, and deadlines for one active server.
 */
static void check_server_health(Workspace* workspace, u32 index, bool* out_changed) {
    LspServer* server = host_server_at(workspace, index);
    if (server->exit_sent && !lsp_server_wants_write(server)) {
        if (process_stream_fd(server->proc, PROC_STDIN) >= 0) {
            process_close_stream(server->proc, PROC_STDIN);
        }
    }
    u64 now = fs_monotonic_ns();
    if (process_poll_exit(server->proc)) {
        host_server_gone(workspace, index, HOST_DEATH_EXITED);
        *out_changed = true;
        return;
    }
    if (server->io_dead && server->state != LSP_SRV_STOPPING) {
        host_server_gone(workspace, index, HOST_DEATH_EXITED);
        *out_changed = true;
        return;
    }
    if (server->deadline_ns != 0 && now >= server->deadline_ns) {
        HostDeathKind reason = HOST_DEATH_EXITED;
        if (server->state == LSP_SRV_STARTING) {
            reason = HOST_DEATH_TIMEOUT;
        }
        host_server_gone(workspace, index, reason);
        *out_changed = true;
    }
}

/**
 * pump stdio, drain messages, and check lifecycle health for server slot index.
 */
static ExecStatus service_server(Workspace* workspace, u32 index, bool* out_changed) {
    LspServer* server = host_server_at(workspace, index);
    if (server->state == LSP_SRV_FREE) {
        return STATUS_OK;
    }
    lsp_server_pump(server);
    bool gone = false;
    TRY(drain_messages(workspace, index, out_changed, &gone));
    if (gone) {
        return STATUS_OK;
    }
    check_server_health(workspace, index, out_changed);
    return STATUS_OK;
}

/**
 * return true when at least one server slot is not free.
 */
bool lsp_has_servers(const Workspace* workspace) {
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        if (workspace->lsp.servers[index].state != LSP_SRV_FREE) {
            return true;
        }
    }
    return false;
}

/**
 * populate poll entries for every active server pipe descriptor worth waiting on.
 */
u32 lsp_poll_fds(const Workspace* workspace, PollEntry* out, u32 capacity) {
    u32 count = 0;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &workspace->lsp.servers[index];
        if (server->state == LSP_SRV_FREE) {
            continue;
        }
        for (u32 stream = 0; stream < PROC_STREAM_COUNT; stream += 1U) {
            i32 stream_fd = process_stream_fd(server->proc, static_cast(ProcStream, stream));
            bool wanted = stream_fd >= 0;
            u16 events = PROC_POLL_IN;
            if (stream == static_cast(u32, PROC_STDIN)) {
                wanted = lsp_server_wants_write(server);
                events = PROC_POLL_OUT;
            }
            if (!wanted || count >= capacity) {
                continue;
            }
            out[count] = (PollEntry){
                .fd = stream_fd,
                .events = events,
                .revents = 0,
                .tag = (index << 2) | stream,
            };
            count += 1U;
        }
    }
    return count;
}

/**
 * compute the shortest wait timeout in milliseconds across servers and overlay debounces.
 */
i32 lsp_poll_timeout_ms(const Workspace* workspace) {
    i32 best = -1;
    u64 now = fs_monotonic_ns();
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &workspace->lsp.servers[index];
        if (server->state == LSP_SRV_FREE) {
            continue;
        }
        i32 wait_ms = -1;
        if (lsp_server_has_buffered(server)) {
            wait_ms = 0;
        } else if (server->state == LSP_SRV_STOPPING) {
            wait_ms = narrow_i32(static_cast(u64, HOST_STOPPING_POLL_MS));
        }
        if (server->deadline_ns != 0) {
            u64 left = 0;
            if (server->deadline_ns > now) {
                left = (server->deadline_ns - now) / HOST_NS_PER_MS + 1U;
            }
            i32 until = narrow_i32(min_u64(left, static_cast(u64, INT32_MAX)));
            if (wait_ms < 0 || until < wait_ms) {
                wait_ms = until;
            }
        }
        if (wait_ms >= 0) {
            if (best < 0 || wait_ms < best) {
                best = wait_ms;
            }
        }
    }
    i32 overlay = lfeat_overlay_timeout_ms(workspace);
    if (overlay >= 0) {
        if (best < 0 || overlay < best) {
            best = overlay;
        }
    }
    return best;
}

/**
 * service every active server slot and run debounced overlay ticks.
 */
[[nodiscard]] ExecStatus lsp_handle_poll(Workspace* workspace, bool* out_changed) {
    assert(workspace != nullptr);
    assert(out_changed != nullptr);
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        TRY(service_server(workspace, index, out_changed));
    }
    return lfeat_overlay_tick(workspace);
}

/**
 * run debounced background overlay requests for the current editor view.
 */
[[nodiscard]] ExecStatus lsp_tick(Workspace* workspace) {
    assert(workspace != nullptr);
    return lfeat_overlay_tick(workspace);
}

/**
 * allocate a request id, record version and typed payload, and begin a JSON-RPC request object.
 */
[[nodiscard]] ExecStatus lsp_request_begin(
    Workspace* workspace,
    LspRequestSpec spec,
    LspRequest* request,
    yyjson_mut_val** out_params
) {
    assert(workspace != nullptr);
    *request = (LspRequest){ 0 };
    LspServer* server = lsp_server_of(workspace, spec.buffer);
    LspDoc* document = host_doc_of(workspace, spec.buffer);
    if (server == nullptr || document->state != LSP_DOC_OPEN) {
        return STATUS_ERR_NOT_FOUND;
    }
    LspPendingSpec pending_spec = {
        .kind = spec.kind,
        .buffer = spec.buffer.raw,
        .doc_version = document->version,
        .data = spec.data,
    };
    TRY(lsp_server_add_pending(server, pending_spec, &request->id));
    ExecStatus status =
        lsp_json_begin_request(&request->json, request->id, spec.method, out_params);
    if (status != STATUS_OK) {
        LspPending dropped = { 0 };
        if (request->id != 0) {
            static_cast(void, lsp_server_take_pending(server, request->id, &dropped));
        }
        return status;
    }
    request->server = document->server;
    return STATUS_OK;
}

/**
 * queue an initialized request for sending and release its JSON builder state.
 */
[[nodiscard]] ExecStatus lsp_request_send(Workspace* workspace, LspRequest* request) {
    LspServer* server = host_server_at(workspace, static_cast(u32, request->server) - 1U);
    ExecStatus status = lsp_server_send(server, &request->json);
    if (status != STATUS_OK) {
        lsp_request_abort(workspace, request);
        return status;
    }
    lsp_json_free(&request->json);
    return STATUS_OK;
}

/**
 * drop an unsent request's pending entry and release its JSON builder state.
 */
void lsp_request_abort(Workspace* workspace, LspRequest* request) {
    LspServer* server = host_server_at(workspace, static_cast(u32, request->server) - 1U);
    LspPending dropped = { 0 };
    static_cast(void, lsp_server_take_pending(server, request->id, &dropped));
    lsp_json_free(&request->json);
}

/**
 * cancel an inflight request on the server currently bound to buffer.
 */
[[nodiscard]] ExecStatus lsp_request_cancel(Workspace* workspace, BufferId buffer, u64 id) {
    LspServer* server = lsp_server_of(workspace, buffer);
    if (server == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return lsp_server_cancel(server, id);
}

/**
 * return true when the target buffer still exists and matches the pending request version.
 */
bool lsp_response_current(const Workspace* workspace, const LspPending* pending) {
    BufferId id = { .raw = pending->buffer };
    if (!slab_is_live(workspace->buffers, id.raw)) {
        return false;
    }
    return ws_buffer_const(workspace, id)->lsp.version == pending->doc_version;
}
