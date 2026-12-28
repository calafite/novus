/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "json.h"
#include "lsp/lsp.h"
#include "lsp_internal.h"

#include <yyjson.h>

typedef struct {
    yyjson_doc* doc;
    yyjson_val* root;
    ByteBuffer* body;
} LspMessage;

typedef enum : u8 {
    LSP_NEXT_NONE = 0,
    LSP_NEXT_MESSAGE,
    LSP_NEXT_ERR_FRAME,
    LSP_NEXT_ERR_TOO_LARGE,
    LSP_NEXT_ERR_JSON,
    LSP_NEXT_ERR_OOM,
} LspNext;

typedef struct {
    LspReqKind kind;
    u32 buffer;
    u32 doc_version;
    LspPendingData data;
} LspPendingSpec;

/**
 * spawn command in directory root with piped stdio streams and enter starting state.
 */
[[nodiscard]] ExecStatus lsp_server_start(
    LspServer* server,
    Allocator allocator,
    ByteSlice command,
    ByteSlice root
);

/**
 * kill and reap the child process if live and release every owned buffer.
 */
void lsp_server_release(LspServer* server);

/**
 * serialize a JSON message and append its framed bytes to the outbound queue.
 */
[[nodiscard]] ExecStatus lsp_server_send(LspServer* server, const LspJson* message);

/**
 * frame a pre-serialized JSON body and append it to the outbound queue.
 */
[[nodiscard]] ExecStatus lsp_server_send_body(LspServer* server, const PageList* body);

/**
 * perform non-blocking stderr, stdout, and stdin pipe transfers for a server.
 */
void lsp_server_pump(LspServer* server);

/**
 * return true when outbound bytes are queued and stdin remains writable.
 */
bool lsp_server_wants_write(const LspServer* server);

/**
 * return true when unread bytes remain buffered in the inbound page list.
 */
bool lsp_server_has_buffered(const LspServer* server);

/**
 * parse the next complete inbound JSON-RPC message; caller frees it with lsp_message_free.
 */
LspNext lsp_server_next(LspServer* server, LspMessage* out);

/**
 * release memory owned by a decoded inbound message.
 */
void lsp_message_free(LspMessage* message);

/**
 * record a pending outbound request and assign its monotonically increasing identifier.
 */
[[nodiscard]] ExecStatus lsp_server_add_pending(
    LspServer* server,
    LspPendingSpec spec,
    u64* out_id
);

/**
 * copy a pending request entry by id; return false when absent or cancelled.
 */
bool lsp_server_find_pending(const LspServer* server, u64 id, LspPending* out);

/**
 * remove and return a pending request entry by id; return false when absent.
 */
bool lsp_server_take_pending(LspServer* server, u64 id, LspPending* out);

/**
 * send a cancel notification and mark the pending entry so late replies are dropped.
 */
[[nodiscard]] ExecStatus lsp_server_cancel(LspServer* server, u64 id);

/**
 * return the number of pending request entries currently tracked by server.
 */
u64 lsp_server_pending_count(const LspServer* server);

/**
 * append text to the server's capped diagnostic log buffer.
 */
void lsp_server_log(LspServer* server, ByteSlice text);
