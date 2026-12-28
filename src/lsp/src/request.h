/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "lsp/host.h"
#include "lsp/json.h"
#include "lsp/lsp.h"

#include <stdint.h>
#include <yyjson.h>

/*
 * Requests. lsp_request_begin allocates the id, records the document version the request is
 * issued against, keeps aux for the answer and returns the params object to fill with
 * yyjson_mut_* calls on req->json.doc. lsp_request_send queues it and releases the message;
 * lsp_request_abort releases it unsent and forgets the id. The answer arrives in the response
 * switch of host.c routed by kind; lsp_response_current says whether the buffer still holds the
 * version the request was issued against. Such an answer carries positions of that version, so a
 * stale one is discarded rather than converted.
 */
typedef struct {
    LspJson json;
    uint64_t id;
    uint8_t server;
} LspRequest;

[[nodiscard]] ExecStatus lsp_request_begin(
    Workspace* ws,
    BufferId buffer,
    LspReqKind kind,
    ByteSlice method,
    uint64_t aux,
    LspRequest* req,
    yyjson_mut_val** out_params
);
[[nodiscard]] ExecStatus lsp_request_send(Workspace* ws, LspRequest* req);
void lsp_request_abort(Workspace* ws, LspRequest* req);
[[nodiscard]] ExecStatus lsp_request_cancel(Workspace* ws, BufferId buffer, uint64_t id);
bool lsp_response_current(const Workspace* ws, const LspPending* pending);
