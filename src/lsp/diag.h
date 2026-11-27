#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t LSP_DIAGS_MAX = 10000;
constexpr uint32_t LSP_DIAG_MESSAGE_MAX = 1024;

typedef enum : uint8_t {
    LSP_SEV_ERROR = 1,
    LSP_SEV_WARNING = 2,
    LSP_SEV_INFO = 3,
    LSP_SEV_HINT = 4,
} LspSeverity;

constexpr uint32_t LSP_SEV_COUNT = 5;

typedef struct {
    uint64_t start;
    uint64_t end;
    uint32_t msg_off;
    uint32_t msg_len;
    LspSeverity severity;
} LspDiag;

/*
 * The diagnostics of one document, sorted by start. Offsets are bytes of the buffer, kept
 * current by mapping them through every change until the server publishes a replacement.
 * counts is indexed by severity. A zero-width diagnostic covers the byte at its start.
 */
typedef struct {
    HeapBuf items;
    HeapBuf msgs;
    uint32_t counts[LSP_SEV_COUNT];
} LspDiagSet;

void lsp_diags_init(LspDiagSet* set);
void lsp_diags_destroy(LspDiagSet* set);
void lsp_diags_clear(LspDiagSet* set);

/* Entries past LSP_DIAGS_MAX are dropped, long messages truncated. Call finish afterwards. */
[[nodiscard]] ExecStatus lsp_diags_push(
    LspDiagSet* set,
    uint64_t start,
    uint64_t end,
    LspSeverity severity,
    ByteSlice message
);
[[nodiscard]] ExecStatus lsp_diags_finish(LspDiagSet* set);

uint64_t lsp_diags_count(const LspDiagSet* set);
const LspDiag* lsp_diags_items(const LspDiagSet* set);
ByteSlice lsp_diag_message(const LspDiagSet* set, const LspDiag* diag);
uint64_t lsp_diag_cover_end(const LspDiag* diag);

/* A diagnostic whose range was deleted entirely is dropped. */
void lsp_diags_map(LspDiagSet* set, const ChangeSet* changes);
void lsp_diags_map_steps(
    LspDiagSet* set,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
);

/* Index of the most severe diagnostic covering pos, or UINT64_MAX. */
uint64_t lsp_diags_at(const LspDiagSet* set, uint64_t pos);

/* The first diagnostic starting after pos (or before it), wrapping; UINT64_MAX when empty. */
uint64_t lsp_diags_neighbor(const LspDiagSet* set, uint64_t pos, bool forward);

ByteSlice lsp_severity_name(LspSeverity severity);
