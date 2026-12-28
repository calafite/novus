/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/host.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "host_internal.h"
#include "lsp/diag.h"
#include "lsp/encoding.h"
#include "lsp/jsonw.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"
#include "lsp/uri.h"
#include "server.h"

#include <assert.h>

constexpr u32 PATH_SCRATCH_BYTES = 16384;

static const char* const LANGUAGE_IDS[][2] = {
    { "shell", "shellscript" },
    { "plain", "plaintext" },
};

typedef struct {
    HeapBuf edits;
    HeapBuf ins;
    PageList* changes;
    bool need_full;
} StepScratch;

/**
 * return true when path ends with a recognized C++ source or header extension.
 */
static bool is_cpp_path(ByteSlice path) {
    static const char* const EXTS[] = { "cc", "cpp", "cxx", "hpp", "hh", "hxx", "c++", "h++" };
    u64 dot = path.len;
    for (u64 index = 0; index < path.len; index += 1U) {
        if (path.ptr[index] == '.') {
            dot = index;
        } else if (path.ptr[index] == '/') {
            dot = path.len;
        }
    }
    if (dot >= path.len) {
        return false;
    }
    ByteSlice ext = slice_drop(path, dot + 1U);
    for (u32 index = 0; index < sizeof(EXTS) / sizeof(EXTS[0]); index += 1U) {
        if (slice_eq(ext, slice_from_cstr(EXTS[index]))) {
            return true;
        }
    }
    return false;
}

/**
 * map an editor language name and file path to its LSP languageId string.
 */
static ByteSlice language_id(ByteSlice language, ByteSlice path) {
    if (slice_eq(language, SLICE_LIT("c")) && is_cpp_path(path)) {
        return SLICE_LIT("cpp");
    }
    for (u32 index = 0; index < sizeof(LANGUAGE_IDS) / sizeof(LANGUAGE_IDS[0]); index += 1U) {
        if (slice_eq(language, slice_from_cstr(LANGUAGE_IDS[index][0]))) {
            return slice_from_cstr(LANGUAGE_IDS[index][1]);
        }
    }
    return language;
}

/**
 * resolve the LSP configuration language name for a saved buffer slot.
 */
bool lsp_buffer_language(const Workspace* workspace, const BufferSlot* slot, ByteSlice* out_lang) {
    if (buffer_file_path(slot->buf).len == 0) {
        return false;
    }
    return ws_buffer_language(workspace, slot, out_lang);
}

/**
 * queue a pre-serialized JSON body on server, marking io_dead if the output limit is exceeded.
 */
[[nodiscard]] ExecStatus host_send_json_body(LspServer* server, const PageList* body) {
    ExecStatus status = lsp_server_send_body(server, body);
    if (status == STATUS_ERR_OVERFLOW) {
        server->io_dead = true;
        return STATUS_OK;
    }
    return status;
}

/**
 * write the common JSON-RPC textDocument notification prefix for method into body.
 */
[[nodiscard]] ExecStatus host_begin_body(PageList* body, const char* method) {
    TRY(jsonw_raw(body, SLICE_LIT("{\"jsonrpc\":\"2.0\",\"method\":\"")));
    TRY(jsonw_raw(body, slice_from_cstr(method)));
    return jsonw_raw(body, SLICE_LIT("\",\"params\":{\"textDocument\":{\"uri\":"));
}

/**
 * serialize and queue a textDocument/didOpen notification for buffer id.
 */
static ExecStatus send_did_open(Workspace* workspace, BufferId id, LspServer* server) {
    LspDoc* document = host_doc_of(workspace, id);
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    ByteSlice language = slice_empty();
    static_cast(void, lsp_buffer_language(workspace, slot, &language));
    PageList* body = nullptr;
    TRY(page_list_create(allocator_heap(), &body));
    ExecStatus status = host_begin_body(body, "textDocument/didOpen");
    if (status == STATUS_OK) {
        status = jsonw_string(body, host_heap_slice(&document->uri));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT(",\"languageId\":"));
    }
    if (status == STATUS_OK) {
        status = jsonw_string(body, language_id(language, buffer_file_path(slot->buf)));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT(",\"version\":"));
    }
    if (status == STATUS_OK) {
        status = jsonw_u64(body, document->version);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT(",\"text\":"));
    }
    if (status == STATUS_OK) {
        status = jsonw_string(body, host_heap_slice(&document->mirror.text));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT("}}}"));
    }
    if (status == STATUS_OK) {
        status = host_send_json_body(server, body);
    }
    page_list_destroy(body);
    return status;
}

/**
 * reset a document's server binding and clear its cached diagnostics and overlays.
 */
void host_unbind_doc(LspDoc* document, bool crashed) {
    static_cast(void, lsp_doc_transition(&document->state, LSP_DOC_EVT_RESET));
    document->server = 0;
    document->crashed = crashed;
    lsp_diags_clear(&document->diags);
    lsp_hints_clear(&document->hints);
    lsp_symbols_clear(&document->symbols);
    lsp_sem_clear(&document->sem_tokens);
    lsp_mirror_clear(&document->mirror);
}

/**
 * unbind every open buffer currently attached to server slot index.
 */
void host_unbind_all(Workspace* workspace, u32 index, bool crashed) {
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        LspDoc* document = host_doc_of(workspace, id);
        if (host_doc_on(document, index)) {
            host_unbind_doc(document, crashed);
        }
    }
}

/**
 * load buffer text into the document mirror, send didOpen, and advance the document state.
 */
[[nodiscard]] ExecStatus host_open_doc(Workspace* workspace, BufferId id, u32 index) {
    LspServer* server = host_server_at(workspace, index);
    LspDoc* document = host_doc_of(workspace, id);
    BufferSlot* slot = ws_buffer(workspace, id);
    ExecStatus status = lsp_mirror_load_buffer(&document->mirror, slot->buf);
    if (status == STATUS_ERR_OVERFLOW) {
        ws_set_message(workspace, "lsp: buffer too large to sync (over 64 MiB)");
        host_unbind_doc(document, false);
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    document->version += 1U;
    status = send_did_open(workspace, id, server);
    if (status == STATUS_OK) {
        static_cast(void, lsp_doc_transition(&document->state, LSP_DOC_EVT_OPENED));
    }
    return status;
}

/**
 * send textDocument/didClose for a bound document.
 */
[[nodiscard]] ExecStatus host_send_did_close(Workspace* workspace, BufferId id, LspServer* server) {
    LspDoc* document = host_doc_of(workspace, id);
    PageList* body = nullptr;
    TRY(page_list_create(allocator_heap(), &body));
    ExecStatus status = host_begin_body(body, "textDocument/didClose");
    if (status == STATUS_OK) {
        status = jsonw_string(body, host_heap_slice(&document->uri));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT("}}}"));
    }
    if (status == STATUS_OK) {
        status = host_send_json_body(server, body);
    }
    page_list_destroy(body);
    return status;
}

/**
 * send didClose when open and clear the server binding and diagnostics for buffer.
 */
void lsp_detach_buffer(Workspace* workspace, BufferId buffer) {
    assert(workspace != nullptr);
    LspDoc* document = host_doc_of(workspace, buffer);
    if (document->server == 0) {
        document->crashed = false;
        return;
    }
    LspServer* server = host_server_at(workspace, static_cast(u32, document->server) - 1U);
    if (document->state == LSP_DOC_OPEN && server->state == LSP_SRV_RUNNING) {
        static_cast(void, host_send_did_close(workspace, buffer, server));
    }
    static_cast(void, lsp_doc_transition(&document->state, LSP_DOC_EVT_DETACH));
    host_unbind_doc(document, false);
}

/**
 * determine whether buffer slot wants an LSP server and return its configuration index.
 */
static bool sync_wants_server(const Workspace* workspace, const BufferSlot* slot, u32* out_config) {
    if (slot->real_path.len == 0 || slot->real_path.data[0] != '/') {
        return false;
    }
    ByteSlice language = slice_empty();
    if (!lsp_buffer_language(workspace, slot, &language)) {
        return false;
    }
    u32 config_index = lsp_config_find(&workspace->lsp, language);
    if (config_index == LSP_CONFIG_NONE) {
        return false;
    }
    if (workspace->lsp.configs[config_index].command.len == 0) {
        return false;
    }
    *out_config = config_index;
    return true;
}

/**
 * return true when document is already bound to the requested config, root, and URI.
 */
static bool binding_matches(
    const Workspace* workspace,
    const LspDoc* document,
    u32 config_index,
    ByteSlice root,
    ByteSlice uri
) {
    if (document->server == 0) {
        return false;
    }
    const LspServer* bound = &workspace->lsp.servers[static_cast(u32, document->server) - 1U];
    if (bound->config != config_index) {
        return false;
    }
    if (!slice_eq(host_heap_slice(&bound->root), root)) {
        return false;
    }
    return slice_eq(host_heap_slice(&document->uri), uri);
}

/**
 * attach buffer to an existing or newly started server matching config_index and root.
 */
static ExecStatus attach_buffer(
    Workspace* workspace,
    BufferId buffer,
    u32 config_index,
    ByteSlice root,
    ByteSlice uri
) {
    u32 slot_index = host_find_server(workspace, config_index, root);
    if (slot_index == LSP_SERVERS_MAX) {
        if (!host_starts_allowed(&workspace->lsp.configs[config_index])) {
            return STATUS_OK;
        }
        ExecStatus status = host_start_server(workspace, config_index, root, &slot_index);
        if (status != STATUS_OK) {
            if (status == STATUS_ERR_OOM) {
                return status;
            }
            return STATUS_OK;
        }
    }
    LspDoc* document = host_doc_of(workspace, buffer);
    document->uri.len = 0;
    TRY(heap_buf_append(&document->uri, uri.ptr, uri.len));
    document->server = narrow_u8(slot_index + 1U);
    document->crashed = false;
    static_cast(void, lsp_doc_transition(&document->state, LSP_DOC_EVT_ATTACH));
    if (host_server_at(workspace, slot_index)->state == LSP_SRV_RUNNING) {
        return host_open_doc(workspace, buffer, slot_index);
    }
    return STATUS_OK;
}

/**
 * re-evaluate and synchronize the server binding for one buffer.
 */
[[nodiscard]] ExecStatus lsp_sync_buffer(Workspace* workspace, BufferId buffer) {
    assert(workspace != nullptr);
    if (workspace->lsp.defer_sync) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_buffer(workspace, buffer);
    u32 config_index = LSP_CONFIG_NONE;
    if (!sync_wants_server(workspace, slot, &config_index)) {
        lsp_detach_buffer(workspace, buffer);
        return STATUS_OK;
    }
    u8 backing[PATH_SCRATCH_BYTES];
    Arena* scratch = nullptr;
    HeapBuf root = { 0 };
    HeapBuf uri = { 0 };
    heap_buf_init(&root);
    heap_buf_init(&uri);
    ExecStatus status =
        arena_create_fixed((MutByteSlice){ .ptr = backing, .len = sizeof(backing) }, &scratch);
    if (status == STATUS_OK) {
        ByteSlice real_path = host_heap_slice(&slot->real_path);
        status = lsp_find_root(scratch, real_path, &workspace->lsp.configs[config_index], &root);
        if (status == STATUS_OK) {
            status = lsp_uri_from_path(real_path, &uri);
        }
    }
    if (status == STATUS_OK) {
        ByteSlice root_slice = host_heap_slice(&root);
        ByteSlice uri_slice = host_heap_slice(&uri);
        if (!binding_matches(workspace, &slot->lsp, config_index, root_slice, uri_slice)) {
            lsp_detach_buffer(workspace, buffer);
            status = attach_buffer(workspace, buffer, config_index, root_slice, uri_slice);
        }
    }
    heap_buf_destroy(&root);
    heap_buf_destroy(&uri);
    return status;
}

/**
 * re-evaluate and synchronize server bindings for every live buffer.
 */
[[nodiscard]] ExecStatus lsp_sync_all(Workspace* workspace) {
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        TRY(lsp_sync_buffer(workspace, id));
    }
    return STATUS_OK;
}

/**
 * append inserted bytes from source at offset into out using TextSource.
 */
static ExecStatus read_inserted(TextSource source, u64 offset, u64 length, HeapBuf* out) {
    if (length == 0) {
        return STATUS_OK;
    }
    u64 total = text_source_total_bytes(source);
    if (offset > total || length > total - offset) {
        return STATUS_ERR_CONFLICT;
    }
    u64 start = out->len;
    TRY(heap_buf_resize(out, start + length));
    return text_source_read_bytes(source, byte_offset(offset), length, out->data + start);
}

/**
 * convert a ChangeSet into mirror edits and gather inserted text through TextSource.
 */
static ExecStatus gather_step(
    TextSource source,
    const ChangeSet* changes,
    bool inverse,
    StepScratch* scratch
) {
    scratch->edits.len = 0;
    scratch->ins.len = 0;
    const Change* items = change_set_items(changes);
    const u64* moved = change_set_new_starts(changes);
    u64 count = change_set_count(changes);
    for (u64 index = 0; index < count; index += 1U) {
        LspEdit edit = {
            .pos = items[index].pos,
            .del_len = items[index].deleted_len,
            .ins_len = items[index].inserted_len,
            .new_pos = moved[index],
        };
        if (inverse) {
            edit.pos = moved[index];
            edit.del_len = items[index].inserted_len;
            edit.ins_len = items[index].deleted_len;
            edit.new_pos = items[index].pos;
        }
        TRY(heap_buf_append(&scratch->edits, &edit, sizeof(edit)));
        TRY(read_inserted(source, edit.new_pos, edit.ins_len, &scratch->ins));
    }
    return STATUS_OK;
}

/**
 * apply gathered edits to document mirror and emit serialized incremental change JSON.
 */
static ExecStatus apply_step(
    LspDoc* document,
    LspEncoding encoding,
    bool incremental,
    StepScratch* scratch
) {
    LspMirrorApply apply = {
        .encoding = encoding,
        .incremental = incremental,
        .edits = reinterpret_cast(const LspEdit*, scratch->edits.data),
        .count = scratch->edits.len / static_cast(u64, sizeof(LspEdit)),
        .inserted = host_heap_slice(&scratch->ins),
    };
    return lsp_mirror_apply(&document->mirror, &apply, scratch->changes, &scratch->need_full);
}

/**
 * serialize and queue a textDocument/didChange notification.
 */
static ExecStatus send_did_change(
    LspServer* server,
    LspDoc* document,
    const LspMirror* mirror,
    PageList* changes,
    bool full
) {
    PageList* body = nullptr;
    TRY(page_list_create(allocator_heap(), &body));
    ExecStatus status = host_begin_body(body, "textDocument/didChange");
    if (status == STATUS_OK) {
        status = jsonw_string(body, host_heap_slice(&document->uri));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT(",\"version\":"));
    }
    if (status == STATUS_OK) {
        status = jsonw_u64(body, document->version);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT("},\"contentChanges\":["));
    }
    if (status == STATUS_OK && full) {
        status = lsp_mirror_emit_full(mirror, body);
    }
    u64 changes_len = page_list_length(changes);
    for (u64 offset = 0; status == STATUS_OK && !full && offset < changes_len;) {
        ByteSlice chunk = page_list_chunk(changes, offset);
        status = page_list_append(body, chunk);
        offset += chunk.len;
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT("]}}"));
    }
    if (status == STATUS_OK) {
        status = host_send_json_body(server, body);
    }
    page_list_destroy(body);
    return status;
}

/**
 * reload mirror when out of sync and emit a full or incremental didChange notification.
 */
static ExecStatus finish_sync(
    Workspace* workspace,
    BufferId id,
    StepScratch* scratch,
    bool resync
) {
    LspDoc* document = host_doc_of(workspace, id);
    LspServer* server = host_server_at(workspace, static_cast(u32, document->server) - 1U);
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    bool full = scratch->need_full || resync;
    if (!full) {
        full = server->sync == LSP_SYNC_FULL;
    }
    if (resync || document->mirror.text.len != buffer_total_bytes(buffer)) {
        ExecStatus status = lsp_mirror_load_buffer(&document->mirror, buffer);
        if (status == STATUS_ERR_OVERFLOW) {
            lsp_detach_buffer(workspace, id);
            ws_set_message(workspace, "lsp: buffer too large to sync (over 64 MiB)");
            return STATUS_OK;
        }
        if (status != STATUS_OK) {
            return status;
        }
        full = true;
    }
    if (server->sync == LSP_SYNC_NONE) {
        return STATUS_OK;
    }
    document->version += 1U;
    return send_did_change(server, document, &document->mirror, scratch->changes, full);
}

/**
 * initialize scratch buffers used while assembling one didChange notification.
 */
static ExecStatus scratch_init(StepScratch* scratch) {
    *scratch = (StepScratch){ 0 };
    heap_buf_init(&scratch->edits);
    heap_buf_init(&scratch->ins);
    return page_list_create(allocator_heap(), &scratch->changes);
}

/**
 * release scratch buffers allocated for one didChange notification.
 */
static void scratch_destroy(StepScratch* scratch) {
    heap_buf_destroy(&scratch->edits);
    heap_buf_destroy(&scratch->ins);
    page_list_destroy(scratch->changes);
}

/**
 * return true when buffer is open on a running server.
 */
static bool doc_live(Workspace* workspace, BufferId id) {
    LspDoc* document = host_doc_of(workspace, id);
    if (document->state != LSP_DOC_OPEN || document->server == 0) {
        return false;
    }
    return host_server_at(workspace, static_cast(u32, document->server) - 1U)->state
           == LSP_SRV_RUNNING;
}

/**
 * retry binding buffer when its previous server crashed.
 */
static ExecStatus revive_if_crashed(Workspace* workspace, BufferId id) {
    if (!host_doc_of(workspace, id)->crashed) {
        return STATUS_OK;
    }
    return lsp_sync_buffer(workspace, id);
}

/**
 * remap overlays and mirror committed buffer edits to the bound server.
 */
[[nodiscard]] ExecStatus lsp_on_changes(
    Workspace* workspace,
    BufferId buffer,
    const ChangeSet* changes
) {
    assert(workspace != nullptr);
    LspDoc* document = host_doc_of(workspace, buffer);
    lsp_diags_map(&document->diags, changes);
    lsp_hints_map(&document->hints, changes, &workspace->lspui.virt_epoch);
    lsp_symbols_map(&document->symbols, changes);
    lsp_sem_map(&document->sem_tokens, changes);
    if (!doc_live(workspace, buffer)) {
        return revive_if_crashed(workspace, buffer);
    }
    if (change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    const Buffer* backing = ws_buffer_const(workspace, buffer)->buf;
    LspServer* server = host_server_at(workspace, static_cast(u32, document->server) - 1U);
    StepScratch scratch = { 0 };
    TRY(scratch_init(&scratch));
    bool incremental = server->sync == LSP_SYNC_INCREMENTAL;
    ExecStatus status = gather_step(buffer_text_source(backing), changes, false, &scratch);
    bool resync = false;
    if (status == STATUS_OK) {
        status = apply_step(document, server->enc, incremental, &scratch);
    }
    if (status == STATUS_ERR_CONFLICT) {
        resync = true;
        status = STATUS_OK;
    }
    if (status == STATUS_OK) {
        status = finish_sync(workspace, buffer, &scratch, resync);
    }
    scratch_destroy(&scratch);
    return status;
}

/**
 * remap overlays and synchronize undo or redo transitions using TextSource.
 */
[[nodiscard]] ExecStatus lsp_on_undo_steps(
    Workspace* workspace,
    BufferId buffer,
    const UndoStep* steps,
    u64 count
) {
    assert(workspace != nullptr);
    LspDoc* document = host_doc_of(workspace, buffer);
    const Buffer* backing = ws_buffer_const(workspace, buffer)->buf;
    const UndoTree* tree = buffer_undo_tree(backing);
    lsp_diags_map_steps(&document->diags, tree, steps, count);
    lsp_hints_map_steps(&document->hints, tree, steps, count, &workspace->lspui.virt_epoch);
    lsp_symbols_map_steps(&document->symbols, tree, steps, count);
    lsp_sem_map_steps(&document->sem_tokens, tree, steps, count);
    if (!doc_live(workspace, buffer)) {
        return revive_if_crashed(workspace, buffer);
    }
    if (count == 0) {
        return STATUS_OK;
    }
    LspServer* server = host_server_at(workspace, static_cast(u32, document->server) - 1U);
    StepScratch scratch = { 0 };
    TRY(scratch_init(&scratch));
    bool resync = count != 1U;
    ExecStatus status = STATUS_OK;
    if (!resync) {
        const UndoNode* node = undo_tree_get_const(tree, steps[0].node_id);
        bool incremental = server->sync == LSP_SYNC_INCREMENTAL;
        status = gather_step(
            buffer_text_source(backing), undo_node_changes(node), steps[0].is_inverse, &scratch
        );
        if (status == STATUS_OK) {
            status = apply_step(document, server->enc, incremental, &scratch);
        }
        if (status == STATUS_ERR_CONFLICT) {
            resync = true;
            status = STATUS_OK;
        }
    }
    if (status == STATUS_OK) {
        status = finish_sync(workspace, buffer, &scratch, resync);
    }
    scratch_destroy(&scratch);
    return status;
}

/**
 * send textDocument/didSave when the bound server requested save notifications.
 */
void lsp_on_saved(Workspace* workspace, BufferId buffer) {
    assert(workspace != nullptr);
    if (!doc_live(workspace, buffer)) {
        return;
    }
    LspDoc* document = host_doc_of(workspace, buffer);
    LspServer* server = host_server_at(workspace, static_cast(u32, document->server) - 1U);
    if (!server->save_notify) {
        return;
    }
    PageList* body = nullptr;
    ExecStatus status = page_list_create(allocator_heap(), &body);
    if (status == STATUS_OK) {
        status = host_begin_body(body, "textDocument/didSave");
    }
    if (status == STATUS_OK) {
        status = jsonw_string(body, host_heap_slice(&document->uri));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT("}"));
    }
    if (status == STATUS_OK && server->save_text) {
        status = jsonw_raw(body, SLICE_LIT(",\"text\":"));
        if (status == STATUS_OK) {
            status = jsonw_string(body, host_heap_slice(&document->mirror.text));
        }
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(body, SLICE_LIT("}}"));
    }
    if (status == STATUS_OK) {
        static_cast(void, host_send_json_body(server, body));
    }
    page_list_destroy(body);
}
