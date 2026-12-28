/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 LSP_DIAGS_MAX = 10000;
constexpr u32 LSP_DIAG_MESSAGE_MAX = 1024;

typedef enum : u8 {
    LSP_SEV_ERROR = 1,
    LSP_SEV_WARNING = 2,
    LSP_SEV_INFO = 3,
    LSP_SEV_HINT = 4,
} LspSeverity;

constexpr u32 LSP_SEV_COUNT = 5;

typedef struct {
    u64 start;
    u64 end;
    u32 msg_off;
    u32 msg_len;
    LspSeverity severity;
} LspDiag;

typedef struct LspDiagSet LspDiagSet;

/**
 * allocate an opaque empty diagnostic set backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_diags_create(Allocator allocator, LspDiagSet** out_set);

/**
 * release all memory owned by set and free set itself; ignores null.
 */
void lsp_diags_destroy(LspDiagSet* set);

/**
 * return the number of stored diagnostics with severity.
 */
[[nodiscard]] u32 lsp_diags_severity_count(const LspDiagSet* set, LspSeverity severity);

/**
 * clear all stored diagnostics and reset severity counts to zero.
 */
void lsp_diags_clear(LspDiagSet* set);

/**
 * append one diagnostic; entries past LSP_DIAGS_MAX are dropped and long messages truncated.
 *
 * call lsp_diags_finish after pushing a batch to restore start-offset ordering.
 */
[[nodiscard]] ExecStatus lsp_diags_push(
    LspDiagSet* set,
    u64 start,
    u64 end,
    LspSeverity severity,
    ByteSlice message
);

/**
 * stably sort all pushed diagnostics by starting byte offset.
 */
[[nodiscard]] ExecStatus lsp_diags_finish(LspDiagSet* set);

/**
 * return the number of stored diagnostics.
 */
u64 lsp_diags_count(const LspDiagSet* set);

/**
 * return a read-only view of the stored diagnostic entries.
 */
const LspDiag* lsp_diags_items(const LspDiagSet* set);

/**
 * return the message slice belonging to one diagnostic in set.
 */
ByteSlice lsp_diag_message(const LspDiagSet* set, const LspDiag* diag);

/**
 * return the exclusive covering end offset; zero-width diagnostics cover one byte.
 */
u64 lsp_diag_cover_end(const LspDiag* diag);

/**
 * map all diagnostics through a change set, dropping ranges deleted entirely.
 */
void lsp_diags_map(LspDiagSet* set, const ChangeSet* changes);

/**
 * map all diagnostics through a sequence of undo or redo steps.
 */
void lsp_diags_map_steps(LspDiagSet* set, const UndoTree* undo, const UndoStep* steps, u64 count);

/**
 * return the index of the most severe diagnostic covering offset, or UINT64_MAX.
 */
u64 lsp_diags_at(const LspDiagSet* set, u64 offset);

/**
 * return the next or previous diagnostic index relative to offset with wraparound.
 */
u64 lsp_diags_neighbor(const LspDiagSet* set, u64 offset, bool forward);

/**
 * return the lowercase display name for a diagnostic severity.
 */
ByteSlice lsp_severity_name(LspSeverity severity);
