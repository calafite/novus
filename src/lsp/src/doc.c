/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/lsp.h"

#include "core/mem.h"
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
    heap_buf_init(&document->uri);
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
    heap_buf_destroy(&document->uri);
}
