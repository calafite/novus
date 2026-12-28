/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/layout.h"

constexpr u32 LSP_HINTS_MAX = 2000;
constexpr u32 LSP_HINT_TEXT_MAX = 96;
constexpr u32 LSP_HINT_TOOLTIPS_MAX = 256;
constexpr u32 LSP_HINT_TOOLTIP_TEXT_MAX = 16384;
constexpr u32 LSP_HINT_TOOLTIP_BYTES_MAX = 65536;
constexpr u32 LSP_SYMBOLS_MAX = 4000;
constexpr u32 LSP_SYMBOL_NAME_MAX = 64;
constexpr u32 LSP_SEM_TOKENS_MAX = 32768;

typedef LayoutVirtual LspHint;

typedef struct {
    ByteSlice uri;
    u32 line;
    u32 character;
} LspHintLoc;

typedef struct LspHints LspHints;

/**
 * allocate an opaque empty inlay hint store backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_hints_create(Allocator allocator, LspHints** out_hints);

/**
 * release all heap storage owned by hints and free hints itself; ignores null.
 */
void lsp_hints_destroy(LspHints* hints);

/**
 * return a read-only pointer to the packed hint label text bytes.
 */
[[nodiscard]] const u8* lsp_hints_text(const LspHints* hints);

/**
 * return the monotonic layout epoch associated with hints.
 */
[[nodiscard]] u64 lsp_hints_epoch(const LspHints* hints);

/**
 * clear all stored hints, tooltips, and locations and mark the set stale.
 */
void lsp_hints_clear(LspHints* hints);

/**
 * return the number of stored inlay hints.
 */
u64 lsp_hints_count(const LspHints* hints);

/**
 * return a read-only pointer to the stored inlay hints.
 */
const LspHint* lsp_hints_items(const LspHints* hints);

/**
 * store bounded label text with the default virtual-text role.
 */
[[nodiscard]] ExecStatus lsp_hints_push(LspHints* hints, u64 byte, ByteSlice text);

/**
 * store bounded label text with an explicit virtual-text rendering style.
 */
[[nodiscard]] ExecStatus lsp_hints_push_kind(
    LspHints* hints,
    u64 byte,
    ByteSlice text,
    LayoutVirtualStyle style
);

/**
 * copy bounded tooltip text for an anchor; duplicates keep response order and the last wins.
 */
[[nodiscard]] ExecStatus lsp_hint_tooltip_push(
    LspHints* hints,
    u64 byte,
    ByteSlice text,
    bool literal
);

/**
 * return the last tooltip at an exact byte anchor, or an empty slice when none exists.
 */
ByteSlice lsp_hint_tooltip_at(const LspHints* hints, u64 byte, bool* literal);

/**
 * store bounded file-URI location metadata in label-part display order.
 */
[[nodiscard]] ExecStatus lsp_hint_location_push(
    LspHints* hints,
    u64 byte,
    ByteSlice uri,
    u32 line,
    u32 character
);

/**
 * count the locations attached to an exact byte anchor.
 */
u64 lsp_hint_locations(const LspHints* hints, u64 byte);

/**
 * retrieve the indexed location at an exact anchor in display order.
 */
bool lsp_hint_location_at(const LspHints* hints, u64 byte, u64 index, LspHintLoc* out);

/**
 * stably sort stored hints by byte offset and assign a fresh epoch.
 */
void lsp_hints_finish(LspHints* hints, u64* epoch_counter);

/**
 * map stored hint anchors through changes and drop invalidated tooltips and locations.
 */
void lsp_hints_map(LspHints* hints, const ChangeSet* changes, u64* epoch_counter);

/**
 * map stored hint anchors through undo steps and drop invalidated tooltips and locations.
 */
void lsp_hints_map_steps(
    LspHints* hints,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count,
    u64* epoch_counter
);

typedef struct {
    u64 start;
    u64 end;
    u32 name_off;
    u32 name_len;
    u32 depth;
} LspSymbol;

typedef struct LspSymbols LspSymbols;

/**
 * allocate an opaque empty symbol outline store backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_symbols_create(Allocator allocator, LspSymbols** out_symbols);

/**
 * release all heap storage owned by symbols and free symbols itself; ignores null.
 */
void lsp_symbols_destroy(LspSymbols* symbols);

/**
 * clear all stored symbols and mark the outline stale.
 */
void lsp_symbols_clear(LspSymbols* symbols);

/**
 * return the number of stored symbols.
 */
u64 lsp_symbols_count(const LspSymbols* symbols);

/**
 * append one bounded symbol entry in source order.
 */
[[nodiscard]] ExecStatus lsp_symbols_push(
    LspSymbols* symbols,
    u64 start,
    u64 end,
    u32 depth,
    ByteSlice name
);

/**
 * map all symbol byte ranges through changes.
 */
void lsp_symbols_map(LspSymbols* symbols, const ChangeSet* changes);

/**
 * map all symbol byte ranges through undo steps.
 */
void lsp_symbols_map_steps(
    LspSymbols* symbols,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count
);

/**
 * return the name of the deepest symbol containing offset, or empty when none matches.
 */
ByteSlice lsp_symbol_at(const LspSymbols* symbols, u64 offset);

constexpr u32 LSP_SYMBOL_CHAIN_MAX = 16;

/**
 * collect up to LSP_SYMBOL_CHAIN_MAX symbols containing offset, ordered outermost first.
 */
u32 lsp_symbol_chain(
    const LspSymbols* symbols,
    u64 offset,
    ByteSlice out_names[static LSP_SYMBOL_CHAIN_MAX]
);

typedef struct LspSemanticTokens LspSemanticTokens;

/**
 * allocate an opaque empty semantic token store backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_sem_create(Allocator allocator, LspSemanticTokens** out_semantic);

/**
 * release all heap storage owned by semantic and free semantic itself; ignores null.
 */
void lsp_sem_destroy(LspSemanticTokens* semantic);

/**
 * return true when the stored semantic tokens are marked stale and awaiting refresh.
 */
[[nodiscard]] bool lsp_sem_is_stale(const LspSemanticTokens* semantic);

/**
 * clear all stored semantic token spans and mark them stale.
 */
void lsp_sem_clear(LspSemanticTokens* semantic);

/**
 * return the number of stored semantic token spans.
 */
u64 lsp_sem_count(const LspSemanticTokens* semantic);

/**
 * return a read-only pointer to the stored semantic token spans.
 */
const SyntaxSpan* lsp_sem_items(const LspSemanticTokens* semantic);

/**
 * append one semantic token span, merging adjacent spans of the same kind.
 */
[[nodiscard]] ExecStatus lsp_sem_push(
    LspSemanticTokens* semantic,
    u64 start,
    u64 end,
    TokenKind kind
);

/**
 * map semantic token spans through changes and drop collapsed spans.
 */
void lsp_sem_map(LspSemanticTokens* semantic, const ChangeSet* changes);

/**
 * map semantic token spans through undo steps and drop collapsed spans.
 */
void lsp_sem_map_steps(
    LspSemanticTokens* semantic,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count
);
