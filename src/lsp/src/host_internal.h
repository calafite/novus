/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"

#include <yyjson.h>

constexpr u64 HOST_NS_PER_MS = 1000000ULL;
constexpr u32 HOST_STOPPING_POLL_MS = 20;
constexpr u32 HOST_MSG_CAP = 256;

typedef enum : u8 {
    HOST_DEATH_EXITED = 0,
    HOST_DEATH_PROTOCOL,
    HOST_DEATH_TIMEOUT,
    HOST_DEATH_REJECTED,
} HostDeathKind;

typedef struct {
    u8 data[HOST_MSG_CAP];
    u32 length;
} HostMsgBuf;

/**
 * append bytes to a fixed-capacity LSP status message buffer, truncating at capacity.
 */
static inline void host_msg_append(HostMsgBuf* message, ByteSlice text) {
    u64 room = HOST_MSG_CAP - message->length;
    u64 take = min_u64(text.len, room);
    if (take > 0) {
        core_memcpy(message->data + message->length, text.ptr, take);
        message->length += narrow_u32(take);
    }
}

/**
 * format an unsigned 64-bit integer in base 10 into a fixed-capacity status message buffer.
 */
static inline void host_msg_u64(HostMsgBuf* message, u64 value) {
    u8 digits[20];
    u32 count = 0;
    do {
        digits[count] = narrow_u8('0' + (value % 10U));
        value /= 10U;
        count += 1U;
    } while (value > 0);
    while (count > 0) {
        count -= 1U;
        host_msg_append(message, slice_from_parts(&digits[count], 1));
    }
}

/**
 * publish a composed status message buffer through the host ui port.
 */
static inline void host_msg_publish(const Lsp* lsp, const HostMsgBuf* message) {
    lsp->host.ui.post_message(lsp->host.context, slice_from_parts(message->data, message->length));
}

/**
 * publish a constant C string status message through the host ui port.
 */
static inline void host_say(const Lsp* lsp, const char* text) {
    lsp->host.ui.post_message(lsp->host.context, slice_from_cstr(text));
}

/**
 * return a mutable pointer to the server slot at index.
 */
[[nodiscard]] static inline LspServer* host_server_at(Lsp* lsp, u32 index) {
    return &lsp->servers[index];
}

/**
 * return a mutable pointer to the LSP document state owned by buffer_id.
 */
[[nodiscard]] static inline LspDoc* host_doc_of(const Lsp* lsp, u32 buffer_id) {
    return lsp->host.docs.get_doc(lsp->host.context, buffer_id);
}

/**
 * return the Buffer backing buffer_id through the host document port.
 */
[[nodiscard]] static inline Buffer* host_buf_of(const Lsp* lsp, u32 buffer_id) {
    return lsp->host.docs.get_buffer(lsp->host.context, buffer_id);
}

/**
 * return the next live buffer id after after_id, or 0 when exhausted.
 */
[[nodiscard]] static inline u32 host_next_doc(const Lsp* lsp, u32 after_id) {
    return lsp->host.docs.next_buffer(lsp->host.context, after_id);
}

/**
 * return true when buffer_id refers to a live buffer.
 */
[[nodiscard]] static inline bool host_is_live(const Lsp* lsp, u32 buffer_id) {
    return lsp->host.docs.is_live(lsp->host.context, buffer_id);
}

/**
 * return the host-owned LspUi popup and inflight request tracker state.
 */
[[nodiscard]] static inline LspUi* host_ui(const Lsp* lsp) {
    return lsp->host.ui.get_ui(lsp->host.context);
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
[[nodiscard]] static inline ByteSlice host_server_lang(const Lsp* lsp, const LspServer* server) {
    return host_cfg_lang(&lsp->configs[server->config]);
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
void host_server_gone(Lsp* lsp, u32 index, HostDeathKind reason);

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
 * start a server process for config_index and root directory, returning the assigned slot index.
 */
[[nodiscard]] ExecStatus host_start_server(
    Lsp* lsp,
    u32 config_index,
    ByteSlice root,
    u32* out_index
);

/**
 * return true when crash retry policy allows starting a new instance for config.
 */
bool host_starts_allowed(const LspConfig* config);

/**
 * find a live non-stopping server matching config_index and root path, or LSP_SERVERS_MAX.
 */
u32 host_find_server(const Lsp* lsp, u32 config_index, ByteSlice root);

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
[[nodiscard]] ExecStatus host_open_doc(Lsp* lsp, u32 buffer_id, u32 index);

/**
 * send textDocument/didClose for a bound document.
 */
[[nodiscard]] ExecStatus host_send_did_close(Lsp* lsp, u32 buffer_id, LspServer* server);

/**
 * reset a document's server binding and clear its cached diagnostics and overlays.
 */
void host_unbind_doc(LspDoc* document, bool crashed);

/**
 * unbind every open buffer currently attached to server slot index.
 */
void host_unbind_all(Lsp* lsp, u32 index, bool crashed);
