/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/textedit.h"
#include "editor/workspace.h"
#include "lsp/lsp.h"
#include "request.h"

#include <stdint.h>
#include <yyjson.h>

/* The focused buffer's server and the primary cursor, resolved for one feature call. */
typedef struct {
    BufferId buffer;
    LspDoc* doc;
    LspServer* srv;
    uint32_t srv_idx;
    uint64_t head;
} LfCtx;

/* False, with a message saying why, unless the buffer has a ready server with every cap bit. */
bool lfeat_context(Workspace* ws, uint32_t caps, const char* what, LfCtx* out);

/*
 * Starts a request for the context's buffer with textDocument already filled in. Failure has
 * been reported; the request is then not live.
 */
[[nodiscard]] bool lfeat_begin(
    Workspace* ws,
    const LfCtx* ctx,
    LspReqKind kind,
    const char* method,
    LspPendingData data,
    LspRequest* req,
    yyjson_mut_val** out_params
);

/* The position of a byte offset of the context's document as {line, character}. */
[[nodiscard]] bool lfeat_add_position(
    LspRequest* req,
    yyjson_mut_val* obj,
    const char* key,
    const LfCtx* ctx,
    uint64_t byte
);

/* Sends and, when slot is given, records the request as the one in flight for it. */
[[nodiscard]] ExecStatus lfeat_send(
    Workspace* ws,
    const LfCtx* ctx,
    LspRequest* req,
    LspInflight* slot,
    LspReqKind kind
);

/* Cancels the request a slot holds if the server still has it pending, and clears the slot. */
void lfeat_supersede(Workspace* ws, LspInflight* slot);

/* The open buffer for a file, matched by path as given and by its resolved path. */
BufferId lfeat_find_buffer(Workspace* ws, Arena* scratch, ByteSlice path);

void lfeat_report_error(Workspace* ws, uint32_t srv_idx, yyjson_val* error);
void lfeat_say(Workspace* ws, uint32_t srv_idx, const char* text);
ByteSlice lfeat_lang(const Workspace* ws, uint32_t srv_idx);

/* The answer is for the buffer in focus, issued at the cursor's present offset. */
bool lfeat_answer_in_place(const Workspace* ws, const LspPending* pending);

/* The focused view shows the buffer with that raw id. */
bool lfeat_focus_is(const Workspace* ws, uint32_t buffer);

/* Reads a position object; false unless line and character are 32-bit integers. */
bool lfeat_read_pos(yyjson_val* pos, LspPos* out);

typedef struct {
    LspPos start;
    LspPos end;
} LfRange;
bool lfeat_read_range(yyjson_val* range, LfRange* out);

/* Dispatch from host.c for every request kind a feature issues. */
void lfeat_on_response(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* root
);

/* Forgets what the dead server's requests left behind. */
void lfeat_server_gone(Workspace* ws, uint32_t srv_idx);

/* Feature handlers, one per request kind, called by lfeat_on_response with the result. */
void lfeat_on_hover(Workspace* ws, uint32_t srv_idx, const LspPending* pending, yyjson_val* result);
void lfeat_on_navigate(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_completion(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_signature(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_format(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_rename(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_code_actions(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);

void lfeat_on_inlay_hints(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_symbols(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);
void lfeat_on_semantic_tokens(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
);

/*
 * workspace/applyEdit from the server. *out_applied says whether the edit went in whole; when
 * it did not, reason holds a short explanation.
 */
void lfeat_apply_edit_request(
    Workspace* ws,
    uint32_t srv_idx,
    yyjson_val* params,
    bool* out_applied,
    HeapBuf* reason
);

/*
 * Applies a WorkspaceEdit: every document's edits are read and checked first and nothing is
 * changed when one is wrong. Files that are not open are opened (and left unsaved).
 * what names the operation in messages. On success the counts say what changed.
 */
typedef struct {
    uint32_t files;
    uint32_t edits;
    uint32_t opened;
} LfEditStats;

[[nodiscard]] ExecStatus lfeat_apply_workspace_edit(
    Workspace* ws,
    uint32_t srv_idx,
    yyjson_val* edit,
    LfEditStats* out_stats,
    HeapBuf* out_failure
);

/* The server-sent TextEdit[] of one document into a prepared list, ranges checked. */
[[nodiscard]] ExecStatus lfeat_parse_text_edits(
    yyjson_val* array,
    const LspMirror* mirror,
    LspEncoding enc,
    TextEditList* out
);
