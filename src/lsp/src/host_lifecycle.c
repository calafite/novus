/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-29
 */
#include "lsp/host.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "feature_internal.h"
#include "grammar/grammar.h"
#include "host_internal.h"
#include "json.h"
#include "lsp/encoding.h"
#include "lsp/lsp.h"
#include "lsp_test_internal.h"
#include "server.h"
#include "syntax/lex.h"
#include "uri.h"

#include <assert.h>
#include <unistd.h>
#include <yyjson.h>

#ifndef NOVUS_VERSION
#define NOVUS_VERSION "unknown"
#endif

static constexpr u32 TRIGGER_CHARS_MAX = 64;

/**
 * lazily allocate a ByteBuffer owned by allocator when slot is null.
 */
static ExecStatus ensure_buf(Allocator allocator, ByteBuffer** slot) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * publish a prefixed LSP status message through the host ui port.
 */
static void report_status(const Lsp* lsp, ByteSlice language, const char* text) {
    HostMsgBuf buffer = { 0 };
    host_msg_append(&buffer, SLICE_LIT("lsp "));
    host_msg_append(&buffer, language);
    host_msg_append(&buffer, SLICE_LIT(": "));
    host_msg_append(&buffer, slice_from_cstr(text));
    host_msg_publish(lsp, &buffer);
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
static ExecStatus config_slot(Lsp* lsp, ByteSlice language, u32* out_index) {
    if (!grammar_name_valid(language)) {
        host_say(lsp, "lsp: language must be 1-32 letters, digits, '-' or '_'");
        return STATUS_ERR_INVALID;
    }
    u32 slot = lsp_config_find(lsp, language);
    if (slot == LSP_CONFIG_NONE) {
        for (u32 index = 0; index < LSP_CONFIGS_MAX && slot == LSP_CONFIG_NONE; index += 1U) {
            if (!lsp->configs[index].used) {
                slot = index;
            }
        }
        if (slot == LSP_CONFIG_NONE) {
            host_say(lsp, "lsp: too many configured languages");
            return STATUS_ERR_OVERFLOW;
        }
        LspConfig* config = &lsp->configs[slot];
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
[[nodiscard]] ExecStatus lsp_set_server(Lsp* lsp, ByteSlice language, ByteSlice command) {
    assert(lsp != nullptr);
    if (command.len == 0) {
        host_say(lsp, "usage: lsp <language> <command...>");
        return STATUS_ERR_INVALID;
    }
    u32 slot = 0;
    TRY(config_slot(lsp, language, &slot));
    LspConfig* config = &lsp->configs[slot];
    TRY(ensure_buf(lsp->allocator, &config->command));
    byte_buffer_clear(config->command);
    TRY(byte_buffer_append(config->command, command));
    config->crashes = 0;
    return lsp_sync_all(lsp);
}

/**
 * configure workspace root markers for language and resynchronize all open buffers.
 */
[[nodiscard]] ExecStatus lsp_set_markers(
    Lsp* lsp,
    ByteSlice language,
    const ByteSlice* markers,
    u32 count
) {
    assert(lsp != nullptr);
    if (count == 0 || count > LSP_MARKERS_MAX) {
        host_say(lsp, "usage: lsp_root <language> <marker...> (at most 8)");
        return STATUS_ERR_INVALID;
    }
    for (u32 index = 0; index < count; index += 1U) {
        if (markers[index].len == 0 || markers[index].len > LSP_MARKER_MAX) {
            host_say(lsp, "lsp_root: marker must be 1-64 bytes");
            return STATUS_ERR_INVALID;
        }
    }
    u32 slot = 0;
    TRY(config_slot(lsp, language, &slot));
    LspConfig* config = &lsp->configs[slot];
    TRY(ensure_buf(lsp->allocator, &config->markers));
    byte_buffer_clear(config->markers);
    for (u32 index = 0; index < count; index += 1U) {
        u8 length = narrow_u8(markers[index].len);
        TRY(byte_buffer_append(config->markers, slice_from_parts(&length, 1)));
        TRY(byte_buffer_append(config->markers, markers[index]));
    }
    return lsp_sync_all(lsp);
}

/**
 * store raw JSON initialization and configuration settings for language.
 */
[[nodiscard]] ExecStatus lsp_set_settings(Lsp* lsp, ByteSlice language, ByteSlice json) {
    assert(lsp != nullptr);
    u32 slot = 0;
    TRY(config_slot(lsp, language, &slot));
    LspConfig* config = &lsp->configs[slot];
    TRY(ensure_buf(lsp->allocator, &config->settings));
    byte_buffer_clear(config->settings);
    return byte_buffer_append(config->settings, json);
}

/**
 * clear all configured server commands, root markers, and settings without stopping servers.
 */
void lsp_clear_configs(Lsp* lsp) {
    assert(lsp != nullptr);
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        LspConfig* config = &lsp->configs[index];
        byte_buffer_clear(config->command);
        byte_buffer_clear(config->markers);
        byte_buffer_clear(config->settings);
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
    ByteSlice markers = byte_buffer_slice(config->markers);
    for (;;) {
        u64 offset = 0;
        while (offset < markers.len) {
            u64 length = markers.ptr[offset];
            ByteSlice marker = slice_from_parts(markers.ptr + offset + 1U, length);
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
    ByteBuffer* out_root
) {
    ByteSlice directory = parent_dir(file_path);
    if (directory.len == 0) {
        directory = SLICE_LIT("/");
    }
    ByteSlice root = directory;
    ByteSlice found = slice_empty();
    ByteSlice git = SLICE_LIT(".git");
    bool found_root = nearest_marker_dir(scratch, directory, config, &found);
    if (!found_root) {
        found_root = walk_for(scratch, directory, git, &found);
    }
    if (found_root) {
        root = found;
    }
    byte_buffer_clear(out_root);
    return byte_buffer_append(out_root, root);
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
static ExecStatus add_init_options(LspJson* message, yyjson_mut_val* params, ByteBuffer* settings) {
    u64 length = byte_buffer_length(settings);
    if (length == 0) {
        return STATUS_OK;
    }
    yyjson_doc* parsed = yyjson_read_opts(
        reinterpret_cast(char*, byte_buffer_mutable_data(settings)), static_cast(usize, length),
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
    yyjson_mut_obj_add_str(json_doc, info, "version", NOVUS_VERSION);
    TRY(lsp_json_add_text(message, params, "rootUri", root_uri));
    yyjson_mut_val* folders = yyjson_mut_obj_add_arr(json_doc, params, "workspaceFolders");
    yyjson_mut_val* folder = yyjson_mut_arr_add_obj(json_doc, folders);
    TRY(lsp_json_add_text(message, folder, "uri", root_uri));
    u64 slash = 0;
    for (u64 index = 0; index < root.len; index += 1U) {
        if (root.ptr[index] == '/') {
            slash = index + 1U;
        }
    }
    TRY(lsp_json_add_text(message, folder, "name", slice_drop(root, slash)));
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
static ExecStatus send_initialize(Lsp* lsp, u32 index) {
    LspServer* server = host_server_at(lsp, index);
    ByteBuffer* root_uri = nullptr;
    TRY(byte_buffer_create(lsp->allocator, 0, &root_uri));
    ByteSlice root_slice = byte_buffer_slice(server->root);
    ExecStatus status = lsp_uri_from_path(root_slice, root_uri);
    u64 id = 0;
    if (status == STATUS_OK) {
        LspPendingSpec spec = { .kind = LSP_REQ_INITIALIZE, .data = lsp_pending_none() };
        status = lsp_server_add_pending(server, spec, &id);
    }
    LspJson message = { 0 };
    yyjson_mut_val* params = nullptr;
    if (status == STATUS_OK) {
        status = lsp_json_request(&message, id, SLICE_LIT("initialize"), &params);
    }
    if (status == STATUS_OK) {
        status =
            populate_initialize_params(&message, params, root_slice, byte_buffer_slice(root_uri));
    }
    if (status == STATUS_OK) {
        status = add_init_options(&message, params, server->settings);
    }
    if (status == STATUS_OK) {
        status = lsp_server_send(server, &message);
    }
    lsp_json_free(&message);
    byte_buffer_destroy(root_uri);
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
    Lsp* lsp,
    u32 config_index,
    ByteSlice root,
    u32* out_index
) {
    LspConfig* config = &lsp->configs[config_index];
    u32 slot = LSP_SERVERS_MAX;
    for (u32 index = 0; index < LSP_SERVERS_MAX && slot == LSP_SERVERS_MAX; index += 1U) {
        if (lsp->servers[index].state == LSP_SRV_FREE) {
            slot = index;
        }
    }
    if (slot == LSP_SERVERS_MAX) {
        host_say(lsp, "lsp: too many running servers");
        return STATUS_ERR_BUSY;
    }
    LspServer* server = host_server_at(lsp, slot);
    ByteSlice cmd_slice = byte_buffer_slice(config->command);
    ExecStatus status = lsp_server_start(server, lsp->allocator, cmd_slice, root);
    if (status != STATUS_OK) {
        if (status != STATUS_ERR_OOM) {
            report_status(lsp, host_cfg_lang(config), "cannot start the server process");
        }
        return status;
    }
    server->config = config_index;
    status = byte_buffer_append(server->root, root);
    if (status == STATUS_OK) {
        status = byte_buffer_append(server->command, cmd_slice);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(server->settings, byte_buffer_slice(config->settings));
    }
    if (status == STATUS_OK) {
        server->started_ns = fs_monotonic_ns();
        config->last_start_ns = server->started_ns;
        status = send_initialize(lsp, slot);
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
u32 host_find_server(const Lsp* lsp, u32 config_index, ByteSlice root) {
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &lsp->servers[index];
        bool active = server->state != LSP_SRV_FREE && server->state != LSP_SRV_STOPPING;
        if (active && server->config == config_index) {
            if (slice_eq(byte_buffer_slice(server->root), root)) {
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
    HostMsgBuf buffer = { 0 };
    ProcExit exit_info = process_exit_status(process);
    if (exit_info.kind == PROC_EXIT_NORMAL) {
        host_msg_append(&buffer, SLICE_LIT("exit "));
    } else {
        host_msg_append(&buffer, SLICE_LIT("signal "));
    }
    host_msg_u64(&buffer, exit_info.value);
    u64 length = min_u64(buffer.length, capacity);
    core_memcpy(storage, buffer.data, length);
    return slice_from_parts(storage, length);
}

/**
 * publish an unexpected server termination message matching reason.
 */
static void report_death(
    const Lsp* lsp,
    const LspConfig* config,
    const LspServer* server,
    HostDeathKind reason
) {
    u8 storage[32];
    HostMsgBuf buffer = { 0 };
    host_msg_append(&buffer, SLICE_LIT("lsp "));
    host_msg_append(&buffer, host_cfg_lang(config));
    switch (reason) {
    case HOST_DEATH_EXITED:
        host_msg_append(&buffer, SLICE_LIT(": server exited ("));
        host_msg_append(&buffer, exit_text(server->proc, storage, sizeof(storage)));
        host_msg_append(&buffer, SLICE_LIT("); see :lsp-info"));
        break;
    case HOST_DEATH_PROTOCOL:
        host_msg_append(&buffer, SLICE_LIT(": protocol error, server stopped"));
        break;
    case HOST_DEATH_TIMEOUT:
        host_msg_append(&buffer, SLICE_LIT(": initialize timed out"));
        break;
    case HOST_DEATH_REJECTED:
        host_msg_append(&buffer, SLICE_LIT(": server rejected initialize"));
        break;
    }
    host_msg_publish(lsp, &buffer);
}

/**
 * mark a server slot terminated, report unexpected deaths, unbind documents, and release state.
 */
void host_server_gone(Lsp* lsp, u32 index, HostDeathKind reason) {
    LspServer* server = host_server_at(lsp, index);
    LspConfig* config = &lsp->configs[server->config];
    bool expected = server->state == LSP_SRV_STOPPING;
    static_cast(void, lsp_server_transition(&server->state, LSP_SRV_EVT_EXITED));
    if (!process_is_reaped(server->proc)) {
        process_terminate(server->proc, PROC_TERM_GRACE_MS);
    }
    if (!expected) {
        u32 next_crashes = min_u32(static_cast(u32, config->crashes) + 1U, UINT8_MAX);
        config->crashes = narrow_u8(next_crashes);
        report_death(lsp, config, server, reason);
    }
    lfeat_server_gone(lsp, index);
    host_unbind_all(lsp, index, !expected);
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
        bool enabled = yyjson_is_obj(value);
        if (!enabled) {
            enabled = yyjson_is_bool(value) && yyjson_get_bool(value);
        }
        if (enabled) {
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
static ExecStatus read_triggers(ByteBuffer* out, yyjson_val* list) {
    byte_buffer_clear(out);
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
        TRY(byte_buffer_append(out, slice_from_parts(&length, 1)));
        TRY(byte_buffer_append(out, text));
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
        TokenKind kind = sem_token_kind(lsp_json_slice(item));
        server->sem_legend[server->sem_legend_len] = static_cast(u8, kind);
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
    if (read_triggers(server->completion_triggers, lsp_json_get(comp, "triggerCharacters"))
        != STATUS_OK) {
        return false;
    }
    if (read_triggers(server->signature_triggers, lsp_json_get(sig, "triggerCharacters"))
        != STATUS_OK) {
        return false;
    }
    ByteSlice name = lsp_json_slice(lsp_json_get(lsp_json_get(result, "serverInfo"), "name"));
    byte_buffer_clear(server->name);
    return byte_buffer_append(server->name, slice_take(name, 64U)) == STATUS_OK;
}

/**
 * queue the LSP initialized notification on server.
 */
[[nodiscard]] ExecStatus host_send_initialized(LspServer* server) {
    LspJson message = { 0 };
    yyjson_mut_val* params = nullptr;
    ExecStatus status = lsp_json_notify(&message, SLICE_LIT("initialized"), &params);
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
    ExecStatus status = lsp_json_notify(&message, SLICE_LIT("exit"), &params);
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
static void close_bound_docs(Lsp* lsp, u32 index, bool handshaken) {
    LspServer* server = host_server_at(lsp, index);
    for (u32 id = host_next_doc(lsp, 0); id != 0; id = host_next_doc(lsp, id)) {
        LspDoc* document = host_doc_of(lsp, id);
        if (!host_doc_on(document, index)) {
            continue;
        }
        if (handshaken && document->state == LSP_DOC_OPEN) {
            static_cast(void, host_send_did_close(lsp, id, server));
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
        status = lsp_json_request(&message, id, SLICE_LIT("shutdown"), &params);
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
static ExecStatus begin_stop(Lsp* lsp, u32 index, u64 deadline_ns) {
    LspServer* server = host_server_at(lsp, index);
    bool handshaken = server->state == LSP_SRV_RUNNING;
    if (lsp_server_transition(&server->state, LSP_SRV_EVT_STOP) != STATUS_OK) {
        return STATUS_OK;
    }
    close_bound_docs(lsp, index, handshaken);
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
void lsp_stop(Lsp* lsp, ByteSlice language) {
    assert(lsp != nullptr);
    u64 deadline = fs_monotonic_ns() + static_cast(u64, LSP_SHUTDOWN_MS) * HOST_NS_PER_MS;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &lsp->servers[index];
        if (server->state == LSP_SRV_FREE) {
            continue;
        }
        bool matches = language.len == 0 || slice_eq(host_server_lang(lsp, server), language);
        if (matches) {
            static_cast(void, begin_stop(lsp, index, deadline));
        }
    }
}

/**
 * stop servers matching language (or all when empty), clear crash counters, and resync buffers.
 */
[[nodiscard]] ExecStatus lsp_restart(Lsp* lsp, ByteSlice language) {
    assert(lsp != nullptr);
    lsp_stop(lsp, language);
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        LspConfig* config = &lsp->configs[index];
        if (!config->used) {
            continue;
        }
        if (language.len == 0 || slice_eq(host_cfg_lang(config), language)) {
            config->crashes = 0;
        }
    }
    return lsp_sync_all(lsp);
}

/**
 * restart running servers whose command or settings differ from current configuration.
 */
[[nodiscard]] ExecStatus lsp_restart_changed(Lsp* lsp) {
    assert(lsp != nullptr);
    u64 deadline = fs_monotonic_ns() + static_cast(u64, LSP_SHUTDOWN_MS) * HOST_NS_PER_MS;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        const LspServer* server = &lsp->servers[index];
        if (server->state == LSP_SRV_FREE || server->state == LSP_SRV_STOPPING) {
            continue;
        }
        const LspConfig* config = &lsp->configs[server->config];
        bool same_cmd =
            slice_eq(byte_buffer_slice(server->command), byte_buffer_slice(config->command));
        bool same_cfg =
            slice_eq(byte_buffer_slice(server->settings), byte_buffer_slice(config->settings));
        if (!same_cmd || !same_cfg) {
            static_cast(void, begin_stop(lsp, index, deadline));
        }
    }
    return lsp_sync_all(lsp);
}

/**
 * shut down every running server within budget_ms, then force-release any survivors.
 */
void lsp_shutdown_all(Lsp* lsp, u32 budget_ms) {
    if (lsp == nullptr) {
        return;
    }
    u64 start = fs_monotonic_ns();
    u64 deadline = start + static_cast(u64, budget_ms) * HOST_NS_PER_MS;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        static_cast(void, begin_stop(lsp, index, deadline));
    }
    while (lsp_has_servers(lsp) && fs_monotonic_ns() < deadline) {
        PollEntry entries[LSP_POLL_CAP];
        u32 count = lsp_poll_fds(lsp, entries, LSP_POLL_CAP);
        i32 timeout = lsp_poll_timeout_ms(lsp);
        if (timeout < 0) {
            timeout = narrow_i32(static_cast(u64, HOST_STOPPING_POLL_MS));
        }
        bool expired = false;
        if (poll_wait(entries, count, timeout, &expired) != STATUS_OK) {
            break;
        }
        bool changed = false;
        if (lsp_handle_poll(lsp, &changed) != STATUS_OK) {
            break;
        }
    }
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        LspServer* server = host_server_at(lsp, index);
        if (server->state != LSP_SRV_FREE) {
            host_unbind_all(lsp, index, false);
            lsp_server_release(server);
        }
    }
}

/**
 * allocate an opaque empty LSP client state backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_create(Allocator allocator, Lsp** out_lsp) {
    if (out_lsp == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_lsp = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(Lsp), alignof(Lsp), &raw));
    Lsp* lsp = reinterpret_cast(Lsp*, raw);
    *lsp = (Lsp){ .allocator = allocator };
    *out_lsp = lsp;
    return STATUS_OK;
}

/**
 * bind host document, ui, and edit callbacks to an LSP client instance.
 */
void lsp_set_port(Lsp* lsp, LspHostPort port) {
    assert(lsp != nullptr);
    lsp->host = port;
}

/**
 * defer or resume automatic server synchronization while batching config reloads.
 */
void lsp_set_defer_sync(Lsp* lsp, bool defer) {
    assert(lsp != nullptr);
    lsp->defer_sync = defer;
}

/**
 * terminate all running servers, release owned allocations, and free lsp; ignores null.
 */
void lsp_destroy(Lsp* lsp) {
    if (lsp == nullptr) {
        return;
    }
    Allocator allocator = lsp->allocator;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        if (lsp->servers[index].state != LSP_SRV_FREE) {
            lsp_server_release(&lsp->servers[index]);
        }
    }
    for (u32 index = 0; index < LSP_CONFIGS_MAX; index += 1U) {
        byte_buffer_destroy(lsp->configs[index].command);
        byte_buffer_destroy(lsp->configs[index].markers);
        byte_buffer_destroy(lsp->configs[index].settings);
        lsp->configs[index].command = nullptr;
        lsp->configs[index].markers = nullptr;
        lsp->configs[index].settings = nullptr;
    }
    allocator_free(allocator, lsp, sizeof(Lsp));
}

/**
 * return true and populate out_info for a live non-free server slot at index.
 */
[[nodiscard]] bool lsp_server_info(const Lsp* lsp, u32 index, LspServerInfo* out_info) {
    if (lsp == nullptr || out_info == nullptr) {
        return false;
    }
    if (index >= LSP_SERVERS_MAX) {
        return false;
    }
    const LspServer* server = &lsp->servers[index];
    if (server->state == LSP_SRV_FREE) {
        return false;
    }
    const LspConfig* config = &lsp->configs[server->config];
    *out_info = (LspServerInfo){
        .state = server->state,
        .config = server->config,
        .lang = host_cfg_lang(config),
        .name = byte_buffer_slice(server->name),
        .root = byte_buffer_slice(server->root),
        .command = byte_buffer_slice(server->command),
        .log = byte_buffer_slice(server->log),
        .pending_count = byte_buffer_length(server->pending) / static_cast(u64, sizeof(LspPending)),
        .caps = server->caps,
        .enc = server->enc,
        .sync = server->sync,
        .save_notify = server->save_notify,
        .save_text = server->save_text,
        .io_dead = server->io_dead,
    };
    return true;
}

/**
 * return true and populate out_info for an occupied configuration slot at index.
 */
[[nodiscard]] bool lsp_config_info(const Lsp* lsp, u32 index, LspConfigInfo* out_info) {
    if (lsp == nullptr || out_info == nullptr) {
        return false;
    }
    if (index >= LSP_CONFIGS_MAX) {
        return false;
    }
    const LspConfig* config = &lsp->configs[index];
    if (!config->used) {
        return false;
    }
    *out_info = (LspConfigInfo){
        .used = config->used,
        .lang = host_cfg_lang(config),
        .command = byte_buffer_slice(config->command),
        .crashes = config->crashes,
        .has_markers = byte_buffer_length(config->markers) > 0,
    };
    return true;
}

/**
 * return an opaque handle to the occupied configuration slot at index, or null.
 */
[[nodiscard]] const LspConfig* lsp_config_at(const Lsp* lsp, u32 index) {
    if (lsp == nullptr || index >= LSP_CONFIGS_MAX) {
        return nullptr;
    }
    const LspConfig* config = &lsp->configs[index];
    if (!config->used) {
        return nullptr;
    }
    return config;
}

/**
 * return true and store the bound server's position encoding when document is open.
 */
[[nodiscard]] bool lsp_doc_encoding(const Lsp* lsp, const LspDoc* document, LspEncoding* out_enc) {
    if (lsp == nullptr || document == nullptr) {
        return false;
    }
    if (out_enc == nullptr) {
        return false;
    }
    if (document->server == 0 || document->state != LSP_DOC_OPEN) {
        return false;
    }
    const LspServer* server = &lsp->servers[static_cast(u32, document->server) - 1U];
    if (server->state != LSP_SRV_RUNNING) {
        return false;
    }
    *out_enc = server->enc;
    return true;
}

/**
 * return the child process id of a non-free server slot, or -1 when unavailable.
 */
[[nodiscard]] i32 lsp_server_pid(const Lsp* lsp, u32 index) {
    if (lsp == nullptr || index >= LSP_SERVERS_MAX) {
        return -1;
    }
    const LspServer* server = &lsp->servers[index];
    if (server->state == LSP_SRV_FREE || server->proc == nullptr) {
        return -1;
    }
    return process_pid(server->proc);
}

/**
 * return true when the build includes live LSP protocol support.
 */
bool lsp_supported(void) {
    return true;
}

/**
 * return the running server bound to buffer_id, or null when unbound or not ready.
 */
LspServer* lsp_server_of(Lsp* lsp, u32 buffer_id) {
    LspDoc* document = host_doc_of(lsp, buffer_id);
    if (document->server == 0) {
        return nullptr;
    }
    LspServer* server = host_server_at(lsp, static_cast(u32, document->server) - 1U);
    if (server->state != LSP_SRV_RUNNING) {
        return nullptr;
    }
    return server;
}
