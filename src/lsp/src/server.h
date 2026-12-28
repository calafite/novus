/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/json.h"
#include "lsp/lsp.h"

#include <stdint.h>
#include <yyjson.h>

/*
 * The transport of one language server process: the child, the paged buffers of its stdio,
 * Content-Length framing, request ids and the table of requests awaiting an answer. It knows
 * nothing about documents or the editor. Nothing here blocks; every read and write is
 * non-blocking and left for the next poll when it would wait.
 */

typedef struct {
    yyjson_doc* doc;
    yyjson_val* root;
    HeapBuf body;
} LspMessage;

typedef enum : uint8_t {
    LSP_NEXT_NONE = 0,
    LSP_NEXT_MESSAGE,
    LSP_NEXT_ERR_FRAME,
    LSP_NEXT_ERR_TOO_LARGE,
    LSP_NEXT_ERR_JSON,
    LSP_NEXT_ERR_OOM,
} LspNext;

/* Starts `command` in the directory root with its three streams piped. */
[[nodiscard]] ExecStatus lsp_server_start(LspServer* s, ByteSlice command, ByteSlice root);

/* Kills the process group if still running, reaps it and releases every buffer. */
void lsp_server_release(LspServer* s);

/* Serializes and queues a message; the write itself happens in lsp_server_pump. */
[[nodiscard]] ExecStatus lsp_server_send(LspServer* s, const LspJson* msg);
[[nodiscard]] ExecStatus lsp_server_send_body(LspServer* s, const PageList* body);

/*
 * Reads what the child has written (stdout into the frame buffer, stderr into the capped log)
 * and writes as much of the queue as the pipe takes. io_dead is set once stdout reached end of
 * file or the child stopped reading.
 */
void lsp_server_pump(LspServer* s);
bool lsp_server_wants_write(const LspServer* s);

/* True when a complete frame may already be buffered, so another next call is worthwhile. */
bool lsp_server_has_buffered(const LspServer* s);

/* Takes the next complete message; the caller releases it with lsp_message_free. */
LspNext lsp_server_next(LspServer* s, LspMessage* out);
void lsp_message_free(LspMessage* msg);

[[nodiscard]] ExecStatus lsp_server_add_pending(
    LspServer* s,
    LspReqKind kind,
    uint32_t buffer,
    uint32_t doc_version,
    uint64_t aux,
    uint64_t* out_id
);

/* Copies the entry for id; false when there is none or it was cancelled. */
bool lsp_server_find_pending(const LspServer* s, uint64_t id, LspPending* out);

/* Removes the entry for id; false when there is none (an unsolicited or repeated response). */
bool lsp_server_take_pending(LspServer* s, uint64_t id, LspPending* out);

/* Sends $/cancelRequest and keeps the entry flagged so the late answer is dropped. */
[[nodiscard]] ExecStatus lsp_server_cancel(LspServer* s, uint64_t id);
uint64_t lsp_server_pending_count(const LspServer* s);

/* Appends text to the capped log that also receives the child's stderr. */
void lsp_server_log(LspServer* s, ByteSlice text);
