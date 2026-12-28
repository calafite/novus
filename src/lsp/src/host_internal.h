/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "lsp/lsp.h"

#include <yyjson.h>

constexpr u64 HOST_NS_PER_MS = 1000000ULL;
constexpr u32 HOST_STOPPING_POLL_MS = 20;

typedef enum : u8 {
    HOST_DEATH_EXITED = 0,
    HOST_DEATH_PROTOCOL,
    HOST_DEATH_TIMEOUT,
    HOST_DEATH_REJECTED,
} HostDeathKind;

/**
 * return a mutable pointer to the server slot at index.
 */
[[nodiscard]] static inline LspServer* host_server_at(Workspace* workspace, u32 index) {
    return &workspace->lsp.servers[index];
}

/**
 * return a mutable pointer to the LSP document state owned by buffer id.
 */
[[nodiscard]] static inline LspDoc* host_doc_of(Workspace* workspace, BufferId id) {
    return &ws_buffer(workspace, id)->lsp;
}

/**
 * return a byte slice viewing the configured language name.
 */
[[nodiscard]] static inline ByteSlice host_cfg_lang(const LspConfig* config) {
    return slice_from_parts(config->lang, config->lang_len);
}

/**
 * return the configured language name associated with a running server slot.
 */
[[nodiscard]] static inline ByteSlice host_server_lang(
    const Workspace* workspace,
    const LspServer* server
) {
    return host_cfg_lang(&workspace->lsp.configs[server->config]);
}

/**
 * return an immutable byte slice viewing a HeapBuf's live bytes.
 */
[[nodiscard]] static inline ByteSlice host_heap_slice(const HeapBuf* buffer) {
    return slice_from_parts(buffer->data, buffer->len);
}

/**
 * return true when a document is bound to server slot index.
 */
[[nodiscard]] static inline bool host_doc_on(const LspDoc* document, u32 index) {
    return document->server == index + 1U;
}

/**
 * mark a server slot terminated, report unexpected deaths, unbind documents, and release state.
 */
void host_server_gone(Workspace* workspace, u32 index, HostDeathKind reason);

/**
 * parse server initialize capabilities, sync mode, triggers, and semantic token legend.
 */
bool host_read_capabilities(LspServer* server, yyjson_val* result);

/**
 * queue the LSP initialized notification on server.
 */
[[nodiscard]] ExecStatus host_send_initialized(LspServer* server);

/**
 * queue the LSP exit notification on server and record exit_sent.
 */
[[nodiscard]] ExecStatus host_send_exit(LspServer* server);

/**
 * start a server process for config index and root directory, returning the assigned slot index.
 */
[[nodiscard]] ExecStatus host_start_server(
    Workspace* workspace,
    u32 config_index,
    ByteSlice root,
    u32* out_index
);

/**
 * return true when crash retry policy allows starting a new instance for config.
 */
bool host_starts_allowed(const LspConfig* config);

/**
 * find a live non-stopping server matching config index and root path, or LSP_SERVERS_MAX.
 */
u32 host_find_server(const Workspace* workspace, u32 config_index, ByteSlice root);

/**
 * queue a pre-serialized JSON body on server, marking io_dead if the output limit is exceeded.
 */
[[nodiscard]] ExecStatus host_send_json_body(LspServer* server, const PageList* body);

/**
 * write the common JSON-RPC textDocument notification prefix for method into body.
 */
[[nodiscard]] ExecStatus host_begin_body(PageList* body, const char* method);

/**
 * load buffer text into the document mirror, send didOpen, and advance the document state.
 */
[[nodiscard]] ExecStatus host_open_doc(Workspace* workspace, BufferId id, u32 index);

/**
 * send textDocument/didClose for a bound document.
 */
[[nodiscard]] ExecStatus host_send_did_close(Workspace* workspace, BufferId id, LspServer* server);

/**
 * reset a document's server binding and clear its cached diagnostics and overlays.
 */
void host_unbind_doc(LspDoc* document, bool crashed);

/**
 * unbind every open buffer currently attached to server slot index.
 */
void host_unbind_all(Workspace* workspace, u32 index, bool crashed);
