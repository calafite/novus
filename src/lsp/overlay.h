/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-12
 */

#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/syntax.h"
#include "term/layout.h"

#include <stdint.h>

constexpr uint32_t LSP_HINTS_MAX = 2000;
constexpr uint32_t LSP_HINT_TEXT_MAX = 96;
constexpr uint32_t LSP_HINT_TOOLTIPS_MAX = 256;
constexpr uint32_t LSP_HINT_TOOLTIP_TEXT_MAX = 16384;
constexpr uint32_t LSP_HINT_TOOLTIP_BYTES_MAX = 65536;
constexpr uint32_t LSP_SYMBOLS_MAX = 4000;
constexpr uint32_t LSP_SYMBOL_NAME_MAX = 64;
constexpr uint32_t LSP_SEM_TOKENS_MAX = 32768;

/* a hint shown before the buffer byte it names; text_off is an offset into lsp hints text. */
typedef LayoutVirtual LspHint;

typedef struct {
    uint64_t byte;
    uint32_t text_off;
    uint32_t text_len;
    bool literal;
} LspHintTooltip;

typedef struct {
    uint64_t byte;
    uint32_t uri_off;
    uint32_t uri_len;
    uint32_t line;
    uint32_t character;
} LspHintLocation;

/*
 * the inlay hints a server answered for the lines lo_line to hi_line, sorted by byte and kept
 * current through every change until a newer answer replaces them. stale says the text changed
 * or the view moved since, so the next tick asks again once due_ns has passed (0 = not armed).
 * epoch identifies the set for the layout's caches and changes whenever the set does.
 */
typedef struct {
    HeapBuf items;
    HeapBuf text;
    HeapBuf tooltips;
    HeapBuf tooltip_text;
    HeapBuf locations;
    HeapBuf location_uris;
    uint64_t epoch;
    uint64_t due_ns;
    uint32_t lo_line;
    uint32_t hi_line;
    bool have_range;
    bool stale;
} LspHints;

void lsp_hints_init(LspHints* hints);
void lsp_hints_destroy(LspHints* hints);
void lsp_hints_clear(LspHints* hints);
uint64_t lsp_hints_count(const LspHints* hints);
const LspHint* lsp_hints_items(const LspHints* hints);

/* entries past lsp hints max are dropped, long text truncated at a byte boundary. */
[[nodiscard]] ExecStatus lsp_hints_push(LspHints* hints, uint64_t byte, ByteSlice text);

/* stores bounded label text with a layout role, preserving default style on unknown kinds. */
[[nodiscard]] ExecStatus lsp_hints_push_kind(
    LspHints* hints,
    uint64_t byte,
    ByteSlice text,
    LayoutVirtualStyle style
);

/* copies bounded tooltip text for an anchor; duplicates keep response order and the last wins. */
[[nodiscard]] ExecStatus lsp_hint_tooltip_push(
    LspHints* hints,
    uint64_t byte,
    ByteSlice text,
    bool literal
);

/* returns the last tooltip at an exact byte anchor, or an empty slice when none exists. */
ByteSlice lsp_hint_tooltip_at(const LspHints* hints, uint64_t byte, bool* literal);

/* stores bounded file-uri location metadata in label-part display order. */
[[nodiscard]] ExecStatus lsp_hint_location_push(
    LspHints* hints,
    uint64_t byte,
    ByteSlice uri,
    uint32_t line,
    uint32_t character
);
/* counts the locations at an exact anchor, returning zero when none are stored. */
uint64_t lsp_hint_location_count_at(const LspHints* hints, uint64_t byte);
/* returns the indexed location in display order, or false when the index is out of range. */
bool lsp_hint_location_at(
    const LspHints* hints,
    uint64_t byte,
    uint64_t index,
    ByteSlice* uri,
    uint32_t* line,
    uint32_t* character
);

/* sorts by byte (stable) and takes a fresh epoch. */
void lsp_hints_finish(LspHints* hints, uint64_t* epoch_counter);

void lsp_hints_map(LspHints* hints, const ChangeSet* changes, uint64_t* epoch_counter);
void lsp_hints_map_steps(
    LspHints* hints,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count,
    uint64_t* epoch_counter
);

/* one entry of a document's symbol outline; ranges are buffer bytes. */
typedef struct {
    uint64_t start;
    uint64_t end;
    uint32_t name_off;
    uint32_t name_len;
    uint32_t depth;
} LspSymbol;

/* the outline of a document in source order, parents before their children. */
typedef struct {
    HeapBuf items;
    HeapBuf names;
    uint64_t due_ns;
    bool stale;
} LspSymbols;

void lsp_symbols_init(LspSymbols* symbols);
void lsp_symbols_destroy(LspSymbols* symbols);
void lsp_symbols_clear(LspSymbols* symbols);
uint64_t lsp_symbols_count(const LspSymbols* symbols);

[[nodiscard]] ExecStatus lsp_symbols_push(
    LspSymbols* symbols,
    uint64_t start,
    uint64_t end,
    uint32_t depth,
    ByteSlice name
);
void lsp_symbols_map(LspSymbols* symbols, const ChangeSet* changes);
void lsp_symbols_map_steps(
    LspSymbols* symbols,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
);

/* the name of the deepest symbol whose range holds pos; empty when none does. */
ByteSlice lsp_symbol_at(const LspSymbols* symbols, uint64_t pos);

constexpr uint32_t LSP_SYMBOL_CHAIN_MAX = 16;

/*
 * the symbols whose range holds pos, outermost first, at most LSP_SYMBOL_CHAIN_MAX (the
 * innermost ones when there are more). nesting comes from range containment, not from depth, so
 * a flat SymbolInformation list gives the same chain as a hierarchical DocumentSymbol tree:
 * ranges are ordered by size, larger first, and equal ranges keep source order. returns the count
 * written to out_names.
 */
uint32_t lsp_symbol_chain(
    const LspSymbols* symbols,
    uint64_t pos,
    ByteSlice out_names[static LSP_SYMBOL_CHAIN_MAX]
);

typedef struct {
    HeapBuf spans;
    uint64_t due_ns;
    bool stale;
} LspSemanticTokens;

void lsp_sem_init(LspSemanticTokens* sem);
void lsp_sem_destroy(LspSemanticTokens* sem);
void lsp_sem_clear(LspSemanticTokens* sem);
uint64_t lsp_sem_count(const LspSemanticTokens* sem);
const SyntaxSpan* lsp_sem_items(const LspSemanticTokens* sem);

[[nodiscard]] ExecStatus lsp_sem_push(
    LspSemanticTokens* sem,
    uint64_t start,
    uint64_t end,
    TokenKind kind
);
void lsp_sem_map(LspSemanticTokens* sem, const ChangeSet* changes);
void lsp_sem_map_steps(
    LspSemanticTokens* sem,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
);
