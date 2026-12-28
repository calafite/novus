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

#include <yyjson.h>

typedef struct {
    LspJson json;
    u64 id;
    u8 server;
} LspRequest;

typedef struct {
    BufferId buffer;
    LspReqKind kind;
    ByteSlice method;
    LspPendingData data;
} LspRequestSpec;

/**
 * allocate a request id, record version and typed payload, and begin a JSON-RPC request object.
 */
[[nodiscard]] ExecStatus lsp_request_begin(
    Workspace* workspace,
    LspRequestSpec spec,
    LspRequest* request,
    yyjson_mut_val** out_params
);

/**
 * queue an initialized request for sending and release its JSON builder state.
 */
[[nodiscard]] ExecStatus lsp_request_send(Workspace* workspace, LspRequest* request);

/**
 * drop an unsent request's pending entry and release its JSON builder state.
 */
void lsp_request_abort(Workspace* workspace, LspRequest* request);

/**
 * cancel an inflight request on the server currently bound to buffer.
 */
[[nodiscard]] ExecStatus lsp_request_cancel(Workspace* workspace, BufferId buffer, u64 id);

/**
 * return true when the target buffer still exists and matches the pending request version.
 */
bool lsp_response_current(const Workspace* workspace, const LspPending* pending);
