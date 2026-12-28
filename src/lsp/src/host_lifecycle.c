/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/host.h"

#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "feature_internal.h"
#include "grammar/grammar.h"
#include "host_internal.h"
#include "lsp/encoding.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/uri.h"
#include "server.h"
#include "syntax/lex.h"

#include <assert.h>
#include <unistd.h>
#include <yyjson.h>

constexpr u32 TRIGGER_CHARS_MAX = 64;

/**
 * publish a prefixed LSP status message to the workspace message log.
 */
static void report_status(Workspace* workspace, ByteSlice language, const char* text) {
    MsgBuf buffer = { 0 };
    msgbuf_append(&buffer, SLICE_LIT("lsp "));
    msgbuf_append(&buffer, language);
    msgbuf_append(&buffer, SLICE_LIT(": "));
    msgbuf_append(&buffer, slice_from_cstr(text));
    msgbuf_publish(workspace, &buffer);
}

/**
 * return the configuration slot index for language, or LSP_CONFIG_NONE when absent.
 */
u32 lsp_config_find(const Lsp* lsp, ByteSlice language) {
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        if (lsp->configs[index].used && slice_eq(host_cfg_lang(&lsp->configs[index]), language)) {
            return index;
        }
    }
    return LSP_CONFIG_NONE;
}

/**
 * find or allocate a configuration slot for language, reporting invalid names or overflow.
 */
static ExecStatus config_slot(Workspace* workspace, ByteSlice language, u32* out_index) {
    if (!grammar_name_valid(language)) {
        ws_set_message(workspace, "lsp: language must be 1-32 letters, digits, '-' or '_'");
        return STATUS_ERR_INVALID;
    }
    u32 slot = lsp_config_find(&workspace->lsp, language);
    if (slot == LSP_CONFIG_NONE) {
        for (u32 index = 0; index < LSP_CONFIGS_MAX && slot == LSP_CONFIG_NONE; index += 1U) {
            if (!workspace->lsp.configs[index].used) {
                slot = index;
            }
        }
        if (slot == LSP_CONFIG_NONE) {
            ws_set_message(workspace, "lsp: too many configured languages");
            return STATUS_ERR_OVERFLOW;
        }
        LspConfig* config = &workspace->lsp.configs[slot];
        config->used = true;
        config->lang_len = narrow_u8(language.len);
        core_memcpy(config->lang, language.ptr, language.len);
    }
    *out_index = slot;
    return STATUS_OK;
}

/**
 * configure the server command for language and resynchronize all open buffers.
 */
[[nodiscard]] ExecStatus lsp_set_server(
    Workspace* workspace,
    ByteSlice language,
    ByteSlice command
) {
    assert(workspace != nullptr);
    if (command.len == 0) {
        ws_set_message(workspace, "usage: lsp <language> <command...>");
        return STATUS_ERR_INVALID;
    }
    u32 slot = 0;
    TRY(config_slot(workspace, language, &slot));
    LspConfig* config = &workspace->lsp.configs[slot];
    config->command.len = 0;
    TRY(heap_buf_append(&config->command, command.ptr, command.len));
    config->crashes = 0;
    return lsp_sync_all(workspace);
}

/**
 * configure workspace root markers for language and resynchronize all open buffers.
 */
[[nodiscard]] ExecStatus lsp_set_root_markers(
    Workspace* workspace,
    ByteSlice language,
    const ByteSlice* markers,
    u32 count
) {
    assert(workspace != nullptr);
    if (count == 0 || count > LSP_MARKERS_MAX) {
        ws_set_message(workspace, "usage: lsp_root <language> <marker...> (at most 8)");
        return STATUS_ERR_INVALID;
    }
    for (u32 index = 0; index < count; index += 1U) {
        if (markers[index].len == 0 || markers[index].len > LSP_MARKER_MAX) {
            ws_set_message(workspace, "lsp_root: marker must be 1-64 bytes");
            return STATUS_ERR_INVALID;
        }
    }
    u32 slot = 0;
    TRY(config_slot(workspace, language, &slot));
    LspConfig* config = &workspace->lsp.configs[slot];
    config->markers.len = 0;
    for (u32 index = 0; index < count; index += 1U) {
        u8 length = narrow_u8(markers[index].len);
        TRY(heap_buf_append(&config->markers, &length, 1));
        TRY(heap_buf_append(&config->markers, markers[index].ptr, markers[index].len));
    }
    return lsp_sync_all(workspace);
}

/**
 * store raw JSON initialization and configuration settings for language.
 */
[[nodiscard]] ExecStatus lsp_set_settings(
    Workspace* workspace,
    ByteSlice language,
    ByteSlice json
) {
    assert(workspace != nullptr);
    u32 slot = 0;
    TRY(config_slot(workspace, language, &slot));
    LspConfig* config = &workspace->lsp.configs[slot];
    config->settings.len = 0;
    return heap_buf_append(&config->settings, json.ptr, json.len);
}

/**
 * clear all configured server commands, root markers, and settings without stopping servers.
 */
void lsp_clear_configs(Workspace* workspace) {
    assert(workspace != nullptr);
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        LspConfig* config = &workspace->lsp.configs[index];
        config->command.len = 0;
        config->markers.len = 0;
        config->settings.len = 0;
        config->crashes = 0;
    }
}

/**
 * test whether directory contains an entry named entry_name using scratch arena storage.
 */
static bool path_has(Arena* scratch, ByteSlice directory, ByteSlice entry_name) {
    ArenaMark mark = arena_mark(scratch);
    void* raw = nullptr;
    bool found = false;
    if (arena_alloc(scratch, directory.len + entry_name.len + 2U, 1, &raw) == STATUS_OK) {
        u8* joined = reinterpret_cast(u8*, raw);
        core_memcpy(joined, directory.ptr, directory.len);
        u64 length = directory.len;
        if (length == 0 || joined[length - 1U] != '/') {
            joined[length] = '/';
            length += 1U;
        }
        core_memcpy(joined + length, entry_name.ptr, entry_name.len);
        FileStat info = { 0 };
        ByteSlice path = slice_from_parts(joined, length + entry_name.len);
        found = fs_stat_path(scratch, path, &info) == STATUS_OK;
    }
    arena_rewind(scratch, mark);
    return found;
}

/**
 * strip the trailing path component from directory while preserving root slash.
 */
static ByteSlice parent_dir(ByteSlice directory) {
    u64 end = directory.len;
    while (end > 1U && directory.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    while (end > 1U && directory.ptr[end - 1U] != '/') {
        end -= 1U;
    }
    while (end > 1U && directory.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    return slice_take(directory, end);
}

/**
 * walk ancestor directories from start looking for entry_name.
 */
static bool walk_for(Arena* scratch, ByteSlice start, ByteSlice entry_name, ByteSlice* out_dir) {
    ByteSlice directory = start;
    for (;;) {
        if (path_has(scratch, directory, entry_name)) {
            *out_dir = directory;
            return true;
        }
        if (directory.len <= 1U) {
            return false;
        }
        directory = parent_dir(directory);
    }
}

/**
 * walk ancestor directories from start looking for any configured root marker.
 */
static bool nearest_marker_dir(
    Arena* scratch,
    ByteSlice start,
    const LspConfig* config,
    ByteSlice* out_dir
) {
    ByteSlice directory = start;
    for (;;) {
        u64 offset = 0;
        while (offset < config->markers.len) {
            u64 length = config->markers.data[offset];
            ByteSlice marker = slice_from_parts(config->markers.data + offset + 1U, length);
            if (path_has(scratch, directory, marker)) {
                *out_dir = directory;
                return true;
            }
            offset += length + 1U;
        }
        if (directory.len <= 1U) {
            return false;
        }
        directory = parent_dir(directory);
    }
}

/**
 * resolve the workspace root directory for file_path using markers, .git, or its parent folder.
 */
[[nodiscard]] ExecStatus lsp_find_root(
    Arena* scratch,
    ByteSlice file_path,
    const LspConfig* config,
    HeapBuf* out_root
) {
    ByteSlice directory = parent_dir(file_path);
    if (directory.len == 0) {
        directory = SLICE_LIT("/");
    }
    ByteSlice root = directory;
    ByteSlice found = slice_empty();
    ByteSlice git = SLICE_LIT(".git");
    if (nearest_marker_dir(scratch, directory, config, &found)) {
        root = found;
    } else if (walk_for(scratch, directory, git, &found)) {
        root = found;
    }
    out_root->len = 0;
    return heap_buf_append(out_root, root.ptr, root.len);
}

/**
 * add a capability object disabling dynamicRegistration under key.
 */
static void add_dynamic_off(yyjson_mut_doc* json_doc, yyjson_mut_val* parent, const char* key) {
    yyjson_mut_val* obj = yyjson_mut_obj_add_obj(json_doc, parent, key);
    yyjson_mut_obj_add_bool(json_doc, obj, "dynamicRegistration", false);
}

/**
 * populate navigation link-capable feature entries inside textDocument capabilities.
 */
static void add_nav_capabilities(yyjson_mut_doc* json_doc, yyjson_mut_val* text) {
    yyjson_mut_val* hover = yyjson_mut_obj_add_obj(json_doc, text, "hover");
    yyjson_mut_obj_add_bool(json_doc, hover, "dynamicRegistration", false);
    yyjson_mut_val* formats = yyjson_mut_obj_add_arr(json_doc, hover, "contentFormat");
    yyjson_mut_arr_add_str(json_doc, formats, "plaintext");
    static const char* const LINKED[] = {
        "definition",
        "declaration",
        "typeDefinition",
        "implementation",
    };
    for (u32 index = 0; index < sizeof(LINKED) / sizeof(LINKED[0]); index += 1U) {
        yyjson_mut_val* nav = yyjson_mut_obj_add_obj(json_doc, text, LINKED[index]);
        yyjson_mut_obj_add_bool(json_doc, nav, "dynamicRegistration", false);
        yyjson_mut_obj_add_bool(json_doc, nav, "linkSupport", true);
    }
    add_dynamic_off(json_doc, text, "references");
    add_dynamic_off(json_doc, text, "inlayHint");
    yyjson_mut_val* symbol = yyjson_mut_obj_add_obj(json_doc, text, "documentSymbol");
    yyjson_mut_obj_add_bool(json_doc, symbol, "dynamicRegistration", false);
    yyjson_mut_obj_add_bool(json_doc, symbol, "hierarchicalDocumentSymbolSupport", true);
}

/**
 * populate completion and signature help entries inside textDocument capabilities.
 */
static void add_assist_capabilities(yyjson_mut_doc* json_doc, yyjson_mut_val* text) {
    yyjson_mut_val* comp = yyjson_mut_obj_add_obj(json_doc, text, "completion");
    yyjson_mut_obj_add_bool(json_doc, comp, "dynamicRegistration", false);
    yyjson_mut_val* item = yyjson_mut_obj_add_obj(json_doc, comp, "completionItem");
    yyjson_mut_obj_add_bool(json_doc, item, "snippetSupport", false);
    yyjson_mut_val* item_formats = yyjson_mut_obj_add_arr(json_doc, item, "documentationFormat");
    yyjson_mut_arr_add_str(json_doc, item_formats, "plaintext");
    yyjson_mut_val* sig = yyjson_mut_obj_add_obj(json_doc, text, "signatureHelp");
    yyjson_mut_obj_add_bool(json_doc, sig, "dynamicRegistration", false);
    yyjson_mut_val* sig_info = yyjson_mut_obj_add_obj(json_doc, sig, "signatureInformation");
    yyjson_mut_val* sig_formats = yyjson_mut_obj_add_arr(json_doc, sig_info, "documentationFormat");
    yyjson_mut_arr_add_str(json_doc, sig_formats, "plaintext");
    yyjson_mut_val* params = yyjson_mut_obj_add_obj(json_doc, sig_info, "parameterInformation");
    yyjson_mut_obj_add_bool(json_doc, params, "labelOffsetSupport", true);
}

/**
 * populate formatting, rename, and code action entries inside textDocument capabilities.
 */
static void add_edit_capabilities(yyjson_mut_doc* json_doc, yyjson_mut_val* text) {
    add_dynamic_off(json_doc, text, "formatting");
    add_dynamic_off(json_doc, text, "rangeFormatting");
    yyjson_mut_val* rename = yyjson_mut_obj_add_obj(json_doc, text, "rename");
    yyjson_mut_obj_add_bool(json_doc, rename, "dynamicRegistration", false);
    yyjson_mut_obj_add_bool(json_doc, rename, "prepareSupport", false);
    yyjson_mut_val* action = yyjson_mut_obj_add_obj(json_doc, text, "codeAction");
    yyjson_mut_obj_add_bool(json_doc, action, "dynamicRegistration", false);
    yyjson_mut_val* literal = yyjson_mut_obj_add_obj(json_doc, action, "codeActionLiteralSupport");
    yyjson_mut_val* kinds = yyjson_mut_obj_add_obj(json_doc, literal, "codeActionKind");
    yyjson_mut_val* values = yyjson_mut_obj_add_arr(json_doc, kinds, "valueSet");
    static const char* const ACTION_KINDS[] = {
        "quickfix",
        "refactor",
        "source",
    };
    for (u32 index = 0; index < sizeof(ACTION_KINDS) / sizeof(ACTION_KINDS[0]); index += 1U) {
        yyjson_mut_arr_add_str(json_doc, values, ACTION_KINDS[index]);
    }
}

/**
 * populate semantic token client capabilities inside textDocument capabilities.
 */
static void add_semantic_capabilities(yyjson_mut_doc* json_doc, yyjson_mut_val* text) {
    yyjson_mut_val* sem = yyjson_mut_obj_add_obj(json_doc, text, "semanticTokens");
    yyjson_mut_obj_add_bool(json_doc, sem, "dynamicRegistration", false);
    yyjson_mut_val* reqs = yyjson_mut_obj_add_obj(json_doc, sem, "requests");
    yyjson_mut_obj_add_bool(json_doc, reqs, "full", true);
    yyjson_mut_val* tok_types = yyjson_mut_arr(json_doc);
    yyjson_mut_obj_add_val(json_doc, sem, "tokenTypes", tok_types);
    static const char* const SEM_TYPES[] = {
        "namespace",     "type",      "class",    "enum",     "interface",  "struct",
        "typeParameter", "parameter", "variable", "property", "enumMember", "event",
        "function",      "method",    "macro",    "keyword",  "modifier",   "comment",
        "string",        "number",    "regexp",   "operator", "decorator",
    };
    for (u32 index = 0; index < sizeof(SEM_TYPES) / sizeof(SEM_TYPES[0]); index += 1U) {
        yyjson_mut_arr_add_str(json_doc, tok_types, SEM_TYPES[index]);
    }
    yyjson_mut_obj_add_arr(json_doc, sem, "tokenModifiers");
    yyjson_mut_val* sem_formats = yyjson_mut_arr(json_doc);
    yyjson_mut_obj_add_val(json_doc, sem, "formats", sem_formats);
    yyjson_mut_arr_add_str(json_doc, sem_formats, "relative");
    yyjson_mut_obj_add_bool(json_doc, sem, "overlappingTokenSupport", false);
    yyjson_mut_obj_add_bool(json_doc, sem, "multilineTokenSupport", false);
}

/**
 * parse and attach configured initializationOptions JSON onto initialize params when present.
 */
static ExecStatus add_init_options(LspJson* message, yyjson_mut_val* params, HeapBuf* settings) {
    if (settings->len == 0) {
        return STATUS_OK;
    }
    yyjson_doc* parsed = yyjson_read_opts(
        reinterpret_cast(char*, settings->data), static_cast(usize, settings->len),
        YYJSON_READ_NOFLAG, lsp_json_alc(), nullptr
    );
    if (parsed == nullptr) {
        return STATUS_OK;
    }
    yyjson_mut_val* copy = yyjson_val_mut_copy(message->doc, yyjson_doc_get_root(parsed));
    yyjson_doc_free(parsed);
    if (copy == nullptr) {
        return STATUS_ERR_OOM;
    }
    if (!yyjson_mut_obj_add_val(message->doc, params, "initializationOptions", copy)) {
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

/**
 * fill clientInfo, rootUri, workspaceFolders, and capability objects in initialize params.
 */
static ExecStatus populate_initialize_params(
    LspJson* message,
    yyjson_mut_val* params,
    ByteSlice root,
    ByteSlice root_uri
) {
    yyjson_mut_doc* json_doc = message->doc;
    yyjson_mut_obj_add_sint(json_doc, params, "processId", static_cast(i64, getpid()));
    yyjson_mut_val* info = yyjson_mut_obj_add_obj(json_doc, params, "clientInfo");
    yyjson_mut_obj_add_str(json_doc, info, "name", "novus");
    yyjson_mut_obj_add_str(json_doc, info, "version", "0.1.0");
    TRY(lsp_json_obj_add_str(message, params, "rootUri", root_uri));
    yyjson_mut_val* folders = yyjson_mut_obj_add_arr(json_doc, params, "workspaceFolders");
    yyjson_mut_val* folder = yyjson_mut_arr_add_obj(json_doc, folders);
    TRY(lsp_json_obj_add_str(message, folder, "uri", root_uri));
    u64 slash = 0;
    for (u64 index = 0; index < root.len; index += 1U) {
        if (root.ptr[index] == '/') {
            slash = index + 1U;
        }
    }
    TRY(lsp_json_obj_add_str(message, folder, "name", slice_drop(root, slash)));
    yyjson_mut_val* caps = yyjson_mut_obj_add_obj(json_doc, params, "capabilities");
    yyjson_mut_val* general = yyjson_mut_obj_add_obj(json_doc, caps, "general");
    yyjson_mut_val* encs = yyjson_mut_obj_add_arr(json_doc, general, "positionEncodings");
    yyjson_mut_arr_add_str(json_doc, encs, "utf-8");
    yyjson_mut_arr_add_str(json_doc, encs, "utf-16");
    yyjson_mut_val* ws_cap = yyjson_mut_obj_add_obj(json_doc, caps, "workspace");
    yyjson_mut_obj_add_bool(json_doc, ws_cap, "workspaceFolders", true);
    yyjson_mut_obj_add_bool(json_doc, ws_cap, "configuration", true);
    yyjson_mut_obj_add_bool(json_doc, ws_cap, "applyEdit", true);
    yyjson_mut_val* wedit = yyjson_mut_obj_add_obj(json_doc, ws_cap, "workspaceEdit");
    yyjson_mut_obj_add_bool(json_doc, wedit, "documentChanges", true);
    yyjson_mut_val* text = yyjson_mut_obj_add_obj(json_doc, caps, "textDocument");
    yyjson_mut_val* sync = yyjson_mut_obj_add_obj(json_doc, text, "synchronization");
    yyjson_mut_obj_add_bool(json_doc, sync, "dynamicRegistration", false);
    yyjson_mut_obj_add_bool(json_doc, sync, "willSave", false);
    yyjson_mut_obj_add_bool(json_doc, sync, "willSaveWaitUntil", false);
    yyjson_mut_obj_add_bool(json_doc, sync, "didSave", true);
    add_nav_capabilities(json_doc, text);
    add_assist_capabilities(json_doc, text);
    add_edit_capabilities(json_doc, text);
    add_semantic_capabilities(json_doc, text);
    yyjson_mut_val* diag = yyjson_mut_obj_add_obj(json_doc, text, "publishDiagnostics");
    yyjson_mut_obj_add_bool(json_doc, diag, "relatedInformation", false);
    yyjson_mut_obj_add_bool(json_doc, diag, "versionSupport", true);
    yyjson_mut_obj_add_str(json_doc, params, "trace", "off");
    return STATUS_OK;
}

/**
 * send the LSP initialize request for server slot index and arm its handshake deadline.
 */
static ExecStatus send_initialize(Workspace* workspace, u32 index) {
    LspServer* server = host_server_at(workspace, index);
    HeapBuf root_uri = { 0 };
    heap_buf_init(&root_uri);
    ExecStatus status = lsp_uri_from_path(host_heap_slice(&server->root), &root_uri);
    u64 id = 0;
    if (status == STATUS_OK) {
        LspPendingSpec spec = { .kind = LSP_REQ_INITIALIZE, .data = lsp_pending_none() };
        status = lsp_server_add_pending(server, spec, &id);
    }
    LspJson message = { 0 };
    yyjson_mut_val* params = nullptr;
    if (status == STATUS_OK) {
        status = lsp_json_begin_request(&message, id, SLICE_LIT("initialize"), &params);
    }
    if (status == STATUS_OK) {
        status = populate_initialize_params(
            &message, params, host_heap_slice(&server->root), host_heap_slice(&root_uri)
        );
    }
    if (status == STATUS_OK) {
        status = add_init_options(&message, params, &server->settings);
    }
    if (status == STATUS_OK) {
        status = lsp_server_send(server, &message);
    }
    lsp_json_free(&message);
    heap_buf_destroy(&root_uri);
    if (status == STATUS_OK) {
        server->deadline_ns =
            fs_monotonic_ns() + static_cast(u64, LSP_INIT_TIMEOUT_MS) * HOST_NS_PER_MS;
    }
    return status;
}

/**
 * start a server process for config_index and root directory, returning the assigned slot index.
 */
[[nodiscard]] ExecStatus host_start_server(
    Workspace* workspace,
    u32 config_index,
    ByteSlice root,
    u32* out_index
) {
    LspConfig* config = &workspace->lsp.configs[config_index];
    u32 slot = LSP_SERVERS_MAX;
    for (u32 index = 0; index < LSP_SERVERS_MAX && slot == LSP_SERVERS_MAX; index += 1U) {
        if (workspace->lsp.servers[index].state == LSP_SRV_FREE) {
            slot = index;
        }
    }
    if (slot == LSP_SERVERS_MAX) {
        ws_set_message(workspace, "lsp: too many running servers");
        return STATUS_ERR_BUSY;
    }
    LspServer* server = host_server_at(workspace, slot);
    ExecStatus status = lsp_server_start(server, host_heap_slice(&config->command), root);
    if (status != STATUS_OK) {
        if (status != STATUS_ERR_OOM) {
            report_status(workspace, host_cfg_lang(config), "cannot start the server process");
        }
        return status;
    }
    server->config = config_index;
    status = heap_buf_append(&server->root, root.ptr, root.len);
    if (status == STATUS_OK) {
        status = heap_buf_append(&server->command, config->command.data, config->command.len);
    }
    if (status == STATUS_OK) {
        status = heap_buf_append(&server->settings, config->settings.data, config->settings.len);
    }
    if (status == STATUS_OK) {
        server->started_ns = fs_monotonic_ns();
        config->last_start_ns = server->started_ns;
        status = send_initialize(workspace, slot);
    }
    if (status != STATUS_OK) {
        lsp_server_release(server);
        return status;
    }
    *out_index = slot;
    return STATUS_OK;
}

/**
 * return true when crash retry policy allows starting a new instance for config.
 */
bool host_starts_allowed(const LspConfig* config) {
    if (config->crashes == 0) {
        return true;
    }
    if (config->crashes >= LSP_CRASH_RETRY_MAX) {
        return false;
    }
    return fs_monotonic_ns() - config->last_start_ns >= LSP_RESTART_BACKOFF_NS;
}

/**
 * find a live non-stopping server matching config_index and root path, or LSP_SERVERS_MAX.
 */
u32 host_find_server(const Workspace* workspace, u32 config_index, ByteSlice root) {
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &workspace->lsp.servers[index];
        bool active = server->state != LSP_SRV_FREE && server->state != LSP_SRV_STOPPING;
        if (active && server->config == config_index) {
            if (slice_eq(host_heap_slice(&server->root), root)) {
                return index;
            }
        }
    }
    return LSP_SERVERS_MAX;
}

/**
 * format the child process exit code or signal into caller-provided storage.
 */
static ByteSlice exit_text(const ChildProcess* process, u8* storage, u32 capacity) {
    MsgBuf buffer = { 0 };
    ProcExit exit_info = process_exit_status(process);
    if (exit_info.kind == PROC_EXIT_NORMAL) {
        msgbuf_append(&buffer, SLICE_LIT("exit "));
    } else {
        msgbuf_append(&buffer, SLICE_LIT("signal "));
    }
    msgbuf_append_u64(&buffer, exit_info.value);
    u64 length = min_u64(buffer.len, capacity);
    core_memcpy(storage, buffer.data, length);
    return slice_from_parts(storage, length);
}

/**
 * publish an unexpected server termination message matching reason.
 */
static void report_death(
    Workspace* workspace,
    const LspConfig* config,
    const LspServer* server,
    HostDeathKind reason
) {
    u8 storage[32];
    MsgBuf buffer = { 0 };
    msgbuf_append(&buffer, SLICE_LIT("lsp "));
    msgbuf_append(&buffer, host_cfg_lang(config));
    switch (reason) {
    case HOST_DEATH_EXITED:
        msgbuf_append(&buffer, SLICE_LIT(": server exited ("));
        msgbuf_append(&buffer, exit_text(server->proc, storage, sizeof(storage)));
        msgbuf_append(&buffer, SLICE_LIT("); see :lsp-info"));
        break;
    case HOST_DEATH_PROTOCOL:
        msgbuf_append(&buffer, SLICE_LIT(": protocol error, server stopped"));
        break;
    case HOST_DEATH_TIMEOUT:
        msgbuf_append(&buffer, SLICE_LIT(": initialize timed out"));
        break;
    case HOST_DEATH_REJECTED:
        msgbuf_append(&buffer, SLICE_LIT(": server rejected initialize"));
        break;
    }
    msgbuf_publish(workspace, &buffer);
}

/**
 * mark a server slot terminated, report unexpected deaths, unbind documents, and release state.
 */
void host_server_gone(Workspace* workspace, u32 index, HostDeathKind reason) {
    LspServer* server = host_server_at(workspace, index);
    LspConfig* config = &workspace->lsp.configs[server->config];
    bool expected = server->state == LSP_SRV_STOPPING;
    static_cast(void, lsp_server_transition(&server->state, LSP_SRV_EVT_EXITED));
    if (!process_is_reaped(server->proc)) {
        process_terminate(server->proc, PROC_TERM_GRACE_MS);
    }
    if (!expected) {
        u32 next_crashes = min_u32(static_cast(u32, config->crashes) + 1U, UINT8_MAX);
        config->crashes = narrow_u8(next_crashes);
        report_death(workspace, config, server, reason);
    }
    lfeat_server_gone(workspace, index);
    host_unbind_all(workspace, index, !expected);
    lsp_server_release(server);
}

/**
 * map server capability booleans and provider objects into LSP_CAP_* bit flags.
 */
static u32 counted_caps(yyjson_val* caps) {
    static const struct {
        const char* key;
        u32 bit;
    } PROVIDERS[] = {
        { "hoverProvider", LSP_CAP_HOVER },
        { "definitionProvider", LSP_CAP_DEFINITION },
        { "declarationProvider", LSP_CAP_DECLARATION },
        { "typeDefinitionProvider", LSP_CAP_TYPE_DEFINITION },
        { "implementationProvider", LSP_CAP_IMPLEMENTATION },
        { "referencesProvider", LSP_CAP_REFERENCES },
        { "completionProvider", LSP_CAP_COMPLETION },
        { "signatureHelpProvider", LSP_CAP_SIGNATURE },
        { "documentFormattingProvider", LSP_CAP_FORMATTING },
        { "documentRangeFormattingProvider", LSP_CAP_RANGE_FORMATTING },
        { "renameProvider", LSP_CAP_RENAME },
        { "codeActionProvider", LSP_CAP_CODE_ACTION },
        { "inlayHintProvider", LSP_CAP_INLAY_HINT },
        { "documentSymbolProvider", LSP_CAP_DOCUMENT_SYMBOL },
    };
    u32 bits = 0;
    for (u32 index = 0; index < sizeof(PROVIDERS) / sizeof(PROVIDERS[0]); index += 1U) {
        yyjson_val* value = lsp_json_get(caps, PROVIDERS[index].key);
        if (yyjson_is_obj(value)) {
            bits |= PROVIDERS[index].bit;
        } else if (yyjson_is_bool(value) && yyjson_get_bool(value)) {
            bits |= PROVIDERS[index].bit;
        }
    }
    return bits;
}

/**
 * parse textDocumentSync mode and save notification preferences from server capabilities.
 */
static bool read_sync(LspServer* server, yyjson_val* caps) {
    server->sync = LSP_SYNC_NONE;
    server->save_notify = false;
    server->save_text = false;
    yyjson_val* sync = lsp_json_get(caps, "textDocumentSync");
    u32 kind = 0;
    if (yyjson_is_obj(sync)) {
        yyjson_val* change = lsp_json_get(sync, "change");
        if (change != nullptr && !lsp_json_u32(change, &kind)) {
            return false;
        }
        yyjson_val* save = lsp_json_get(sync, "save");
        if (yyjson_is_obj(save)) {
            server->save_notify = true;
        } else {
            server->save_notify = yyjson_is_bool(save) && yyjson_get_bool(save);
        }
        server->save_text = yyjson_get_bool(lsp_json_get(save, "includeText"));
    } else if (sync != nullptr && !lsp_json_u32(sync, &kind)) {
        return false;
    } else if (sync != nullptr) {
        server->save_notify = true;
    }
    if (kind > 2U) {
        return false;
    }
    if (kind == 2U) {
        server->sync = LSP_SYNC_INCREMENTAL;
    } else if (kind == 1U) {
        server->sync = LSP_SYNC_FULL;
    }
    return true;
}

/**
 * copy length-prefixed completion or signature trigger strings into out.
 */
static ExecStatus read_triggers(HeapBuf* out, yyjson_val* list) {
    out->len = 0;
    if (!yyjson_is_arr(list)) {
        return STATUS_OK;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(list);
    yyjson_val* item = nullptr;
    u32 taken = 0;
    while (taken < TRIGGER_CHARS_MAX && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
        ByteSlice text = lsp_json_slice(item);
        if (text.len == 0 || text.len > 4U) {
            continue;
        }
        u8 length = narrow_u8(text.len);
        TRY(heap_buf_append(out, &length, 1));
        TRY(heap_buf_append(out, text.ptr, text.len));
        taken += 1U;
    }
    return STATUS_OK;
}

/**
 * map an LSP semantic token type name to the editor's syntax TokenKind.
 */
static TokenKind sem_token_kind(ByteSlice name) {
    static const struct {
        const char* name;
        TokenKind kind;
    } MAP[] = {
        { "comment", TOKEN_COMMENT },
        { "string", TOKEN_STRING },
        { "character", TOKEN_STRING },
        { "regexp", TOKEN_STRING },
        { "escapeSequence", TOKEN_STRING },
        { "formatSpecifier", TOKEN_STRING },
        { "number", TOKEN_NUMBER },
        { "keyword", TOKEN_KEYWORD },
        { "modifier", TOKEN_KEYWORD },
        { "selfKeyword", TOKEN_KEYWORD },
        { "lifetime", TOKEN_KEYWORD },
        { "type", TOKEN_TYPE },
        { "class", TOKEN_TYPE },
        { "enum", TOKEN_TYPE },
        { "interface", TOKEN_TYPE },
        { "struct", TOKEN_TYPE },
        { "typeParameter", TOKEN_TYPE },
        { "namespace", TOKEN_TYPE },
        { "builtinType", TOKEN_TYPE },
        { "typeAlias", TOKEN_TYPE },
        { "union", TOKEN_TYPE },
        { "selfTypeKeyword", TOKEN_TYPE },
        { "function", TOKEN_FUNCTION },
        { "method", TOKEN_FUNCTION },
        { "macro", TOKEN_FUNCTION },
        { "variable", TOKEN_VARIABLE },
        { "parameter", TOKEN_VARIABLE },
        { "constParameter", TOKEN_VARIABLE },
        { "property", TOKEN_PROPERTY },
        { "enumMember", TOKEN_PROPERTY },
        { "event", TOKEN_PROPERTY },
        { "decorator", TOKEN_PROPERTY },
        { "attribute", TOKEN_PROPERTY },
        { "operator", TOKEN_OPERATOR },
        { "arithmetic", TOKEN_OPERATOR },
        { "bitwise", TOKEN_OPERATOR },
        { "comparison", TOKEN_OPERATOR },
        { "logical", TOKEN_OPERATOR },
        { "boolean", TOKEN_CONSTANT },
        { "label", TOKEN_CONSTANT },
    };
    for (u32 index = 0; index < sizeof(MAP) / sizeof(MAP[0]); index += 1U) {
        if (slice_eq(name, slice_from_cstr(MAP[index].name))) {
            return MAP[index].kind;
        }
    }
    return TOKEN_PLAIN;
}

/**
 * record semanticTokens full capability and token type legend on server.
 */
static void read_semantic_tokens(LspServer* server, yyjson_val* caps) {
    server->sem_legend_len = 0;
    yyjson_val* sem = lsp_json_get(caps, "semanticTokensProvider");
    yyjson_val* full = lsp_json_get(sem, "full");
    bool supported = yyjson_is_obj(full);
    if (!supported) {
        supported = yyjson_is_bool(full) && yyjson_get_bool(full);
    }
    if (!supported) {
        return;
    }
    server->caps |= LSP_CAP_SEMANTIC_TOKENS;
    yyjson_val* types = lsp_json_get(lsp_json_get(sem, "legend"), "tokenTypes");
    if (!yyjson_is_arr(types)) {
        return;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(types);
    yyjson_val* item = nullptr;
    while (server->sem_legend_len < LSP_SEM_LEGEND_MAX) {
        item = yyjson_arr_iter_next(&iter);
        if (item == nullptr) {
            break;
        }
        server->sem_legend[server->sem_legend_len] =
            static_cast(u8, sem_token_kind(lsp_json_slice(item)));
        server->sem_legend_len += 1U;
    }
}

/**
 * parse server initialize capabilities, sync mode, triggers, and semantic token legend.
 */
bool host_read_capabilities(LspServer* server, yyjson_val* result) {
    yyjson_val* caps = lsp_json_get(result, "capabilities");
    server->enc = LSP_ENC_UTF16;
    server->caps = 0;
    server->sem_legend_len = 0;
    if (!yyjson_is_obj(caps)) {
        return false;
    }
    yyjson_val* enc = lsp_json_get(caps, "positionEncoding");
    if (enc != nullptr && !lsp_encoding_from_name(lsp_json_slice(enc), &server->enc)) {
        return false;
    }
    if (!read_sync(server, caps)) {
        return false;
    }
    server->caps = counted_caps(caps);
    read_semantic_tokens(server, caps);
    yyjson_val* comp = lsp_json_get(caps, "completionProvider");
    yyjson_val* sig = lsp_json_get(caps, "signatureHelpProvider");
    if (read_triggers(&server->completion_triggers, lsp_json_get(comp, "triggerCharacters"))
        != STATUS_OK) {
        return false;
    }
    if (read_triggers(&server->signature_triggers, lsp_json_get(sig, "triggerCharacters"))
        != STATUS_OK) {
        return false;
    }
    ByteSlice name = lsp_json_slice(lsp_json_get(lsp_json_get(result, "serverInfo"), "name"));
    server->name.len = 0;
    return heap_buf_append(&server->name, name.ptr, min_u64(name.len, 64U)) == STATUS_OK;
}

/**
 * queue the LSP initialized notification on server.
 */
[[nodiscard]] ExecStatus host_send_initialized(LspServer* server) {
    LspJson message = { 0 };
    yyjson_mut_val* params = nullptr;
    ExecStatus status = lsp_json_begin_notification(&message, SLICE_LIT("initialized"), &params);
    if (status == STATUS_OK) {
        status = lsp_server_send(server, &message);
    }
    lsp_json_free(&message);
    return status;
}

/**
 * queue the LSP exit notification on server and record exit_sent.
 */
[[nodiscard]] ExecStatus host_send_exit(LspServer* server) {
    LspJson message = { 0 };
    yyjson_mut_val* params = nullptr;
    ExecStatus status = lsp_json_begin_notification(&message, SLICE_LIT("exit"), &params);
    if (status == STATUS_OK) {
        status = lsp_server_send(server, &message);
    }
    lsp_json_free(&message);
    server->exit_sent = true;
    return status;
}

/**
 * detach all documents attached to server slot index, sending didClose when handshaken.
 */
static void close_bound_docs(Workspace* workspace, u32 index, bool handshaken) {
    LspServer* server = host_server_at(workspace, index);
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        LspDoc* document = host_doc_of(workspace, id);
        if (!host_doc_on(document, index)) {
            continue;
        }
        if (handshaken && document->state == LSP_DOC_OPEN) {
            static_cast(void, host_send_did_close(workspace, id, server));
        }
        host_unbind_doc(document, false);
    }
}

/**
 * send an LSP shutdown request to a running server and pump outbound bytes.
 */
static ExecStatus send_shutdown_request(LspServer* server) {
    u64 id = 0;
    LspPendingSpec spec = { .kind = LSP_REQ_SHUTDOWN, .data = lsp_pending_none() };
    ExecStatus status = lsp_server_add_pending(server, spec, &id);
    LspJson message = { 0 };
    yyjson_mut_val* params = nullptr;
    if (status == STATUS_OK) {
        status = lsp_json_begin_request(&message, id, SLICE_LIT("shutdown"), &params);
    }
    if (status == STATUS_OK) {
        static_cast(void, yyjson_mut_obj_remove_key(message.root, "params"));
        status = lsp_server_send(server, &message);
    }
    lsp_json_free(&message);
    server->shutdown_sent = true;
    lsp_server_pump(server);
    return status;
}

/**
 * transition a live server to stopping, close bound documents, and initiate shutdown.
 */
static ExecStatus begin_stop(Workspace* workspace, u32 index, u64 deadline_ns) {
    LspServer* server = host_server_at(workspace, index);
    bool handshaken = server->state == LSP_SRV_RUNNING;
    if (lsp_server_transition(&server->state, LSP_SRV_EVT_STOP) != STATUS_OK) {
        return STATUS_OK;
    }
    close_bound_docs(workspace, index, handshaken);
    server->deadline_ns = deadline_ns;
    if (!handshaken) {
        process_signal_term(server->proc);
        return STATUS_OK;
    }
    return send_shutdown_request(server);
}

/**
 * begin graceful shutdown for servers matching language, or all servers when empty.
 */
void lsp_stop(Workspace* workspace, ByteSlice language) {
    assert(workspace != nullptr);
    u64 deadline = fs_monotonic_ns() + static_cast(u64, LSP_SHUTDOWN_MS) * HOST_NS_PER_MS;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &workspace->lsp.servers[index];
        if (server->state == LSP_SRV_FREE) {
            continue;
        }
        bool matches = language.len == 0 || slice_eq(host_server_lang(workspace, server), language);
        if (matches) {
            static_cast(void, begin_stop(workspace, index, deadline));
        }
    }
}

/**
 * stop servers matching language (or all when empty), clear crash counters, and resync buffers.
 */
[[nodiscard]] ExecStatus lsp_restart(Workspace* workspace, ByteSlice language) {
    assert(workspace != nullptr);
    lsp_stop(workspace, language);
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        LspConfig* config = &workspace->lsp.configs[index];
        if (!config->used) {
            continue;
        }
        if (language.len == 0 || slice_eq(host_cfg_lang(config), language)) {
            config->crashes = 0;
        }
    }
    return lsp_sync_all(workspace);
}

/**
 * restart running servers whose command or settings differ from current configuration.
 */
[[nodiscard]] ExecStatus lsp_restart_changed(Workspace* workspace) {
    assert(workspace != nullptr);
    u64 deadline = fs_monotonic_ns() + static_cast(u64, LSP_SHUTDOWN_MS) * HOST_NS_PER_MS;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &workspace->lsp.servers[index];
        if (server->state == LSP_SRV_FREE || server->state == LSP_SRV_STOPPING) {
            continue;
        }
        const LspConfig* config = &workspace->lsp.configs[server->config];
        bool same_cmd =
            slice_eq(host_heap_slice(&server->command), host_heap_slice(&config->command));
        bool same_cfg =
            slice_eq(host_heap_slice(&server->settings), host_heap_slice(&config->settings));
        if (!same_cmd || !same_cfg) {
            static_cast(void, begin_stop(workspace, index, deadline));
        }
    }
    return lsp_sync_all(workspace);
}

/**
 * shut down every running server within budget_ms, then force-release any survivors.
 */
void lsp_shutdown_all(Workspace* workspace, u32 budget_ms) {
    assert(workspace != nullptr);
    u64 start = fs_monotonic_ns();
    u64 deadline = start + static_cast(u64, budget_ms) * HOST_NS_PER_MS;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        static_cast(void, begin_stop(workspace, index, deadline));
    }
    while (lsp_has_servers(workspace) && fs_monotonic_ns() < deadline) {
        PollEntry entries[LSP_POLL_CAP];
        u32 count = lsp_poll_fds(workspace, entries, LSP_POLL_CAP);
        i32 timeout = lsp_poll_timeout_ms(workspace);
        if (timeout < 0) {
            timeout = narrow_i32(static_cast(u64, HOST_STOPPING_POLL_MS));
        }
        bool expired = false;
        if (poll_wait(entries, count, timeout, &expired) != STATUS_OK) {
            break;
        }
        bool changed = false;
        if (lsp_handle_poll(workspace, &changed) != STATUS_OK) {
            break;
        }
    }
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        LspServer* server = host_server_at(workspace, index);
        if (server->state != LSP_SRV_FREE) {
            host_unbind_all(workspace, index, false);
            lsp_server_release(server);
        }
    }
}

/**
 * initialize configuration and server slots to empty state.
 */
void lsp_init(Lsp* lsp) {
    assert(lsp != nullptr);
    *lsp = (Lsp){ 0 };
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        heap_buf_init(&lsp->configs[index].command);
        heap_buf_init(&lsp->configs[index].markers);
        heap_buf_init(&lsp->configs[index].settings);
    }
}

/**
 * terminate all running servers and release every owned allocation.
 */
void lsp_destroy(Lsp* lsp) {
    assert(lsp != nullptr);
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        if (lsp->servers[index].state != LSP_SRV_FREE) {
            lsp_server_release(&lsp->servers[index]);
        }
    }
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        heap_buf_destroy(&lsp->configs[index].command);
        heap_buf_destroy(&lsp->configs[index].markers);
        heap_buf_destroy(&lsp->configs[index].settings);
    }
}

/**
 * return true when the build includes live LSP protocol support.
 */
bool lsp_supported(void) {
    return true;
}

/**
 * return the running server bound to buffer, or null when unbound or not ready.
 */
LspServer* lsp_server_of(Workspace* workspace, BufferId buffer) {
    LspDoc* document = host_doc_of(workspace, buffer);
    if (document->server == 0) {
        return nullptr;
    }
    LspServer* server = host_server_at(workspace, static_cast(u32, document->server) - 1U);
    if (server->state != LSP_SRV_RUNNING) {
        return nullptr;
    }
    return server;
}
