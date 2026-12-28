/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "lsp/diag.h"
#include "lsp/lsp.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"

/**
 * return a mutable pointer to a document's diagnostic set for whitebox test setup.
 */
[[nodiscard]] LspDiagSet* lsp_doc_diags_mut(LspDoc* document);

/**
 * return a mutable pointer to a document's inlay hint store for whitebox test setup.
 */
[[nodiscard]] LspHints* lsp_doc_hints_mut(LspDoc* document);

/**
 * return true when a semantic token request is currently inflight.
 */
[[nodiscard]] bool lsp_ui_sem_pending(const LspUi* ui);

/**
 * sort stored hints and stamp them with the next monotonic epoch from ui.
 */
void lsp_ui_stamp_hints(LspUi* ui, LspHints* hints);

/**
 * return true when hints are marked stale and awaiting refresh.
 */
[[nodiscard]] bool lsp_hints_is_stale(const LspHints* hints);

/**
 * override the stale flag on hints for whitebox test setup.
 */
void lsp_hints_set_stale(LspHints* hints, bool stale);

/**
 * return the last requested hint line range for whitebox test assertions.
 */
void lsp_hints_range(const LspHints* hints, u32* out_lo, u32* out_hi);

/**
 * return true when stored document symbols are marked stale.
 */
[[nodiscard]] bool lsp_symbols_is_stale(const LspSymbols* symbols);

/**
 * clear the bound server slot on document to simulate an unbound document in tests.
 */
void lsp_doc_clear_server(LspDoc* document);

/**
 * return the child process id of a non-free server slot, or -1 when unavailable.
 */
[[nodiscard]] i32 lsp_server_pid(const Lsp* lsp, u32 index);

/**
 * return a read-only view of the full mirrored document text for whitebox tests.
 */
[[nodiscard]] ByteSlice lsp_mirror_text(const LspMirror* mirror);
