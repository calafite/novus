/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "lsp/lsp.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"
#include "diag_internal.h"
#include "lsp/diag.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"
#include "lsp_internal.h"
#include "lsp_test_internal.h"
#include "mirror_internal.h"
#include "overlay_internal.h"

#include <assert.h>

/**
 * allocate an opaque empty per-document LSP state backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_doc_create(Allocator allocator, LspDoc** out_doc) {
    if (out_doc == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_doc = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspDoc), alignof(LspDoc), &raw));
    LspDoc* document = reinterpret_cast(LspDoc*, raw);
    *document = (LspDoc){ .allocator = allocator };
    lsp_mirror_init(&document->mirror, allocator);
    lsp_diags_init(&document->diags, allocator);
    lsp_hints_init(&document->hints, allocator);
    lsp_symbols_init(&document->symbols, allocator);
    lsp_sem_init(&document->sem_tokens, allocator);
    document->uri = nullptr;
    *out_doc = document;
    return STATUS_OK;
}

/**
 * release all memory owned by document and free document itself; ignores null.
 */
void lsp_doc_destroy(LspDoc* document) {
    if (document == nullptr) {
        return;
    }
    Allocator allocator = document->allocator;
    lsp_mirror_deinit(&document->mirror);
    lsp_diags_deinit(&document->diags);
    lsp_hints_deinit(&document->hints);
    lsp_symbols_deinit(&document->symbols);
    lsp_sem_deinit(&document->sem_tokens);
    byte_buffer_destroy(document->uri);
    document->uri = nullptr;
    allocator_free(allocator, document, sizeof(LspDoc));
}

/**
 * return the current document synchronization lifecycle state.
 */
[[nodiscard]] LspDocState lsp_doc_state(const LspDoc* document) {
    assert(document != nullptr);
    return document->state;
}

/**
 * return the monotonically increasing LSP document version counter.
 */
[[nodiscard]] u32 lsp_doc_version(const LspDoc* document) {
    assert(document != nullptr);
    return document->version;
}

/**
 * return the zero-based server slot index bound to document, or LSP_SERVERS_MAX when unbound.
 */
[[nodiscard]] u32 lsp_doc_server_slot(const LspDoc* document) {
    assert(document != nullptr);
    if (document->server == 0) {
        return LSP_SERVERS_MAX;
    }
    return static_cast(u32, document->server) - 1U;
}

/**
 * return a read-only handle to the document's synchronized text mirror.
 */
[[nodiscard]] const LspMirror* lsp_doc_mirror(const LspDoc* document) {
    assert(document != nullptr);
    return &document->mirror;
}

/**
 * return a read-only handle to the document's diagnostic set.
 */
[[nodiscard]] const LspDiagSet* lsp_doc_diags(const LspDoc* document) {
    assert(document != nullptr);
    return &document->diags;
}

/**
 * return a mutable pointer to a document's diagnostic set for whitebox test setup.
 */
[[nodiscard]] LspDiagSet* lsp_doc_diags_mut(LspDoc* document) {
    assert(document != nullptr);
    return &document->diags;
}

/**
 * clear the bound server slot on document to simulate an unbound document in tests.
 */
void lsp_doc_clear_server(LspDoc* document) {
    assert(document != nullptr);
    document->server = 0U;
}

/**
 * return a read-only handle to the document's inlay hint store.
 */
[[nodiscard]] const LspHints* lsp_doc_hints(const LspDoc* document) {
    assert(document != nullptr);
    return &document->hints;
}

/**
 * return a mutable pointer to a document's inlay hint store for whitebox test setup.
 */
[[nodiscard]] LspHints* lsp_doc_hints_mut(LspDoc* document) {
    assert(document != nullptr);
    return &document->hints;
}

/**
 * return a read-only handle to the document's symbol outline store.
 */
[[nodiscard]] const LspSymbols* lsp_doc_symbols(const LspDoc* document) {
    assert(document != nullptr);
    return &document->symbols;
}

/**
 * return a read-only handle to the document's semantic token store.
 */
[[nodiscard]] const LspSemanticTokens* lsp_doc_sem_tokens(const LspDoc* document) {
    assert(document != nullptr);
    return &document->sem_tokens;
}

/**
 * compute the next document lifecycle state from LSP_DOC_NONE.
 */
static ExecStatus doc_from_none(LspDocEvent event, LspDocState* out_next) {
    switch (event) {
    case LSP_DOC_EVT_ATTACH:
        *out_next = LSP_DOC_PENDING;
        return STATUS_OK;
    case LSP_DOC_EVT_RESET:
        *out_next = LSP_DOC_NONE;
        return STATUS_OK;
    case LSP_DOC_EVT_OPENED:
    case LSP_DOC_EVT_DETACH:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * compute the next document lifecycle state from LSP_DOC_PENDING.
 */
static ExecStatus doc_from_pending(LspDocEvent event, LspDocState* out_next) {
    switch (event) {
    case LSP_DOC_EVT_OPENED:
        *out_next = LSP_DOC_OPEN;
        return STATUS_OK;
    case LSP_DOC_EVT_DETACH:
    case LSP_DOC_EVT_RESET:
        *out_next = LSP_DOC_NONE;
        return STATUS_OK;
    case LSP_DOC_EVT_ATTACH:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * compute the next document lifecycle state from LSP_DOC_OPEN.
 */
static ExecStatus doc_from_open(LspDocEvent event, LspDocState* out_next) {
    switch (event) {
    case LSP_DOC_EVT_DETACH:
    case LSP_DOC_EVT_RESET:
        *out_next = LSP_DOC_NONE;
        return STATUS_OK;
    case LSP_DOC_EVT_ATTACH:
    case LSP_DOC_EVT_OPENED:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * advance a document lifecycle state, returning STATUS_ERR_CONFLICT without mutation on invalid
 * events.
 */
[[nodiscard]] ExecStatus lsp_doc_transition(LspDocState* state, LspDocEvent event) {
    if (state == nullptr) {
        return STATUS_ERR_INVALID;
    }
    LspDocState next = *state;
    ExecStatus status = STATUS_ERR_CONFLICT;
    switch (*state) {
    case LSP_DOC_NONE:
        status = doc_from_none(event, &next);
        break;
    case LSP_DOC_PENDING:
        status = doc_from_pending(event, &next);
        break;
    case LSP_DOC_OPEN:
        status = doc_from_open(event, &next);
        break;
    }
    if (status == STATUS_OK) {
        *state = next;
    }
    return status;
}

/**
 * compute the next server lifecycle state from LSP_SRV_FREE.
 */
static ExecStatus server_from_free(LspServerEvent event, LspServerState* out_next) {
    switch (event) {
    case LSP_SRV_EVT_START:
        *out_next = LSP_SRV_STARTING;
        return STATUS_OK;
    case LSP_SRV_EVT_RESET:
        *out_next = LSP_SRV_FREE;
        return STATUS_OK;
    case LSP_SRV_EVT_READY:
    case LSP_SRV_EVT_STOP:
    case LSP_SRV_EVT_EXITED:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * compute the next server lifecycle state from LSP_SRV_STARTING.
 */
static ExecStatus server_from_starting(LspServerEvent event, LspServerState* out_next) {
    switch (event) {
    case LSP_SRV_EVT_READY:
        *out_next = LSP_SRV_RUNNING;
        return STATUS_OK;
    case LSP_SRV_EVT_STOP:
        *out_next = LSP_SRV_STOPPING;
        return STATUS_OK;
    case LSP_SRV_EVT_EXITED:
    case LSP_SRV_EVT_RESET:
        *out_next = LSP_SRV_FREE;
        return STATUS_OK;
    case LSP_SRV_EVT_START:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * compute the next server lifecycle state from LSP_SRV_RUNNING.
 */
static ExecStatus server_from_running(LspServerEvent event, LspServerState* out_next) {
    switch (event) {
    case LSP_SRV_EVT_STOP:
        *out_next = LSP_SRV_STOPPING;
        return STATUS_OK;
    case LSP_SRV_EVT_EXITED:
    case LSP_SRV_EVT_RESET:
        *out_next = LSP_SRV_FREE;
        return STATUS_OK;
    case LSP_SRV_EVT_START:
    case LSP_SRV_EVT_READY:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * compute the next server lifecycle state from LSP_SRV_STOPPING.
 */
static ExecStatus server_from_stopping(LspServerEvent event, LspServerState* out_next) {
    switch (event) {
    case LSP_SRV_EVT_EXITED:
    case LSP_SRV_EVT_RESET:
        *out_next = LSP_SRV_FREE;
        return STATUS_OK;
    case LSP_SRV_EVT_START:
    case LSP_SRV_EVT_READY:
    case LSP_SRV_EVT_STOP:
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_ERR_CONFLICT;
}

/**
 * advance a server lifecycle state, returning STATUS_ERR_CONFLICT without mutation on invalid
 * events.
 */
[[nodiscard]] ExecStatus lsp_server_transition(LspServerState* state, LspServerEvent event) {
    if (state == nullptr) {
        return STATUS_ERR_INVALID;
    }
    LspServerState next = *state;
    ExecStatus status = STATUS_ERR_CONFLICT;
    switch (*state) {
    case LSP_SRV_FREE:
        status = server_from_free(event, &next);
        break;
    case LSP_SRV_STARTING:
        status = server_from_starting(event, &next);
        break;
    case LSP_SRV_RUNNING:
        status = server_from_running(event, &next);
        break;
    case LSP_SRV_STOPPING:
        status = server_from_stopping(event, &next);
        break;
    }
    if (status == STATUS_OK) {
        *state = next;
    }
    return status;
}
