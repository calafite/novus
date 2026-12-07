#include "lsp/lsp.h"

#include "core/mem.h"
#include "lsp/diag.h"
#include "lsp/mirror.h"

#include <assert.h>
#include <stdint.h>

void lsp_doc_init(LspDoc* doc) {
    assert(doc != nullptr);
    *doc = (LspDoc){ 0 };
    lsp_mirror_init(&doc->mirror);
    lsp_diags_init(&doc->diags);
    lsp_hints_init(&doc->hints);
    lsp_symbols_init(&doc->symbols);
    lsp_sem_init(&doc->sem_tokens);
    heap_buf_init(&doc->uri);
}

void lsp_doc_destroy(LspDoc* doc) {
    assert(doc != nullptr);
    lsp_mirror_destroy(&doc->mirror);
    lsp_diags_destroy(&doc->diags);
    lsp_hints_destroy(&doc->hints);
    lsp_symbols_destroy(&doc->symbols);
    lsp_sem_destroy(&doc->sem_tokens);
    heap_buf_destroy(&doc->uri);
}
