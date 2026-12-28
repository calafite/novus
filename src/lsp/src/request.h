/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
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
    u32 buffer_id;
    LspReqKind kind;
    ByteSlice method;
    LspPendingData data;
} LspRequestSpec;

/**
 * allocate a request id, record version and typed payload, and begin a JSON-RPC request object.
 */
[[nodiscard]] ExecStatus lsp_request_begin(
    Lsp* lsp,
    LspRequestSpec spec,
    LspRequest* request,
    yyjson_mut_val** out_params
);

/**
 * queue an initialized request for sending and release its JSON builder state.
 */
[[nodiscard]] ExecStatus lsp_request_send(Lsp* lsp, LspRequest* request);

/**
 * drop an unsent request's pending entry and release its JSON builder state.
 */
void lsp_request_abort(Lsp* lsp, LspRequest* request);

/**
 * cancel an inflight request on the server currently bound to buffer_id.
 */
[[nodiscard]] ExecStatus lsp_request_cancel(Lsp* lsp, u32 buffer_id, u64 id);

/**
 * return true when the target buffer still exists and matches the pending request version.
 */
bool lsp_response_current(const Lsp* lsp, const LspPending* pending);
