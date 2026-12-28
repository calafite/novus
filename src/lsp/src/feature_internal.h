/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"
#include "lsp_internal.h"
#include "request.h"

#include <yyjson.h>

typedef struct {
    u32 buffer_id;
    LspDoc* doc;
    LspServer* srv;
    u32 srv_idx;
    u64 head;
} LfCtx;

typedef struct {
    LspPos start;
    LspPos end;
} LfRange;

typedef struct {
    u32 files;
    u32 edits;
    u32 opened;
} LfEditStats;

typedef struct {
    Lsp* lsp;
    const LfCtx* context;
    LspRequest* request;
    LspInflight* slot;
    LspReqKind kind;
} LfSendSpec;

typedef struct {
    Lsp* lsp;
    const LfCtx* context;
    LspReqKind kind;
    const char* method;
    LspPendingData data;
} LfBeginSpec;

/**
 * resolve the focused buffer's ready server and cursor offset, reporting why when unavailable.
 */
bool lfeat_context(Lsp* lsp, u32 caps, const char* what, LfCtx* out);

/**
 * start a request with textDocument.uri populated, reporting any failure to the host.
 */
[[nodiscard]] bool lfeat_begin(LfBeginSpec spec, LspRequest* request, yyjson_mut_val** out_params);

/**
 * encode a document byte offset as a JSON {line, character} object under key.
 */
[[nodiscard]] bool lfeat_add_position(
    LspRequest* request,
    yyjson_mut_val* object,
    const char* key,
    const LfCtx* context,
    u64 byte_offset
);

/**
 * queue a request and record it as the active inflight request when slot is non-null.
 */
[[nodiscard]] ExecStatus lfeat_send(LfSendSpec spec);

/**
 * cancel the request tracked by slot if still pending on its server, then clear slot.
 */
void lfeat_supersede(Lsp* lsp, LspInflight* slot);

/**
 * find an open buffer matching path verbatim or after symlink resolution.
 */
u32 lfeat_find_buffer(const Lsp* lsp, Arena* scratch, ByteSlice path);

/**
 * publish a formatted JSON-RPC error message for server index.
 */
void lfeat_report_error(const Lsp* lsp, u32 server_index, yyjson_val* error);

/**
 * publish a language-prefixed status message for server index.
 */
void lfeat_say(const Lsp* lsp, u32 server_index, const char* text);

/**
 * return the configured language name for server index.
 */
ByteSlice lfeat_lang(const Lsp* lsp, u32 server_index);

/**
 * return true when pending belongs to the focused buffer at its current cursor offset.
 */
bool lfeat_answer_in_place(const Lsp* lsp, const LspPending* pending);

/**
 * return true when the focused view displays buffer_id.
 */
bool lfeat_focus_is(const Lsp* lsp, u32 buffer_id);

/**
 * read a JSON {line, character} position object into out.
 */
bool lfeat_read_pos(yyjson_val* value, LspPos* out);

/**
 * read and order-check a JSON {start, end} range object into out.
 */
bool lfeat_read_range(yyjson_val* range, LfRange* out);

/**
 * dispatch a JSON-RPC response message to its matching feature handler.
 */
void lfeat_on_response(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* root);

/**
 * clear inflight feature state belonging to terminated server_index.
 */
void lfeat_server_gone(Lsp* lsp, u32 server_index);

/**
 * apply a hover response payload to the host hover popup.
 */
void lfeat_on_hover(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * apply a navigation response by jumping directly or opening a location picker.
 */
void lfeat_on_navigate(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * parse a completion response and deliver it to the host completion popup.
 */
void lfeat_on_completion(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * parse a signature help response and display it through the host ui port.
 */
void lfeat_on_signature(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * apply a document or range formatting response to the target buffer.
 */
void lfeat_on_format(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * apply a rename workspace edit response and report statistics.
 */
void lfeat_on_rename(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * cache executable code actions and present them through the host action picker.
 */
void lfeat_on_code_actions(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
);

/**
 * replace cached inlay hints and tooltips for the response buffer.
 */
void lfeat_on_inlay_hints(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
);

/**
 * replace cached document symbols for the response buffer.
 */
void lfeat_on_symbols(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result);

/**
 * decode and replace cached semantic tokens for the response buffer.
 */
void lfeat_on_semantic_tokens(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
);

/**
 * execute a server-initiated workspace/applyEdit request and report outcome.
 */
void lfeat_apply_edit_request(
    Lsp* lsp,
    u32 server_index,
    yyjson_val* params,
    bool* out_applied,
    ByteBuffer* reason
);

/**
 * validate and atomically apply a WorkspaceEdit JSON object across all referenced documents.
 */
[[nodiscard]] ExecStatus lfeat_apply_workspace_edit(
    Lsp* lsp,
    u32 server_index,
    yyjson_val* edit,
    LfEditStats* out_stats,
    ByteBuffer* out_failure
);

/**
 * parse a JSON TextEdit array against mirror into a ByteBuffer of LspTextEdit entries.
 */
[[nodiscard]] ExecStatus lfeat_parse_text_edits(
    yyjson_val* array,
    const LspMirror* mirror,
    LspEncoding encoding,
    ByteBuffer* out_edits
);
