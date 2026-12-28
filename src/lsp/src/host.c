/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/host.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/piece_tree.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "grammar/grammar.h"
#include "lsp/diag.h"
#include "lsp/encoding.h"
#include "lsp/feature.h"
#include "feature_internal.h"
#include "lsp/frame.h"
#include "lsp/json.h"
#include "lsp/jsonw.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "request.h"
#include "server.h"
#include "lsp/uri.h"
#include "syntax/lex.h"

#include <assert.h>
#include <stdint.h>
#include <unistd.h>
#include <yyjson.h>

constexpr uint32_t MESSAGES_PER_PASS = 128;
constexpr uint32_t CONFIG_ITEMS_MAX = 256;
constexpr uint32_t TRIGGER_CHARS_MAX = 64;
constexpr uint32_t STOPPING_POLL_MS = 20;
constexpr uint32_t PATH_SCRATCH_BYTES = 16384;
constexpr int32_t RPC_METHOD_NOT_FOUND = -32601;
constexpr uint32_t SHOW_MESSAGE_ERROR = 1;
constexpr uint32_t SHOW_MESSAGE_WARNING = 2;
constexpr uint32_t SHOW_MESSAGE_INFO = 3;
constexpr uint64_t NS_PER_MS = 1000000ULL;

typedef enum : uint8_t {
    DEATH_EXITED = 0,
    DEATH_PROTOCOL,
    DEATH_TIMEOUT,
    DEATH_REJECTED,
} DeathKind;

static LspServer* server_at(Workspace* ws, uint32_t idx) {
    return &ws->lsp.servers[idx];
}

static ByteSlice cfg_lang(const LspConfig* cfg) {
    return slice_from_parts(cfg->lang, cfg->lang_len);
}

static ByteSlice server_lang(const Workspace* ws, const LspServer* srv) {
    return cfg_lang(&ws->lsp.configs[srv->config]);
}

static ByteSlice heap_slice(const HeapBuf* buf) {
    return slice_from_parts(buf->data, buf->len);
}

static void report(Workspace* ws, ByteSlice lang, const char* text) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("lsp "));
    msgbuf_append(&msg, lang);
    msgbuf_append(&msg, slice_from_cstr(": "));
    msgbuf_append(&msg, slice_from_cstr(text));
    msgbuf_publish(ws, &msg);
}

uint32_t lsp_config_find(const Lsp* lsp, ByteSlice lang) {
    for (uint32_t i = 0; i < LSP_CONFIGS_MAX; i += 1U) {
        if (lsp->configs[i].used && slice_eq(cfg_lang(&lsp->configs[i]), lang)) {
            return i;
        }
    }
    return LSP_CONFIG_NONE;
}

static ExecStatus config_slot(Workspace* ws, ByteSlice lang, uint32_t* out) {
    if (!grammar_name_valid(lang)) {
        ws_set_message(ws, "lsp: language must be 1-32 letters, digits, '-' or '_'");
        return STATUS_ERR_INVALID;
    }
    uint32_t idx = lsp_config_find(&ws->lsp, lang);
    if (idx == LSP_CONFIG_NONE) {
        for (uint32_t i = 0; i < LSP_CONFIGS_MAX && idx == LSP_CONFIG_NONE; i += 1U) {
            if (!ws->lsp.configs[i].used) {
                idx = i;
            }
        }
        if (idx == LSP_CONFIG_NONE) {
            ws_set_message(ws, "lsp: too many configured languages");
            return STATUS_ERR_OVERFLOW;
        }
        LspConfig* cfg = &ws->lsp.configs[idx];
        cfg->used = true;
        cfg->lang_len = u8_from_u64(lang.len);
        core_memcpy(cfg->lang, lang.ptr, lang.len);
    }
    *out = idx;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_set_server(Workspace* ws, ByteSlice lang, ByteSlice command) {
    assert(ws != nullptr);
    if (command.len == 0) {
        ws_set_message(ws, "usage: lsp <language> <command...>");
        return STATUS_ERR_INVALID;
    }
    uint32_t idx = 0;
    ExecStatus st = config_slot(ws, lang, &idx);
    if (st != STATUS_OK) {
        return st;
    }
    LspConfig* cfg = &ws->lsp.configs[idx];
    cfg->command.len = 0;
    st = heap_buf_append(&cfg->command, command.ptr, command.len);
    if (st != STATUS_OK) {
        return st;
    }
    cfg->crashes = 0;
    return lsp_sync_all(ws);
}

[[nodiscard]] ExecStatus lsp_set_root_markers(
    Workspace* ws,
    ByteSlice lang,
    const ByteSlice* markers,
    uint32_t count
) {
    assert(ws != nullptr);
    if (count == 0 || count > LSP_MARKERS_MAX) {
        ws_set_message(ws, "usage: lsp_root <language> <marker...> (at most 8)");
        return STATUS_ERR_INVALID;
    }
    for (uint32_t i = 0; i < count; i += 1U) {
        if (markers[i].len == 0 || markers[i].len > LSP_MARKER_MAX) {
            ws_set_message(ws, "lsp_root: marker must be 1-64 bytes");
            return STATUS_ERR_INVALID;
        }
    }
    uint32_t idx = 0;
    ExecStatus st = config_slot(ws, lang, &idx);
    if (st != STATUS_OK) {
        return st;
    }
    LspConfig* cfg = &ws->lsp.configs[idx];
    cfg->markers.len = 0;
    for (uint32_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        uint8_t len = u8_from_u64(markers[i].len);
        st = heap_buf_append(&cfg->markers, &len, 1);
        if (st == STATUS_OK) {
            st = heap_buf_append(&cfg->markers, markers[i].ptr, markers[i].len);
        }
    }
    if (st != STATUS_OK) {
        return st;
    }
    return lsp_sync_all(ws);
}

[[nodiscard]] ExecStatus lsp_set_settings(Workspace* ws, ByteSlice lang, ByteSlice json) {
    assert(ws != nullptr);
    uint32_t idx = 0;
    ExecStatus st = config_slot(ws, lang, &idx);
    if (st != STATUS_OK) {
        return st;
    }
    LspConfig* cfg = &ws->lsp.configs[idx];
    cfg->settings.len = 0;
    return heap_buf_append(&cfg->settings, json.ptr, json.len);
}

void lsp_clear_configs(Workspace* ws) {
    assert(ws != nullptr);
    for (uint32_t i = 0; i < LSP_CONFIGS_MAX; i += 1U) {
        LspConfig* cfg = &ws->lsp.configs[i];
        cfg->command.len = 0;
        cfg->markers.len = 0;
        cfg->settings.len = 0;
        cfg->crashes = 0;
    }
}

static const char* const LANGUAGE_IDS[][2] = {
    { "shell", "shellscript" },
    { "plain", "plaintext" },
};

static bool is_cpp_path(ByteSlice path) {
    static const char* const EXTS[] = { "cc", "cpp", "cxx", "hpp", "hh", "hxx", "c++", "h++" };
    uint64_t dot = path.len;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '.') {
            dot = i;
        } else if (path.ptr[i] == '/') {
            dot = path.len;
        }
    }
    if (dot >= path.len) {
        return false;
    }
    ByteSlice ext = slice_drop(path, dot + 1U);
    for (uint32_t i = 0; i < sizeof(EXTS) / sizeof(EXTS[0]); i += 1U) {
        if (slice_eq(ext, slice_from_cstr(EXTS[i]))) {
            return true;
        }
    }
    return false;
}

static ByteSlice language_id(ByteSlice lang, ByteSlice path) {
    if (slice_eq(lang, slice_from_cstr("c")) && is_cpp_path(path)) {
        return slice_from_cstr("cpp");
    }
    for (uint32_t i = 0; i < sizeof(LANGUAGE_IDS) / sizeof(LANGUAGE_IDS[0]); i += 1U) {
        if (slice_eq(lang, slice_from_cstr(LANGUAGE_IDS[i][0]))) {
            return slice_from_cstr(LANGUAGE_IDS[i][1]);
        }
    }
    return lang;
}

bool lsp_buffer_language(const Workspace* ws, const BufferSlot* slot, ByteSlice* out_lang) {
    return buffer_file_path(slot->buf).len > 0 && ws_buffer_language(ws, slot, out_lang);
}

static bool path_has(Arena* scratch, ByteSlice dir, ByteSlice name) {
    ArenaMark mark = arena_mark(scratch);
    void* raw = nullptr;
    bool found = false;
    if (arena_alloc(scratch, dir.len + name.len + 2U, 1, &raw) == STATUS_OK) {
        uint8_t* joined = raw;
        core_memcpy(joined, dir.ptr, dir.len);
        uint64_t len = dir.len;
        if (len == 0 || joined[len - 1U] != '/') {
            joined[len] = '/';
            len += 1U;
        }
        core_memcpy(joined + len, name.ptr, name.len);
        FileStat st = { 0 };
        found = fs_stat_path(scratch, slice_from_parts(joined, len + name.len), &st) == STATUS_OK;
    }
    arena_rewind(scratch, mark);
    return found;
}

static ByteSlice parent_dir(ByteSlice dir) {
    uint64_t end = dir.len;
    while (end > 1U && dir.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    while (end > 1U && dir.ptr[end - 1U] != '/') {
        end -= 1U;
    }
    while (end > 1U && dir.ptr[end - 1U] == '/') {
        end -= 1U;
    }
    return slice_take(dir, end);
}

static bool walk_for(Arena* scratch, ByteSlice start, ByteSlice name, ByteSlice* out_dir) {
    ByteSlice dir = start;
    for (;;) {
        if (path_has(scratch, dir, name)) {
            *out_dir = dir;
            return true;
        }
        if (dir.len <= 1U) {
            return false;
        }
        dir = parent_dir(dir);
    }
}

static bool nearest_marker_dir(
    Arena* scratch,
    ByteSlice start,
    const LspConfig* cfg,
    ByteSlice* out_dir
) {
    ByteSlice dir = start;
    for (;;) {
        uint64_t off = 0;
        while (off < cfg->markers.len) {
            uint64_t len = cfg->markers.data[off];
            ByteSlice marker = slice_from_parts(cfg->markers.data + off + 1U, len);
            if (path_has(scratch, dir, marker)) {
                *out_dir = dir;
                return true;
            }
            off += len + 1U;
        }
        if (dir.len <= 1U) {
            return false;
        }
        dir = parent_dir(dir);
    }
}

[[nodiscard]] ExecStatus lsp_find_root(
    Arena* scratch,
    ByteSlice file_path,
    const LspConfig* cfg,
    HeapBuf* out_root
) {
    ByteSlice dir = parent_dir(file_path);
    if (dir.len == 0) {
        dir = slice_from_cstr("/");
    }
    ByteSlice root = dir;
    ByteSlice found = slice_empty();
    ByteSlice git = slice_from_cstr(".git");
    if (nearest_marker_dir(scratch, dir, cfg, &found) || walk_for(scratch, dir, git, &found)) {
        root = found;
    }
    out_root->len = 0;
    return heap_buf_append(out_root, root.ptr, root.len);
}

static LspDoc* doc_of(Workspace* ws, BufferId id) {
    return &ws_buffer(ws, id)->lsp;
}

static bool doc_on(const Workspace* ws, const LspDoc* doc, uint32_t idx) {
    (void)ws;
    return doc->server == idx + 1U;
}

static ExecStatus send_json_body(LspServer* srv, const PageList* body) {
    ExecStatus st = lsp_server_send_body(srv, body);
    if (st == STATUS_ERR_OVERFLOW) {
        srv->io_dead = true;
        return STATUS_OK;
    }
    return st;
}

static ExecStatus begin_body(PageList* body, const char* method) {
    ExecStatus st = jsonw_raw(body, slice_from_cstr("{\"jsonrpc\":\"2.0\",\"method\":\""));
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr(method));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("\",\"params\":{\"textDocument\":{\"uri\":"));
    }
    return st;
}

static ExecStatus send_did_open(Workspace* ws, BufferId id, LspServer* srv) {
    LspDoc* doc = doc_of(ws, id);
    const BufferSlot* slot = ws_buffer_const(ws, id);
    ByteSlice lang = slice_empty();
    (void)lsp_buffer_language(ws, slot, &lang);
    PageList* body = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &body);
    if (st == STATUS_OK) {
        st = begin_body(body, "textDocument/didOpen");
    }
    if (st == STATUS_OK) {
        st = jsonw_string(body, heap_slice(&doc->uri));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr(",\"languageId\":"));
    }
    if (st == STATUS_OK) {
        st = jsonw_string(body, language_id(lang, buffer_file_path(slot->buf)));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr(",\"version\":"));
    }
    if (st == STATUS_OK) {
        st = jsonw_u64(body, doc->version);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr(",\"text\":"));
    }
    if (st == STATUS_OK) {
        st = jsonw_string(body, heap_slice(&doc->mirror.text));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("}}}"));
    }
    if (st == STATUS_OK) {
        st = send_json_body(srv, body);
    }
    page_list_destroy(body);
    return st;
}

static void unbind_doc(LspDoc* doc, bool crashed) {
    doc->state = LSP_DOC_NONE;
    doc->server = 0;
    doc->crashed = crashed;
    lsp_diags_clear(&doc->diags);
    lsp_hints_clear(&doc->hints);
    lsp_symbols_clear(&doc->symbols);
    lsp_sem_clear(&doc->sem_tokens);
    lsp_mirror_clear(&doc->mirror);
}

static ExecStatus open_doc(Workspace* ws, BufferId id, uint32_t idx) {
    LspServer* srv = server_at(ws, idx);
    LspDoc* doc = doc_of(ws, id);
    BufferSlot* slot = ws_buffer(ws, id);
    ExecStatus st = lsp_mirror_load_buffer(&doc->mirror, slot->buf);
    if (st == STATUS_ERR_OVERFLOW) {
        ws_set_message(ws, "lsp: buffer too large to sync (over 64 MiB)");
        unbind_doc(doc, false);
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    doc->version += 1U;
    st = send_did_open(ws, id, srv);
    if (st == STATUS_OK) {
        doc->state = LSP_DOC_OPEN;
    }
    return st;
}

static ExecStatus send_did_close(Workspace* ws, BufferId id, LspServer* srv) {
    LspDoc* doc = doc_of(ws, id);
    PageList* body = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &body);
    if (st == STATUS_OK) {
        st = begin_body(body, "textDocument/didClose");
    }
    if (st == STATUS_OK) {
        st = jsonw_string(body, heap_slice(&doc->uri));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("}}}"));
    }
    if (st == STATUS_OK) {
        st = send_json_body(srv, body);
    }
    page_list_destroy(body);
    (void)ws;
    return st;
}

void lsp_detach_buffer(Workspace* ws, BufferId buffer) {
    assert(ws != nullptr);
    LspDoc* doc = doc_of(ws, buffer);
    if (doc->server == 0) {
        doc->crashed = false;
        return;
    }
    LspServer* srv = server_at(ws, doc->server - 1U);
    if (doc->state == LSP_DOC_OPEN && srv->state == LSP_SRV_RUNNING) {
        (void)send_did_close(ws, buffer, srv);
    }
    unbind_doc(doc, false);
}

static void add_dynamic_off(yyjson_mut_doc* d, yyjson_mut_val* parent, const char* key) {
    yyjson_mut_val* obj = yyjson_mut_obj_add_obj(d, parent, key);
    yyjson_mut_obj_add_bool(d, obj, "dynamicRegistration", false);
}

static void add_feature_capabilities(yyjson_mut_doc* d, yyjson_mut_val* text) {
    yyjson_mut_val* hover = yyjson_mut_obj_add_obj(d, text, "hover");
    yyjson_mut_obj_add_bool(d, hover, "dynamicRegistration", false);
    yyjson_mut_val* formats = yyjson_mut_obj_add_arr(d, hover, "contentFormat");
    yyjson_mut_arr_add_str(d, formats, "plaintext");
    static const char* const LINKED[] = {
        "definition",
        "declaration",
        "typeDefinition",
        "implementation",
    };
    for (uint32_t i = 0; i < sizeof(LINKED) / sizeof(LINKED[0]); i += 1U) {
        yyjson_mut_val* nav = yyjson_mut_obj_add_obj(d, text, LINKED[i]);
        yyjson_mut_obj_add_bool(d, nav, "dynamicRegistration", false);
        yyjson_mut_obj_add_bool(d, nav, "linkSupport", true);
    }
    add_dynamic_off(d, text, "references");
    add_dynamic_off(d, text, "inlayHint");
    yyjson_mut_val* symbol = yyjson_mut_obj_add_obj(d, text, "documentSymbol");
    yyjson_mut_obj_add_bool(d, symbol, "dynamicRegistration", false);
    yyjson_mut_obj_add_bool(d, symbol, "hierarchicalDocumentSymbolSupport", true);
    yyjson_mut_val* comp = yyjson_mut_obj_add_obj(d, text, "completion");
    yyjson_mut_obj_add_bool(d, comp, "dynamicRegistration", false);
    yyjson_mut_val* item = yyjson_mut_obj_add_obj(d, comp, "completionItem");
    yyjson_mut_obj_add_bool(d, item, "snippetSupport", false);
    yyjson_mut_val* item_formats = yyjson_mut_obj_add_arr(d, item, "documentationFormat");
    yyjson_mut_arr_add_str(d, item_formats, "plaintext");
    yyjson_mut_val* sig = yyjson_mut_obj_add_obj(d, text, "signatureHelp");
    yyjson_mut_obj_add_bool(d, sig, "dynamicRegistration", false);
    yyjson_mut_val* sig_info = yyjson_mut_obj_add_obj(d, sig, "signatureInformation");
    yyjson_mut_val* sig_formats = yyjson_mut_obj_add_arr(d, sig_info, "documentationFormat");
    yyjson_mut_arr_add_str(d, sig_formats, "plaintext");
    yyjson_mut_val* params = yyjson_mut_obj_add_obj(d, sig_info, "parameterInformation");
    yyjson_mut_obj_add_bool(d, params, "labelOffsetSupport", true);
    add_dynamic_off(d, text, "formatting");
    add_dynamic_off(d, text, "rangeFormatting");
    yyjson_mut_val* rename = yyjson_mut_obj_add_obj(d, text, "rename");
    yyjson_mut_obj_add_bool(d, rename, "dynamicRegistration", false);
    yyjson_mut_obj_add_bool(d, rename, "prepareSupport", false);
    yyjson_mut_val* action = yyjson_mut_obj_add_obj(d, text, "codeAction");
    yyjson_mut_obj_add_bool(d, action, "dynamicRegistration", false);
    yyjson_mut_val* literal = yyjson_mut_obj_add_obj(d, action, "codeActionLiteralSupport");
    yyjson_mut_val* kinds = yyjson_mut_obj_add_obj(d, literal, "codeActionKind");
    yyjson_mut_val* values = yyjson_mut_obj_add_arr(d, kinds, "valueSet");
    static const char* const ACTION_KINDS[] = {
        "quickfix",
        "refactor",
        "source",
    };
    for (uint32_t i = 0; i < sizeof(ACTION_KINDS) / sizeof(ACTION_KINDS[0]); i += 1U) {
        yyjson_mut_arr_add_str(d, values, ACTION_KINDS[i]);
    }
    yyjson_mut_val* sem = yyjson_mut_obj_add_obj(d, text, "semanticTokens");
    yyjson_mut_obj_add_bool(d, sem, "dynamicRegistration", false);
    yyjson_mut_val* reqs = yyjson_mut_obj_add_obj(d, sem, "requests");
    yyjson_mut_obj_add_bool(d, reqs, "full", true);
    yyjson_mut_val* tok_types = yyjson_mut_arr(d);
    yyjson_mut_obj_add_val(d, sem, "tokenTypes", tok_types);
    static const char* const SEM_TYPES[] = {
        "namespace",     "type",      "class",    "enum",     "interface",  "struct",
        "typeParameter", "parameter", "variable", "property", "enumMember", "event",
        "function",      "method",    "macro",    "keyword",  "modifier",   "comment",
        "string",        "number",    "regexp",   "operator", "decorator",
    };
    for (uint32_t i = 0; i < sizeof(SEM_TYPES) / sizeof(SEM_TYPES[0]); i += 1U) {
        yyjson_mut_arr_add_str(d, tok_types, SEM_TYPES[i]);
    }
    yyjson_mut_obj_add_arr(d, sem, "tokenModifiers");
    yyjson_mut_val* sem_formats = yyjson_mut_arr(d);
    yyjson_mut_obj_add_val(d, sem, "formats", sem_formats);
    yyjson_mut_arr_add_str(d, sem_formats, "relative");
    yyjson_mut_obj_add_bool(d, sem, "overlappingTokenSupport", false);
    yyjson_mut_obj_add_bool(d, sem, "multilineTokenSupport", false);
}

static ExecStatus add_init_options(LspJson* msg, yyjson_mut_val* params, HeapBuf* settings) {
    if (settings->len == 0) {
        return STATUS_OK;
    }
    yyjson_doc* doc = yyjson_read_opts(
        (char*)settings->data, (size_t)settings->len, YYJSON_READ_NOFLAG, lsp_json_alc(), nullptr
    );
    if (doc == nullptr) {
        return STATUS_OK;
    }
    yyjson_mut_val* copy = yyjson_val_mut_copy(msg->doc, yyjson_doc_get_root(doc));
    yyjson_doc_free(doc);
    bool ok =
        copy != nullptr && yyjson_mut_obj_add_val(msg->doc, params, "initializationOptions", copy);
    return ok ? STATUS_OK : STATUS_ERR_OOM;
}

static ExecStatus send_initialize(Workspace* ws, uint32_t idx) {
    LspServer* srv = server_at(ws, idx);
    HeapBuf root_uri = { 0 };
    heap_buf_init(&root_uri);
    ExecStatus st = lsp_uri_from_path(heap_slice(&srv->root), &root_uri);
    uint64_t id = 0;
    if (st == STATUS_OK) {
        st = lsp_server_add_pending(srv, LSP_REQ_INITIALIZE, 0, 0, 0, &id);
    }
    LspJson msg = { 0 };
    yyjson_mut_val* p = nullptr;
    if (st == STATUS_OK) {
        st = lsp_json_begin_request(&msg, id, slice_from_cstr("initialize"), &p);
    }
    if (st != STATUS_OK) {
        heap_buf_destroy(&root_uri);
        return st;
    }
    yyjson_mut_doc* d = msg.doc;
    ByteSlice uri = heap_slice(&root_uri);
    yyjson_mut_obj_add_sint(d, p, "processId", (int64_t)getpid());
    yyjson_mut_val* info = yyjson_mut_obj_add_obj(d, p, "clientInfo");
    yyjson_mut_obj_add_str(d, info, "name", "novus");
    yyjson_mut_obj_add_str(d, info, "version", "0.1.0");
    st = lsp_json_obj_add_str(&msg, p, "rootUri", uri);
    yyjson_mut_val* folders = yyjson_mut_obj_add_arr(d, p, "workspaceFolders");
    yyjson_mut_val* folder = yyjson_mut_arr_add_obj(d, folders);
    if (st == STATUS_OK) {
        st = lsp_json_obj_add_str(&msg, folder, "uri", uri);
    }
    ByteSlice root = heap_slice(&srv->root);
    uint64_t slash = 0;
    for (uint64_t i = 0; i < root.len; i += 1U) {
        slash = root.ptr[i] == '/' ? i + 1U : slash;
    }
    if (st == STATUS_OK) {
        st = lsp_json_obj_add_str(&msg, folder, "name", slice_drop(root, slash));
    }
    yyjson_mut_val* caps = yyjson_mut_obj_add_obj(d, p, "capabilities");
    yyjson_mut_val* general = yyjson_mut_obj_add_obj(d, caps, "general");
    yyjson_mut_val* encs = yyjson_mut_obj_add_arr(d, general, "positionEncodings");
    yyjson_mut_arr_add_str(d, encs, "utf-8");
    yyjson_mut_arr_add_str(d, encs, "utf-16");
    yyjson_mut_val* workspace = yyjson_mut_obj_add_obj(d, caps, "workspace");
    yyjson_mut_obj_add_bool(d, workspace, "workspaceFolders", true);
    yyjson_mut_obj_add_bool(d, workspace, "configuration", true);
    yyjson_mut_obj_add_bool(d, workspace, "applyEdit", true);
    yyjson_mut_val* wedit = yyjson_mut_obj_add_obj(d, workspace, "workspaceEdit");
    yyjson_mut_obj_add_bool(d, wedit, "documentChanges", true);
    yyjson_mut_val* text = yyjson_mut_obj_add_obj(d, caps, "textDocument");
    yyjson_mut_val* sync = yyjson_mut_obj_add_obj(d, text, "synchronization");
    yyjson_mut_obj_add_bool(d, sync, "dynamicRegistration", false);
    yyjson_mut_obj_add_bool(d, sync, "willSave", false);
    yyjson_mut_obj_add_bool(d, sync, "willSaveWaitUntil", false);
    yyjson_mut_obj_add_bool(d, sync, "didSave", true);
    add_feature_capabilities(d, text);
    yyjson_mut_val* diag = yyjson_mut_obj_add_obj(d, text, "publishDiagnostics");
    yyjson_mut_obj_add_bool(d, diag, "relatedInformation", false);
    yyjson_mut_obj_add_bool(d, diag, "versionSupport", true);
    yyjson_mut_obj_add_str(d, p, "trace", "off");
    if (st == STATUS_OK) {
        st = add_init_options(&msg, p, &srv->settings);
    }
    if (st == STATUS_OK) {
        st = lsp_server_send(srv, &msg);
    }
    lsp_json_free(&msg);
    heap_buf_destroy(&root_uri);
    if (st == STATUS_OK) {
        srv->deadline_ns = fs_monotonic_ns() + (uint64_t)LSP_INIT_TIMEOUT_MS * NS_PER_MS;
    }
    return st;
}

static ExecStatus start_server(Workspace* ws, uint32_t cfg_idx, ByteSlice root, uint32_t* out) {
    LspConfig* cfg = &ws->lsp.configs[cfg_idx];
    uint32_t idx = LSP_SERVERS_MAX;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX && idx == LSP_SERVERS_MAX; i += 1U) {
        if (ws->lsp.servers[i].state == LSP_SRV_FREE) {
            idx = i;
        }
    }
    if (idx == LSP_SERVERS_MAX) {
        ws_set_message(ws, "lsp: too many running servers");
        return STATUS_ERR_BUSY;
    }
    LspServer* srv = server_at(ws, idx);
    ExecStatus st = lsp_server_start(srv, heap_slice(&cfg->command), root);
    if (st != STATUS_OK) {
        if (st != STATUS_ERR_OOM) {
            report(ws, cfg_lang(cfg), "cannot start the server process");
        }
        return st;
    }
    srv->config = cfg_idx;
    st = heap_buf_append(&srv->root, root.ptr, root.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(&srv->command, cfg->command.data, cfg->command.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&srv->settings, cfg->settings.data, cfg->settings.len);
    }
    if (st == STATUS_OK) {
        srv->started_ns = fs_monotonic_ns();
        cfg->last_start_ns = srv->started_ns;
        st = send_initialize(ws, idx);
    }
    if (st != STATUS_OK) {
        lsp_server_release(srv);
        return st;
    }
    *out = idx;
    return STATUS_OK;
}

static bool starts_allowed(const LspConfig* cfg) {
    if (cfg->crashes == 0) {
        return true;
    }
    if (cfg->crashes >= LSP_CRASH_RETRY_MAX) {
        return false;
    }
    return fs_monotonic_ns() - cfg->last_start_ns >= LSP_RESTART_BACKOFF_NS;
}

static uint32_t find_server(const Workspace* ws, uint32_t cfg_idx, ByteSlice root) {
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        const LspServer* srv = &ws->lsp.servers[i];
        if (srv->state != LSP_SRV_FREE && srv->state != LSP_SRV_STOPPING && srv->config == cfg_idx
            && slice_eq(heap_slice(&srv->root), root)) {
            return i;
        }
    }
    return LSP_SERVERS_MAX;
}

[[nodiscard]] ExecStatus lsp_sync_buffer(Workspace* ws, BufferId buffer) {
    assert(ws != nullptr);
    if (ws->lsp.defer_sync) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_buffer(ws, buffer);
    LspDoc* doc = &slot->lsp;
    ByteSlice lang = slice_empty();
    uint32_t cfg_idx = LSP_CONFIG_NONE;
    bool wants = slot->real_path.len > 0 && slot->real_path.data[0] == '/'
                 && lsp_buffer_language(ws, slot, &lang);
    if (wants) {
        cfg_idx = lsp_config_find(&ws->lsp, lang);
        wants = cfg_idx != LSP_CONFIG_NONE && ws->lsp.configs[cfg_idx].command.len > 0;
    }
    if (!wants) {
        lsp_detach_buffer(ws, buffer);
        return STATUS_OK;
    }
    uint32_t idx = LSP_SERVERS_MAX;
    uint8_t backing[PATH_SCRATCH_BYTES];
    Arena* scratch = nullptr;
    HeapBuf root = { 0 };
    HeapBuf uri = { 0 };
    heap_buf_init(&root);
    heap_buf_init(&uri);
    ExecStatus st =
        arena_create_fixed((MutByteSlice){ .ptr = backing, .len = sizeof(backing) }, &scratch);
    if (st == STATUS_OK) {
        st = lsp_find_root(scratch, heap_slice(&slot->real_path), &ws->lsp.configs[cfg_idx], &root);
    }
    if (st == STATUS_OK) {
        st = lsp_uri_from_path(heap_slice(&slot->real_path), &uri);
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }
    if (doc->server != 0) {
        const LspServer* bound = &ws->lsp.servers[doc->server - 1U];
        bool same = bound->config == cfg_idx
                    && slice_eq(heap_slice(&bound->root), heap_slice(&root))
                    && slice_eq(heap_slice(&doc->uri), heap_slice(&uri));
        if (same) {
            goto cleanup;
        }
        lsp_detach_buffer(ws, buffer);
    }
    idx = find_server(ws, cfg_idx, heap_slice(&root));
    if (idx == LSP_SERVERS_MAX) {
        if (!starts_allowed(&ws->lsp.configs[cfg_idx])) {
            goto cleanup;
        }
        st = start_server(ws, cfg_idx, heap_slice(&root), &idx);
        if (st != STATUS_OK) {
            st = st == STATUS_ERR_OOM ? st : STATUS_OK;
            goto cleanup;
        }
    }
    doc->uri.len = 0;
    st = heap_buf_append(&doc->uri, uri.data, uri.len);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    doc->server = u8_from_u32(idx + 1U);
    doc->state = LSP_DOC_PENDING;
    doc->crashed = false;
    if (server_at(ws, idx)->state == LSP_SRV_RUNNING) {
        st = open_doc(ws, buffer, idx);
    }

cleanup:
    heap_buf_destroy(&root);
    heap_buf_destroy(&uri);
    return st;
}

[[nodiscard]] ExecStatus lsp_sync_all(Workspace* ws) {
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        ExecStatus st = lsp_sync_buffer(ws, id);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static void unbind_all(Workspace* ws, uint32_t idx, bool crashed) {
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        LspDoc* doc = doc_of(ws, id);
        if (doc_on(ws, doc, idx)) {
            unbind_doc(doc, crashed);
        }
    }
}

static ByteSlice exit_text(const ChildProcess* proc, uint8_t* storage, uint32_t cap) {
    MsgBuf msg = { 0 };
    ProcExit exit_info = process_exit_status(proc);
    if (exit_info.kind == PROC_EXIT_NORMAL) {
        msgbuf_append(&msg, slice_from_cstr("exit "));
    } else {
        msgbuf_append(&msg, slice_from_cstr("signal "));
    }
    msgbuf_append_u64(&msg, exit_info.value);
    uint64_t len = min_u64(msg.len, cap);
    core_memcpy(storage, msg.data, len);
    return slice_from_parts(storage, len);
}

static void server_gone(Workspace* ws, uint32_t idx, DeathKind kind) {
    LspServer* srv = server_at(ws, idx);
    LspConfig* cfg = &ws->lsp.configs[srv->config];
    bool expected = srv->state == LSP_SRV_STOPPING;
    if (!process_is_reaped(srv->proc)) {
        process_terminate(srv->proc, PROC_TERM_GRACE_MS);
    }
    if (!expected) {
        cfg->crashes = u8_from_u32(min_u32((uint32_t)cfg->crashes + 1U, UINT8_MAX));
        uint8_t storage[32];
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, slice_from_cstr("lsp "));
        msgbuf_append(&msg, cfg_lang(cfg));
        switch (kind) {
        case DEATH_EXITED:
            msgbuf_append(&msg, slice_from_cstr(": server exited ("));
            msgbuf_append(&msg, exit_text(srv->proc, storage, sizeof(storage)));
            msgbuf_append(&msg, slice_from_cstr("); see :lsp-info"));
            break;
        case DEATH_PROTOCOL:
            msgbuf_append(&msg, slice_from_cstr(": protocol error, server stopped"));
            break;
        case DEATH_TIMEOUT:
            msgbuf_append(&msg, slice_from_cstr(": initialize timed out"));
            break;
        case DEATH_REJECTED:
            msgbuf_append(&msg, slice_from_cstr(": server rejected initialize"));
            break;
        }
        msgbuf_publish(ws, &msg);
    }
    lfeat_server_gone(ws, idx);
    unbind_all(ws, idx, !expected);
    lsp_server_release(srv);
}

static uint32_t counted_caps(yyjson_val* caps) {
    static const struct {
        const char* key;
        uint32_t bit;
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
    uint32_t bits = 0;
    for (uint32_t i = 0; i < sizeof(PROVIDERS) / sizeof(PROVIDERS[0]); i += 1U) {
        yyjson_val* v = lsp_json_get(caps, PROVIDERS[i].key);
        if (yyjson_is_obj(v) || (yyjson_is_bool(v) && yyjson_get_bool(v))) {
            bits |= PROVIDERS[i].bit;
        }
    }
    return bits;
}

static bool read_sync(LspServer* srv, yyjson_val* caps) {
    srv->sync = LSP_SYNC_NONE;
    srv->save_notify = false;
    srv->save_text = false;
    yyjson_val* sync = lsp_json_get(caps, "textDocumentSync");
    uint32_t kind = 0;
    if (yyjson_is_obj(sync)) {
        if (!lsp_json_u32(lsp_json_get(sync, "change"), &kind) && lsp_json_get(sync, "change")) {
            return false;
        }
        yyjson_val* save = lsp_json_get(sync, "save");
        srv->save_notify = yyjson_is_obj(save) || (yyjson_is_bool(save) && yyjson_get_bool(save));
        srv->save_text = yyjson_get_bool(lsp_json_get(save, "includeText"));
    } else if (sync != nullptr) {
        if (!lsp_json_u32(sync, &kind)) {
            return false;
        }
        srv->save_notify = true;
    }
    if (kind > 2U) {
        return false;
    }
    srv->sync = kind == 2U ? LSP_SYNC_INCREMENTAL : (kind == 1U ? LSP_SYNC_FULL : LSP_SYNC_NONE);
    return true;
}

static ExecStatus read_triggers(HeapBuf* out, yyjson_val* list) {
    out->len = 0;
    if (!yyjson_is_arr(list)) {
        return STATUS_OK;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(list);
    yyjson_val* item = nullptr;
    ExecStatus st = STATUS_OK;
    uint32_t taken = 0;
    while (st == STATUS_OK && taken < TRIGGER_CHARS_MAX && (item = yyjson_arr_iter_next(&iter))) {
        ByteSlice text = lsp_json_slice(item);
        if (text.len == 0 || text.len > 4U) {
            continue;
        }
        uint8_t len = (uint8_t)text.len;
        st = heap_buf_append(out, &len, 1);
        if (st == STATUS_OK) {
            st = heap_buf_append(out, text.ptr, text.len);
        }
        taken += 1U;
    }
    return st;
}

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
    for (uint32_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i += 1U) {
        if (slice_eq(name, slice_from_cstr(MAP[i].name))) {
            return MAP[i].kind;
        }
    }
    return TOKEN_PLAIN;
}

static void read_semantic_tokens(LspServer* srv, yyjson_val* caps) {
    srv->sem_legend_len = 0;
    yyjson_val* sem = lsp_json_get(caps, "semanticTokensProvider");
    yyjson_val* full = lsp_json_get(sem, "full");
    if (!yyjson_is_obj(full) && !(yyjson_is_bool(full) && yyjson_get_bool(full))) {
        return;
    }
    srv->caps |= LSP_CAP_SEMANTIC_TOKENS;
    yyjson_val* types = lsp_json_get(lsp_json_get(sem, "legend"), "tokenTypes");
    if (!yyjson_is_arr(types)) {
        return;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(types);
    yyjson_val* item = nullptr;
    while (srv->sem_legend_len < LSP_SEM_LEGEND_MAX
           && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
        srv->sem_legend[srv->sem_legend_len] = (uint8_t)sem_token_kind(lsp_json_slice(item));
        srv->sem_legend_len += 1U;
    }
}

static bool read_capabilities(LspServer* srv, yyjson_val* result) {
    yyjson_val* caps = lsp_json_get(result, "capabilities");
    srv->enc = LSP_ENC_UTF16;
    srv->caps = 0;
    srv->sem_legend_len = 0;
    if (!yyjson_is_obj(caps)) {
        return false;
    }
    yyjson_val* enc = lsp_json_get(caps, "positionEncoding");
    if (enc != nullptr && !lsp_encoding_from_name(lsp_json_slice(enc), &srv->enc)) {
        return false;
    }
    if (!read_sync(srv, caps)) {
        return false;
    }
    srv->caps = counted_caps(caps);
    read_semantic_tokens(srv, caps);
    yyjson_val* comp = lsp_json_get(caps, "completionProvider");
    yyjson_val* sig = lsp_json_get(caps, "signatureHelpProvider");
    if (read_triggers(&srv->completion_triggers, lsp_json_get(comp, "triggerCharacters"))
            != STATUS_OK
        || read_triggers(&srv->signature_triggers, lsp_json_get(sig, "triggerCharacters"))
               != STATUS_OK) {
        return false;
    }
    ByteSlice name = lsp_json_slice(lsp_json_get(lsp_json_get(result, "serverInfo"), "name"));
    srv->name.len = 0;
    return heap_buf_append(&srv->name, name.ptr, min_u64(name.len, 64U)) == STATUS_OK;
}

static ExecStatus send_initialized(LspServer* srv) {
    LspJson msg = { 0 };
    yyjson_mut_val* params = nullptr;
    ExecStatus st = lsp_json_begin_notification(&msg, slice_from_cstr("initialized"), &params);
    if (st == STATUS_OK) {
        st = lsp_server_send(srv, &msg);
    }
    lsp_json_free(&msg);
    return st;
}

static ExecStatus on_initialized(Workspace* ws, uint32_t idx, yyjson_val* resp) {
    LspServer* srv = server_at(ws, idx);
    yyjson_val* result = lsp_json_get(resp, "result");
    if (lsp_json_get(resp, "error") != nullptr || !read_capabilities(srv, result)) {
        server_gone(ws, idx, DEATH_REJECTED);
        return STATUS_OK;
    }
    ExecStatus st = send_initialized(srv);
    if (st != STATUS_OK) {
        return st;
    }
    srv->state = LSP_SRV_RUNNING;
    srv->initialized = true;
    srv->deadline_ns = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        LspDoc* doc = doc_of(ws, id);
        if (doc_on(ws, doc, idx) && doc->state == LSP_DOC_PENDING) {
            st = open_doc(ws, id, idx);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static ExecStatus send_exit(LspServer* srv) {
    LspJson msg = { 0 };
    yyjson_mut_val* params = nullptr;
    ExecStatus st = lsp_json_begin_notification(&msg, slice_from_cstr("exit"), &params);
    if (st == STATUS_OK) {
        st = lsp_server_send(srv, &msg);
    }
    lsp_json_free(&msg);
    srv->exit_sent = true;
    return st;
}

static ExecStatus begin_stop(Workspace* ws, uint32_t idx, uint64_t deadline_ns) {
    LspServer* srv = server_at(ws, idx);
    if (srv->state == LSP_SRV_STOPPING || srv->state == LSP_SRV_FREE) {
        return STATUS_OK;
    }
    bool handshaken = srv->state == LSP_SRV_RUNNING;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        LspDoc* doc = doc_of(ws, id);
        if (!doc_on(ws, doc, idx)) {
            continue;
        }
        if (handshaken && doc->state == LSP_DOC_OPEN) {
            (void)send_did_close(ws, id, srv);
        }
        unbind_doc(doc, false);
    }
    srv->state = LSP_SRV_STOPPING;
    srv->deadline_ns = deadline_ns;
    if (!handshaken) {
        process_signal_term(srv->proc);
        return STATUS_OK;
    }
    uint64_t id = 0;
    ExecStatus st = lsp_server_add_pending(srv, LSP_REQ_SHUTDOWN, 0, 0, 0, &id);
    LspJson msg = { 0 };
    yyjson_mut_val* params = nullptr;
    if (st == STATUS_OK) {
        st = lsp_json_begin_request(&msg, id, slice_from_cstr("shutdown"), &params);
    }
    if (st == STATUS_OK) {
        (void)yyjson_mut_obj_remove_key(msg.root, "params");
        st = lsp_server_send(srv, &msg);
    }
    lsp_json_free(&msg);
    srv->shutdown_sent = true;
    lsp_server_pump(srv);
    return st;
}

static void on_response(Workspace* ws, uint32_t idx, yyjson_val* root) {
    yyjson_val* id_val = lsp_json_get(root, "id");
    if (!yyjson_is_uint(id_val)) {
        return;
    }
    LspServer* srv = server_at(ws, idx);
    LspPending pending = { 0 };
    if (!lsp_server_take_pending(srv, yyjson_get_uint(id_val), &pending) || pending.cancelled) {
        return;
    }
    switch (pending.kind) {
    case LSP_REQ_INITIALIZE:
        (void)on_initialized(ws, idx, root);
        break;
    case LSP_REQ_SHUTDOWN:
        (void)send_exit(srv);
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
        lfeat_on_response(ws, idx, &pending, root);
        break;
    }
}

static ExecStatus reply(LspServer* srv, LspJson* msg) {
    ExecStatus st = lsp_server_send(srv, msg);
    lsp_json_free(msg);
    return st;
}

static yyjson_val* section_value(yyjson_val* root, ByteSlice section) {
    yyjson_val* cur = root;
    uint64_t pos = 0;
    while (cur != nullptr && pos < section.len) {
        uint64_t dot = section.len;
        (void)slice_find_byte(slice_drop(section, pos), '.', &dot);
        uint64_t end = dot == section.len ? section.len : pos + dot;
        cur = yyjson_is_obj(cur)
                  ? yyjson_obj_getn(cur, (const char*)section.ptr + pos, (size_t)(end - pos))
                  : nullptr;
        pos = end + 1U;
    }
    return cur;
}

static ExecStatus answer_configuration(LspServer* srv, yyjson_val* items, LspJson* msg) {
    yyjson_doc* settings = nullptr;
    if (srv->settings.len > 0) {
        settings = yyjson_read_opts(
            (char*)srv->settings.data, (size_t)srv->settings.len, YYJSON_READ_NOFLAG,
            lsp_json_alc(), nullptr
        );
    }
    yyjson_val* root = settings != nullptr ? yyjson_doc_get_root(settings) : nullptr;
    uint64_t count = yyjson_is_arr(items) ? (uint64_t)yyjson_arr_size(items) : 0;
    yyjson_mut_val* out = yyjson_mut_arr(msg->doc);
    ExecStatus st = out != nullptr ? STATUS_OK : STATUS_ERR_OOM;
    for (uint64_t i = 0; st == STATUS_OK && i < min_u64(count, CONFIG_ITEMS_MAX); i += 1U) {
        yyjson_val* item = yyjson_arr_get(items, (size_t)i);
        ByteSlice section = lsp_json_slice(lsp_json_get(item, "section"));
        yyjson_val* found = section.len == 0 ? root : section_value(root, section);
        yyjson_mut_val* copy =
            found != nullptr ? yyjson_val_mut_copy(msg->doc, found) : yyjson_mut_null(msg->doc);
        if (copy == nullptr || !yyjson_mut_arr_add_val(out, copy)) {
            st = STATUS_ERR_OOM;
        }
    }
    yyjson_doc_free(settings);
    if (st == STATUS_OK) {
        (void)yyjson_mut_obj_remove_key(msg->root, "result");
        (void)yyjson_mut_obj_add_val(msg->doc, msg->root, "result", out);
    }
    return st;
}

static ExecStatus answer_apply_edit(Workspace* ws, uint32_t idx, yyjson_val* root, LspJson* msg) {
    bool applied = false;
    HeapBuf reason = { 0 };
    heap_buf_init(&reason);
    lfeat_apply_edit_request(ws, idx, lsp_json_get(root, "params"), &applied, &reason);
    yyjson_mut_val* out = yyjson_mut_obj(msg->doc);
    yyjson_mut_obj_add_bool(msg->doc, out, "applied", applied);
    ExecStatus st = STATUS_OK;
    if (!applied && reason.len > 0) {
        st = lsp_json_obj_add_str(msg, out, "failureReason", heap_slice(&reason));
    }
    heap_buf_destroy(&reason);
    (void)yyjson_mut_obj_remove_key(msg->root, "result");
    (void)yyjson_mut_obj_add_val(msg->doc, msg->root, "result", out);
    return st;
}

static ExecStatus answer_request(Workspace* ws, uint32_t idx, yyjson_val* root, ByteSlice method) {
    LspServer* srv = server_at(ws, idx);
    yyjson_val* id = lsp_json_get(root, "id");
    LspJson msg = { 0 };
    ExecStatus st = lsp_json_begin_response(&msg, id);
    if (st != STATUS_OK) {
        return st;
    }
    yyjson_mut_doc* d = msg.doc;
    if (slice_eq(method, slice_from_cstr("workspace/configuration"))) {
        st = answer_configuration(srv, lsp_json_get(lsp_json_get(root, "params"), "items"), &msg);
    } else if (slice_eq(method, slice_from_cstr("workspace/workspaceFolders"))) {
        HeapBuf uri = { 0 };
        heap_buf_init(&uri);
        st = lsp_uri_from_path(heap_slice(&srv->root), &uri);
        yyjson_mut_val* out = yyjson_mut_arr(d);
        yyjson_mut_val* folder = yyjson_mut_arr_add_obj(d, out);
        if (st == STATUS_OK) {
            st = lsp_json_obj_add_str(&msg, folder, "uri", heap_slice(&uri));
        }
        heap_buf_destroy(&uri);
        (void)yyjson_mut_obj_remove_key(msg.root, "result");
        (void)yyjson_mut_obj_add_val(d, msg.root, "result", out);
    } else if (slice_eq(method, slice_from_cstr("workspace/applyEdit"))) {
        st = answer_apply_edit(ws, idx, root, &msg);
    } else if (slice_eq(method, slice_from_cstr("workspace/semanticTokens/refresh"))) {
        for (BufferId buf_id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(buf_id);
             buf_id = ws_buffer_next_id(ws, buf_id)) {
            LspDoc* doc = doc_of(ws, buf_id);
            if (doc_on(ws, doc, idx) && doc->state == LSP_DOC_OPEN) {
                doc->sem_tokens.stale = true;
                doc->sem_tokens.due_ns = 0;
            }
        }
        st = STATUS_OK;
    } else if (slice_eq(method, slice_from_cstr("window/workDoneProgress/create"))
               || slice_eq(method, slice_from_cstr("client/registerCapability"))
               || slice_eq(method, slice_from_cstr("client/unregisterCapability"))
               || slice_eq(method, slice_from_cstr("window/showMessageRequest"))) {
        st = STATUS_OK;
    } else {
        st = lsp_json_set_error(&msg, RPC_METHOD_NOT_FOUND, slice_from_cstr("method not found"));
    }
    if (st != STATUS_OK) {
        lsp_json_free(&msg);
        return st;
    }
    return reply(srv, &msg);
}

static LspPos read_pos(yyjson_val* pos, bool* ok) {
    LspPos out = { 0 };
    *ok = lsp_json_u32(lsp_json_get(pos, "line"), &out.line)
          && lsp_json_u32(lsp_json_get(pos, "character"), &out.character);
    return out;
}

static LspSeverity read_severity(yyjson_val* val) {
    uint32_t sev = 0;
    if (lsp_json_u32(val, &sev) && sev >= LSP_SEV_ERROR && sev <= LSP_SEV_HINT) {
        return (LspSeverity)sev;
    }
    return LSP_SEV_ERROR;
}

static BufferId find_doc_by_uri(Workspace* ws, uint32_t idx, ByteSlice uri) {
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const LspDoc* doc = doc_of(ws, id);
        if (doc_on(ws, doc, idx) && doc->state == LSP_DOC_OPEN
            && lsp_uri_equal(heap_slice(&doc->uri), uri)) {
            return id;
        }
    }
    return BUFFER_NULL;
}

static ExecStatus store_diagnostics(Workspace* ws, uint32_t idx, BufferId id, yyjson_val* list) {
    LspDoc* doc = doc_of(ws, id);
    LspEncoding enc = server_at(ws, idx)->enc;
    lsp_diags_clear(&doc->diags);
    yyjson_arr_iter iter = yyjson_arr_iter_with(list);
    yyjson_val* item = nullptr;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
        yyjson_val* range = lsp_json_get(item, "range");
        bool ok_start = false;
        bool ok_end = false;
        LspPos start = read_pos(lsp_json_get(range, "start"), &ok_start);
        LspPos end = read_pos(lsp_json_get(range, "end"), &ok_end);
        if (!ok_start || !ok_end) {
            continue;
        }
        uint64_t from = lsp_mirror_byte_from_pos(&doc->mirror, enc, start);
        uint64_t to = lsp_mirror_byte_from_pos(&doc->mirror, enc, end);
        st = lsp_diags_push(
            &doc->diags, from, to, read_severity(lsp_json_get(item, "severity")),
            lsp_json_slice(lsp_json_get(item, "message"))
        );
    }
    if (st == STATUS_OK) {
        st = lsp_diags_finish(&doc->diags);
    }
    return st;
}

static ExecStatus on_publish(Workspace* ws, uint32_t idx, yyjson_val* params, bool* changed) {
    ByteSlice uri = lsp_json_slice(lsp_json_get(params, "uri"));
    yyjson_val* list = lsp_json_get(params, "diagnostics");
    if (uri.len == 0 || !yyjson_is_arr(list)) {
        return STATUS_OK;
    }
    BufferId id = find_doc_by_uri(ws, idx, uri);
    if (buffer_id_is_null(id)) {
        return STATUS_OK;
    }
    yyjson_val* version = lsp_json_get(params, "version");
    uint32_t seen = 0;
    if (yyjson_is_int(version)) {
        if (!lsp_json_u32(version, &seen) || seen != doc_of(ws, id)->version) {
            return STATUS_OK;
        }
    } else if (version != nullptr && !yyjson_is_null(version)) {
        return STATUS_OK;
    }
    *changed = true;
    return store_diagnostics(ws, idx, id, list);
}

static void on_show_message(Workspace* ws, uint32_t idx, yyjson_val* params, bool log_only) {
    ByteSlice text = lsp_json_slice(lsp_json_get(params, "message"));
    uint32_t type = 0;
    (void)lsp_json_u32(lsp_json_get(params, "type"), &type);
    LspServer* srv = server_at(ws, idx);
    lsp_server_log(srv, text);
    lsp_server_log(srv, slice_from_cstr("\n"));
    if (log_only || type > SHOW_MESSAGE_INFO || type < SHOW_MESSAGE_ERROR) {
        return;
    }
    uint64_t eol = text.len;
    (void)slice_find_byte(text, '\n', &eol);
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("lsp "));
    msgbuf_append(&msg, server_lang(ws, srv));
    msgbuf_append(
        &msg, slice_from_cstr(
                  type == SHOW_MESSAGE_ERROR     ? " error: "
                  : type == SHOW_MESSAGE_WARNING ? " warning: "
                                                 : ": "
              )
    );
    msgbuf_append(&msg, slice_take(text, eol));
    msgbuf_publish(ws, &msg);
}

static ExecStatus on_notification(
    Workspace* ws,
    uint32_t idx,
    yyjson_val* root,
    ByteSlice method,
    bool* changed
) {
    yyjson_val* params = lsp_json_get(root, "params");
    if (slice_eq(method, slice_from_cstr("textDocument/publishDiagnostics"))) {
        return on_publish(ws, idx, params, changed);
    }
    if (slice_eq(method, slice_from_cstr("window/showMessage"))) {
        on_show_message(ws, idx, params, false);
        *changed = true;
    } else if (slice_eq(method, slice_from_cstr("window/logMessage"))) {
        on_show_message(ws, idx, params, true);
    }
    return STATUS_OK;
}

static bool valid_id(yyjson_val* id) {
    return yyjson_is_str(id) || yyjson_is_int(id);
}

static ExecStatus handle_message(Workspace* ws, uint32_t idx, yyjson_val* root, bool* changed) {
    if (!yyjson_is_obj(root)) {
        return STATUS_OK;
    }
    yyjson_val* method = lsp_json_get(root, "method");
    yyjson_val* id = lsp_json_get(root, "id");
    if (yyjson_is_str(method)) {
        if (id == nullptr) {
            return on_notification(ws, idx, root, lsp_json_slice(method), changed);
        }
        if (!valid_id(id)) {
            return STATUS_OK;
        }
        *changed = true;
        return answer_request(ws, idx, root, lsp_json_slice(method));
    }
    if (id != nullptr) {
        on_response(ws, idx, root);
        *changed = true;
    }
    return STATUS_OK;
}

static ExecStatus drain_messages(Workspace* ws, uint32_t idx, bool* changed, bool* gone) {
    LspServer* srv = server_at(ws, idx);
    for (uint32_t n = 0; n < MESSAGES_PER_PASS; n += 1U) {
        LspMessage msg = { 0 };
        LspNext next = lsp_server_next(srv, &msg);
        if (next == LSP_NEXT_NONE) {
            return STATUS_OK;
        }
        if (next == LSP_NEXT_ERR_OOM) {
            return STATUS_ERR_OOM;
        }
        if (next != LSP_NEXT_MESSAGE) {
            server_gone(ws, idx, DEATH_PROTOCOL);
            *gone = true;
            return STATUS_OK;
        }
        ExecStatus st = handle_message(ws, idx, msg.root, changed);
        lsp_message_free(&msg);
        if (st != STATUS_OK) {
            return st;
        }
        if (srv->state == LSP_SRV_FREE) {
            *gone = true;
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

static ExecStatus service_server(Workspace* ws, uint32_t idx, bool* changed) {
    LspServer* srv = server_at(ws, idx);
    if (srv->state == LSP_SRV_FREE) {
        return STATUS_OK;
    }
    lsp_server_pump(srv);
    bool gone = false;
    ExecStatus st = drain_messages(ws, idx, changed, &gone);
    if (st != STATUS_OK || gone) {
        return st;
    }
    if (srv->exit_sent && !lsp_server_wants_write(srv)
        && process_stream_fd(srv->proc, PROC_STDIN) >= 0) {
        process_close_stream(srv->proc, PROC_STDIN);
    }
    uint64_t now = fs_monotonic_ns();
    if (process_poll_exit(srv->proc)) {
        server_gone(ws, idx, DEATH_EXITED);
        *changed = true;
        return STATUS_OK;
    }
    if (srv->io_dead && srv->state != LSP_SRV_STOPPING) {
        server_gone(ws, idx, DEATH_EXITED);
        *changed = true;
        return STATUS_OK;
    }
    if (srv->deadline_ns != 0 && now >= srv->deadline_ns) {
        server_gone(ws, idx, srv->state == LSP_SRV_STARTING ? DEATH_TIMEOUT : DEATH_EXITED);
        *changed = true;
    }
    return STATUS_OK;
}

bool lsp_has_servers(const Workspace* ws) {
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        if (ws->lsp.servers[i].state != LSP_SRV_FREE) {
            return true;
        }
    }
    return false;
}

uint32_t lsp_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        const LspServer* srv = &ws->lsp.servers[i];
        if (srv->state == LSP_SRV_FREE) {
            continue;
        }
        for (uint32_t s = 0; s < PROC_STREAM_COUNT; s += 1U) {
            int32_t stream_fd = process_stream_fd(srv->proc, (ProcStream)s);
            bool wanted = s == (uint32_t)PROC_STDIN ? lsp_server_wants_write(srv) : stream_fd >= 0;
            if (!wanted || n >= cap) {
                continue;
            }
            out[n] = (PollEntry){
                .fd = stream_fd,
                .events = s == (uint32_t)PROC_STDIN ? PROC_POLL_OUT : PROC_POLL_IN,
                .revents = 0,
                .tag = (i << 2) | s,
            };
            n += 1U;
        }
    }
    return n;
}

int32_t lsp_poll_timeout_ms(const Workspace* ws) {
    int32_t best = -1;
    uint64_t now = fs_monotonic_ns();
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        const LspServer* srv = &ws->lsp.servers[i];
        if (srv->state == LSP_SRV_FREE) {
            continue;
        }
        int32_t ms = -1;
        if (lsp_server_has_buffered(srv)) {
            ms = 0;
        } else if (srv->state == LSP_SRV_STOPPING) {
            ms = i32_from_u64(STOPPING_POLL_MS);
        }
        if (srv->deadline_ns != 0) {
            uint64_t left = srv->deadline_ns > now ? (srv->deadline_ns - now) / NS_PER_MS + 1U : 0;
            int32_t until = i32_from_u64(min_u64(left, (uint64_t)INT32_MAX));
            ms = ms < 0 || until < ms ? until : ms;
        }
        if (ms >= 0 && (best < 0 || ms < best)) {
            best = ms;
        }
    }
    int32_t overlay = lfeat_overlay_timeout_ms(ws);
    if (overlay >= 0 && (best < 0 || overlay < best)) {
        best = overlay;
    }
    return best;
}

[[nodiscard]] ExecStatus lsp_handle_poll(Workspace* ws, bool* out_changed) {
    assert(ws != nullptr);
    assert(out_changed != nullptr);
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        ExecStatus st = service_server(ws, i, out_changed);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return lfeat_overlay_tick(ws);
}

[[nodiscard]] ExecStatus lsp_tick(Workspace* ws) {
    assert(ws != nullptr);
    return lfeat_overlay_tick(ws);
}

void lsp_stop(Workspace* ws, ByteSlice lang) {
    assert(ws != nullptr);
    uint64_t deadline = fs_monotonic_ns() + (uint64_t)LSP_SHUTDOWN_MS * NS_PER_MS;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        const LspServer* srv = &ws->lsp.servers[i];
        if (srv->state != LSP_SRV_FREE && (lang.len == 0 || slice_eq(server_lang(ws, srv), lang))) {
            (void)begin_stop(ws, i, deadline);
        }
    }
}

[[nodiscard]] ExecStatus lsp_restart(Workspace* ws, ByteSlice lang) {
    assert(ws != nullptr);
    uint64_t deadline = fs_monotonic_ns() + (uint64_t)LSP_SHUTDOWN_MS * NS_PER_MS;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        const LspServer* srv = &ws->lsp.servers[i];
        if (srv->state != LSP_SRV_FREE && (lang.len == 0 || slice_eq(server_lang(ws, srv), lang))) {
            (void)begin_stop(ws, i, deadline);
        }
    }
    for (uint32_t i = 0; i < LSP_CONFIGS_MAX; i += 1U) {
        LspConfig* cfg = &ws->lsp.configs[i];
        if (cfg->used && (lang.len == 0 || slice_eq(cfg_lang(cfg), lang))) {
            cfg->crashes = 0;
        }
    }
    return lsp_sync_all(ws);
}

[[nodiscard]] ExecStatus lsp_restart_changed(Workspace* ws) {
    assert(ws != nullptr);
    uint64_t deadline = fs_monotonic_ns() + (uint64_t)LSP_SHUTDOWN_MS * NS_PER_MS;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        const LspServer* srv = &ws->lsp.servers[i];
        if (srv->state == LSP_SRV_FREE || srv->state == LSP_SRV_STOPPING) {
            continue;
        }
        const LspConfig* cfg = &ws->lsp.configs[srv->config];
        bool same = slice_eq(heap_slice(&srv->command), heap_slice(&cfg->command))
                    && slice_eq(heap_slice(&srv->settings), heap_slice(&cfg->settings));
        if (!same) {
            (void)begin_stop(ws, i, deadline);
        }
    }
    return lsp_sync_all(ws);
}

void lsp_shutdown_all(Workspace* ws, uint32_t budget_ms) {
    assert(ws != nullptr);
    uint64_t start = fs_monotonic_ns();
    uint64_t deadline = start + (uint64_t)budget_ms * NS_PER_MS;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        (void)begin_stop(ws, i, deadline);
    }
    while (lsp_has_servers(ws) && fs_monotonic_ns() < deadline) {
        PollEntry fds[LSP_POLL_CAP];
        uint32_t count = lsp_poll_fds(ws, fds, LSP_POLL_CAP);
        int32_t timeout = lsp_poll_timeout_ms(ws);
        bool expired = false;
        if (poll_wait(fds, count, timeout < 0 ? i32_from_u64(STOPPING_POLL_MS) : timeout, &expired)
            != STATUS_OK) {
            break;
        }
        bool changed = false;
        if (lsp_handle_poll(ws, &changed) != STATUS_OK) {
            break;
        }
    }
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        LspServer* srv = server_at(ws, i);
        if (srv->state != LSP_SRV_FREE) {
            unbind_all(ws, i, false);
            lsp_server_release(srv);
        }
    }
}

void lsp_init(Lsp* lsp) {
    assert(lsp != nullptr);
    *lsp = (Lsp){ 0 };
    for (uint32_t i = 0; i < LSP_CONFIGS_MAX; i += 1U) {
        heap_buf_init(&lsp->configs[i].command);
        heap_buf_init(&lsp->configs[i].markers);
        heap_buf_init(&lsp->configs[i].settings);
    }
}

void lsp_destroy(Lsp* lsp) {
    assert(lsp != nullptr);
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        if (lsp->servers[i].state != LSP_SRV_FREE) {
            lsp_server_release(&lsp->servers[i]);
        }
    }
    for (uint32_t i = 0; i < LSP_CONFIGS_MAX; i += 1U) {
        heap_buf_destroy(&lsp->configs[i].command);
        heap_buf_destroy(&lsp->configs[i].markers);
        heap_buf_destroy(&lsp->configs[i].settings);
    }
}

bool lsp_supported(void) {
    return true;
}

typedef struct {
    HeapBuf edits;
    HeapBuf ins;
    PageList* changes;
    bool need_full;
} StepScratch;

static ExecStatus read_inserted(
    const Buffer* buf,
    NodeId root,
    uint64_t pos,
    uint64_t len,
    HeapBuf* out
) {
    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, buffer_pieces(buf), root, pos);
    ByteSlice chunk = slice_empty();
    uint64_t done = 0;
    while (done < len && piece_cursor_next_chunk(&cur, &chunk)) {
        uint64_t take = min_u64(chunk.len, len - done);
        ExecStatus st = heap_buf_append(out, chunk.ptr, take);
        if (st != STATUS_OK) {
            return st;
        }
        done += take;
    }
    return done == len ? STATUS_OK : STATUS_ERR_CONFLICT;
}

static ExecStatus gather_step(
    const Buffer* buf,
    NodeId root,
    const ChangeSet* cs,
    bool inverse,
    StepScratch* sc
) {
    sc->edits.len = 0;
    sc->ins.len = 0;
    const Change* items = change_set_items(cs);
    const uint64_t* moved = change_set_new_starts(cs);
    uint64_t count = change_set_count(cs);
    for (uint64_t i = 0; i < count; i += 1U) {
        LspEdit e = {
            .pos = inverse ? moved[i] : items[i].pos,
            .del_len = inverse ? items[i].inserted_len : items[i].deleted_len,
            .ins_len = inverse ? items[i].deleted_len : items[i].inserted_len,
            .new_pos = inverse ? items[i].pos : moved[i],
        };
        ExecStatus st = heap_buf_append(&sc->edits, &e, sizeof(e));
        if (st == STATUS_OK) {
            st = read_inserted(buf, root, e.new_pos, e.ins_len, &sc->ins);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus apply_step(LspDoc* doc, LspEncoding enc, bool incremental, StepScratch* sc) {
    LspMirrorApply apply = {
        .encoding = enc,
        .incremental = incremental,
        .edits = (const LspEdit*)sc->edits.data,
        .count = sc->edits.len / (uint64_t)sizeof(LspEdit),
        .inserted = heap_slice(&sc->ins),
    };
    return lsp_mirror_apply(&doc->mirror, &apply, sc->changes, &sc->need_full);
}

static ExecStatus send_did_change(
    LspServer* srv,
    LspDoc* doc,
    const LspMirror* mirror,
    PageList* changes,
    bool full
) {
    PageList* body = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &body);
    if (st == STATUS_OK) {
        st = begin_body(body, "textDocument/didChange");
    }
    if (st == STATUS_OK) {
        st = jsonw_string(body, heap_slice(&doc->uri));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr(",\"version\":"));
    }
    if (st == STATUS_OK) {
        st = jsonw_u64(body, doc->version);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("},\"contentChanges\":["));
    }
    if (st == STATUS_OK && full) {
        st = lsp_mirror_emit_full(mirror, body);
    }
    uint64_t changes_len = page_list_length(changes);
    for (uint64_t off = 0; st == STATUS_OK && !full && off < changes_len;) {
        ByteSlice chunk = page_list_chunk(changes, off);
        st = page_list_append(body, chunk);
        off += chunk.len;
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("]}}"));
    }
    if (st == STATUS_OK) {
        st = send_json_body(srv, body);
    }
    page_list_destroy(body);
    return st;
}

static ExecStatus finish_sync(Workspace* ws, BufferId id, StepScratch* sc, bool resync) {
    LspDoc* doc = doc_of(ws, id);
    LspServer* srv = server_at(ws, doc->server - 1U);
    const Buffer* buf = ws_buffer_const(ws, id)->buf;
    bool full = sc->need_full || resync || srv->sync == LSP_SYNC_FULL;
    if (resync || doc->mirror.text.len != buffer_total_bytes(buf)) {
        ExecStatus st = lsp_mirror_load_buffer(&doc->mirror, buf);
        if (st == STATUS_ERR_OVERFLOW) {
            lsp_detach_buffer(ws, id);
            ws_set_message(ws, "lsp: buffer too large to sync (over 64 MiB)");
            return STATUS_OK;
        }
        if (st != STATUS_OK) {
            return st;
        }
        full = true;
    }
    if (srv->sync == LSP_SYNC_NONE) {
        return STATUS_OK;
    }
    doc->version += 1U;
    return send_did_change(srv, doc, &doc->mirror, sc->changes, full);
}

static ExecStatus scratch_init(StepScratch* sc) {
    *sc = (StepScratch){ 0 };
    heap_buf_init(&sc->edits);
    heap_buf_init(&sc->ins);
    return page_list_create(allocator_heap(), &sc->changes);
}

static void scratch_destroy(StepScratch* sc) {
    heap_buf_destroy(&sc->edits);
    heap_buf_destroy(&sc->ins);
    page_list_destroy(sc->changes);
}

static bool doc_live(Workspace* ws, BufferId id) {
    LspDoc* doc = doc_of(ws, id);
    return doc->state == LSP_DOC_OPEN && doc->server != 0
           && server_at(ws, doc->server - 1U)->state == LSP_SRV_RUNNING;
}

static ExecStatus revive_if_crashed(Workspace* ws, BufferId id) {
    if (!doc_of(ws, id)->crashed) {
        return STATUS_OK;
    }
    return lsp_sync_buffer(ws, id);
}

[[nodiscard]] ExecStatus lsp_on_changes(Workspace* ws, BufferId buffer, const ChangeSet* changes) {
    assert(ws != nullptr);
    LspDoc* doc = doc_of(ws, buffer);
    lsp_diags_map(&doc->diags, changes);
    lsp_hints_map(&doc->hints, changes, &ws->lspui.virt_epoch);
    lsp_symbols_map(&doc->symbols, changes);
    lsp_sem_map(&doc->sem_tokens, changes);
    if (!doc_live(ws, buffer)) {
        return revive_if_crashed(ws, buffer);
    }
    if (change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    const Buffer* buf = ws_buffer_const(ws, buffer)->buf;
    LspServer* srv = server_at(ws, doc->server - 1U);
    StepScratch sc = { 0 };
    ExecStatus st = scratch_init(&sc);
    bool incremental = srv->sync == LSP_SYNC_INCREMENTAL;
    if (st == STATUS_OK) {
        st = gather_step(buf, buffer_active_root(buf), changes, false, &sc);
    }
    bool resync = false;
    if (st == STATUS_OK) {
        st = apply_step(doc, srv->enc, incremental, &sc);
    }
    if (st == STATUS_ERR_CONFLICT) {
        resync = true;
        st = STATUS_OK;
    }
    if (st == STATUS_OK) {
        st = finish_sync(ws, buffer, &sc, resync);
    }
    scratch_destroy(&sc);
    return st;
}

[[nodiscard]] ExecStatus lsp_on_undo_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
) {
    assert(ws != nullptr);
    LspDoc* doc = doc_of(ws, buffer);
    const Buffer* buf = ws_buffer_const(ws, buffer)->buf;
    lsp_diags_map_steps(&doc->diags, buffer_undo_tree(buf), steps, count);
    lsp_hints_map_steps(&doc->hints, buffer_undo_tree(buf), steps, count, &ws->lspui.virt_epoch);
    lsp_symbols_map_steps(&doc->symbols, buffer_undo_tree(buf), steps, count);
    lsp_sem_map_steps(&doc->sem_tokens, buffer_undo_tree(buf), steps, count);
    if (!doc_live(ws, buffer)) {
        return revive_if_crashed(ws, buffer);
    }
    if (count == 0) {
        return STATUS_OK;
    }
    LspServer* srv = server_at(ws, doc->server - 1U);
    StepScratch sc = { 0 };
    ExecStatus st = scratch_init(&sc);
    bool incremental = srv->sync == LSP_SYNC_INCREMENTAL;
    bool resync = false;
    for (uint64_t i = 0; st == STATUS_OK && !resync && i < count; i += 1U) {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), steps[i].node_id);
        NodeId root = undo_node_tree_root(node);
        if (steps[i].is_inverse) {
            UndoId parent = undo_node_parent(node);
            if (undo_id_is_null(parent)) {
                resync = true;
                break;
            }
            root = undo_node_tree_root(undo_tree_get_const(buffer_undo_tree(buf), parent));
        }
        st = gather_step(buf, root, undo_node_changes(node), steps[i].is_inverse, &sc);
        if (st == STATUS_OK) {
            st = apply_step(doc, srv->enc, incremental, &sc);
        }
        if (st == STATUS_ERR_CONFLICT) {
            resync = true;
            st = STATUS_OK;
        }
    }
    if (st == STATUS_OK) {
        st = finish_sync(ws, buffer, &sc, resync);
    }
    scratch_destroy(&sc);
    return st;
}

void lsp_on_saved(Workspace* ws, BufferId buffer) {
    assert(ws != nullptr);
    if (!doc_live(ws, buffer)) {
        return;
    }
    LspDoc* doc = doc_of(ws, buffer);
    LspServer* srv = server_at(ws, doc->server - 1U);
    if (!srv->save_notify) {
        return;
    }
    PageList* body = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &body);
    if (st == STATUS_OK) {
        st = begin_body(body, "textDocument/didSave");
    }
    if (st == STATUS_OK) {
        st = jsonw_string(body, heap_slice(&doc->uri));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("}"));
    }
    if (st == STATUS_OK && srv->save_text) {
        st = jsonw_raw(body, slice_from_cstr(",\"text\":"));
        if (st == STATUS_OK) {
            st = jsonw_string(body, heap_slice(&doc->mirror.text));
        }
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(body, slice_from_cstr("}}"));
    }
    if (st == STATUS_OK) {
        (void)send_json_body(srv, body);
    }
    page_list_destroy(body);
}

LspServer* lsp_server_of(Workspace* ws, BufferId buffer) {
    LspDoc* doc = doc_of(ws, buffer);
    if (doc->server == 0) {
        return nullptr;
    }
    LspServer* srv = server_at(ws, doc->server - 1U);
    return srv->state == LSP_SRV_RUNNING ? srv : nullptr;
}

[[nodiscard]] ExecStatus lsp_request_begin(
    Workspace* ws,
    BufferId buffer,
    LspReqKind kind,
    ByteSlice method,
    uint64_t aux,
    LspRequest* req,
    yyjson_mut_val** out_params
) {
    assert(ws != nullptr);
    *req = (LspRequest){ 0 };
    LspServer* srv = lsp_server_of(ws, buffer);
    LspDoc* doc = doc_of(ws, buffer);
    if (srv == nullptr || doc->state != LSP_DOC_OPEN) {
        return STATUS_ERR_NOT_FOUND;
    }
    ExecStatus st = lsp_server_add_pending(srv, kind, buffer.raw, doc->version, aux, &req->id);
    if (st == STATUS_OK) {
        st = lsp_json_begin_request(&req->json, req->id, method, out_params);
    }
    if (st != STATUS_OK) {
        LspPending dropped = { 0 };
        if (req->id != 0) {
            (void)lsp_server_take_pending(srv, req->id, &dropped);
        }
        return st;
    }
    req->server = doc->server;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_request_send(Workspace* ws, LspRequest* req) {
    LspServer* srv = server_at(ws, req->server - 1U);
    ExecStatus st = lsp_server_send(srv, &req->json);
    if (st != STATUS_OK) {
        lsp_request_abort(ws, req);
        return st;
    }
    lsp_json_free(&req->json);
    return STATUS_OK;
}

void lsp_request_abort(Workspace* ws, LspRequest* req) {
    LspServer* srv = server_at(ws, req->server - 1U);
    LspPending dropped = { 0 };
    (void)lsp_server_take_pending(srv, req->id, &dropped);
    lsp_json_free(&req->json);
}

[[nodiscard]] ExecStatus lsp_request_cancel(Workspace* ws, BufferId buffer, uint64_t id) {
    LspServer* srv = lsp_server_of(ws, buffer);
    if (srv == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return lsp_server_cancel(srv, id);
}

bool lsp_response_current(const Workspace* ws, const LspPending* pending) {
    BufferId id = { .raw = pending->buffer };
    if (!slab_is_live(ws->buffers, id.raw)) {
        return false;
    }
    return ws_buffer_const(ws, id)->lsp.version == pending->doc_version;
}
