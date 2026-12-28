/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "lsp/lsp.h"

#include "core/byte_buffer.h"
#include "core/types.h"
#include "lsp/diag.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"

#include <assert.h>

/**
 * initialize all per-document LSP state containers to empty.
 */
void lsp_doc_init(LspDoc* document) {
    assert(document != nullptr);
    *document = (LspDoc){ 0 };
    lsp_mirror_init(&document->mirror);
    lsp_diags_init(&document->diags);
    lsp_hints_init(&document->hints);
    lsp_symbols_init(&document->symbols);
    lsp_sem_init(&document->sem_tokens);
    document->uri = nullptr;
}

/**
 * release all memory owned by a document's LSP state containers.
 */
void lsp_doc_destroy(LspDoc* document) {
    assert(document != nullptr);
    lsp_mirror_destroy(&document->mirror);
    lsp_diags_destroy(&document->diags);
    lsp_hints_destroy(&document->hints);
    lsp_symbols_destroy(&document->symbols);
    lsp_sem_destroy(&document->sem_tokens);
    byte_buffer_destroy(document->uri);
    document->uri = nullptr;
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
