/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-12
 */

#include "lsp/overlay.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

/* initializes empty hint, label, and tooltip storage for one document. */
void lsp_hints_init(LspHints* hints) {
    assert(hints != nullptr);
    *hints = (LspHints){ 0 };
    heap_buf_init(&hints->items);
    heap_buf_init(&hints->text);
    heap_buf_init(&hints->tooltips);
    heap_buf_init(&hints->tooltip_text);
    heap_buf_init(&hints->locations);
    heap_buf_init(&hints->location_uris);
    hints->stale = true;
}

/* releases all owned hint, label, and tooltip storage for one document. */
void lsp_hints_destroy(LspHints* hints) {
    assert(hints != nullptr);
    heap_buf_destroy(&hints->items);
    heap_buf_destroy(&hints->text);
    heap_buf_destroy(&hints->tooltips);
    heap_buf_destroy(&hints->tooltip_text);
    heap_buf_destroy(&hints->locations);
    heap_buf_destroy(&hints->location_uris);
}

/* clears the current response and invalidates its range and tooltip data. */
void lsp_hints_clear(LspHints* hints) {
    assert(hints != nullptr);
    hints->items.len = 0;
    hints->text.len = 0;
    hints->tooltips.len = 0;
    hints->tooltip_text.len = 0;
    hints->locations.len = 0;
    hints->location_uris.len = 0;
    hints->due_ns = 0;
    hints->have_range = false;
    hints->stale = true;
}

uint64_t lsp_hints_count(const LspHints* hints) {
    return hints->items.len / (uint64_t)sizeof(LspHint);
}

const LspHint* lsp_hints_items(const LspHints* hints) {
    return (const LspHint*)hints->items.data;
}

static LspHint* hints_mut(LspHints* hints) {
    return (LspHint*)hints->items.data;
}

/*
 * stores bounded label text with the ordinary virtual-text role.
 *
 * the text and metadata share the current response lifetime. allocation failures are returned
 * without hiding them from the response handler.
 */
[[nodiscard]] ExecStatus lsp_hints_push(LspHints* hints, uint64_t byte, ByteSlice text) {
    return lsp_hints_push_kind(hints, byte, text, LAYOUT_VIRT_STYLE_DEFAULT);
}

/*
 * stores bounded label text and its rendering role.
 *
 * text is truncated at a utf-8 boundary, and the item retains the caller-owned protocol role.
 * failure: returns an allocation status if either backing buffer cannot grow.
 */
[[nodiscard]] ExecStatus lsp_hints_push_kind(
    LspHints* hints,
    uint64_t byte,
    ByteSlice text,
    LayoutVirtualStyle style
) {
    assert(hints != nullptr);
    if (lsp_hints_count(hints) >= LSP_HINTS_MAX) {
        return STATUS_OK;
    }
    uint64_t take = min_u64(text.len, LSP_HINT_TEXT_MAX);
    while (take < text.len && take > 0 && (text.ptr[take] & 0xC0U) == 0x80U) {
        take -= 1U;
    }
    LspHint hint = {
        .byte = byte,
        .text_off = u32_from_u64(hints->text.len),
        .text_len = u32_from_u64(take),
        .style = style,
    };
    ExecStatus st = heap_buf_append(&hints->text, text.ptr, take);
    if (st == STATUS_OK) {
        st = heap_buf_append(&hints->items, &hint, sizeof(hint));
    }
    return st;
}

/*
 * copies one bounded tooltip for its exact source byte.
 *
 * the record and text buffers share the lifetime of the current hint response. oversized text is
 * truncated at a utf-8 boundary, and entries beyond either cap are omitted. failure: returns an
 * allocation status without publishing a partial record.
 */
[[nodiscard]] ExecStatus lsp_hint_tooltip_push(
    LspHints* hints,
    uint64_t byte,
    ByteSlice text,
    bool literal
) {
    assert(hints != nullptr);
    uint64_t count = hints->tooltips.len / (uint64_t)sizeof(LspHintTooltip);
    if (count >= LSP_HINT_TOOLTIPS_MAX || hints->tooltip_text.len >= LSP_HINT_TOOLTIP_BYTES_MAX) {
        return STATUS_OK;
    }
    uint64_t room = LSP_HINT_TOOLTIP_BYTES_MAX - hints->tooltip_text.len;
    uint64_t take = min_u64(text.len, LSP_HINT_TOOLTIP_TEXT_MAX);
    take = min_u64(take, room);
    while (take < text.len && take > 0 && (text.ptr[take] & 0xC0U) == 0x80U) {
        take -= 1U;
    }
    if (take == 0) {
        return STATUS_OK;
    }
    LspHintTooltip item = {
        .byte = byte,
        .text_off = u32_from_u64(hints->tooltip_text.len),
        .text_len = u32_from_u64(take),
        .literal = literal,
    };
    ExecStatus st = heap_buf_append(&hints->tooltip_text, text.ptr, take);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(&hints->tooltips, &item, sizeof(item));
    if (st != STATUS_OK) {
        hints->tooltip_text.len = item.text_off;
    }
    return st;
}

/*
 * returns the last tooltip at one exact source byte.
 *
 * scanning response order makes duplicate-anchor handling deterministic, with the final record
 * taking precedence. an empty result means no displayable tooltip was stored.
 */
ByteSlice lsp_hint_tooltip_at(const LspHints* hints, uint64_t byte, bool* literal) {
    assert(hints != nullptr);
    assert(literal != nullptr);
    const LspHintTooltip* items = (const LspHintTooltip*)hints->tooltips.data;
    uint64_t count = hints->tooltips.len / (uint64_t)sizeof(LspHintTooltip);
    const LspHintTooltip* found = nullptr;
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].byte == byte) {
            found = &items[i];
        }
    }
    if (found == nullptr) {
        return slice_empty();
    }
    *literal = found->literal;
    return slice_from_parts(hints->tooltip_text.data + found->text_off, found->text_len);
}

/*
 * stores one bounded location from a label part.
 *
 * locations and their uri bytes share the current hint response lifetime. entries beyond the
 * tooltip record and byte caps are omitted. failure returns an allocation status without
 * publishing a partial record.
 */
[[nodiscard]] ExecStatus lsp_hint_location_push(
    LspHints* hints,
    uint64_t byte,
    ByteSlice uri,
    uint32_t line,
    uint32_t character
) {
    assert(hints != nullptr);
    uint64_t count = hints->locations.len / (uint64_t)sizeof(LspHintLocation);
    if (count >= LSP_HINT_TOOLTIPS_MAX || uri.len == 0 || uri.len > LSP_HINT_TOOLTIP_TEXT_MAX
        || hints->location_uris.len > LSP_HINT_TOOLTIP_BYTES_MAX - uri.len) {
        return STATUS_OK;
    }
    LspHintLocation item = {
        .byte = byte,
        .uri_off = u32_from_u64(hints->location_uris.len),
        .uri_len = u32_from_u64(uri.len),
        .line = line,
        .character = character,
    };
    ExecStatus st = heap_buf_append(&hints->location_uris, uri.ptr, uri.len);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(&hints->locations, &item, sizeof(item));
    if (st != STATUS_OK) {
        hints->location_uris.len = item.uri_off;
    }
    return st;
}

/* counts locations belonging to one exact source byte. */
uint64_t lsp_hint_location_count_at(const LspHints* hints, uint64_t byte) {
    assert(hints != nullptr);
    const LspHintLocation* items = (const LspHintLocation*)hints->locations.data;
    uint64_t count = hints->locations.len / (uint64_t)sizeof(LspHintLocation);
    uint64_t found = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        found += items[i].byte == byte ? 1U : 0U;
    }
    return found;
}

/* returns one location at an exact anchor in original label-part order. */
bool lsp_hint_location_at(
    const LspHints* hints,
    uint64_t byte,
    uint64_t index,
    ByteSlice* uri,
    uint32_t* line,
    uint32_t* character
) {
    assert(hints != nullptr);
    assert(uri != nullptr);
    assert(line != nullptr);
    assert(character != nullptr);
    const LspHintLocation* items = (const LspHintLocation*)hints->locations.data;
    uint64_t count = hints->locations.len / (uint64_t)sizeof(LspHintLocation);
    uint64_t found = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].byte != byte) {
            continue;
        }
        if (found == index) {
            *uri = slice_from_parts(hints->location_uris.data + items[i].uri_off, items[i].uri_len);
            *line = items[i].line;
            *character = items[i].character;
            return true;
        }
        found += 1U;
    }
    return false;
}

void lsp_hints_finish(LspHints* hints, uint64_t* epoch_counter) {
    LspHint* items = hints_mut(hints);
    uint64_t count = lsp_hints_count(hints);
    for (uint64_t i = 1; i < count; i += 1U) {
        LspHint cur = items[i];
        uint64_t j = i;
        while (j > 0 && items[j - 1U].byte > cur.byte) {
            items[j] = items[j - 1U];
            j -= 1U;
        }
        items[j] = cur;
    }
    *epoch_counter += 1U;
    hints->epoch = *epoch_counter;
}

static void hints_changed(LspHints* hints, uint64_t* epoch_counter) {
    *epoch_counter += 1U;
    hints->epoch = *epoch_counter;
    hints->stale = true;
    hints->due_ns = 0;
}

void lsp_hints_map(LspHints* hints, const ChangeSet* changes, uint64_t* epoch_counter) {
    assert(hints != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    LspHint* items = hints_mut(hints);
    uint64_t count = lsp_hints_count(hints);
    for (uint64_t i = 0; i < count; i += 1U) {
        items[i].byte = change_map_pos(changes, items[i].byte, ASSOC_AFTER);
    }
    hints_changed(hints, epoch_counter);
    hints->tooltips.len = 0;
    hints->tooltip_text.len = 0;
    hints->locations.len = 0;
    hints->location_uris.len = 0;
}

void lsp_hints_map_steps(
    LspHints* hints,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count,
    uint64_t* epoch_counter
) {
    assert(hints != nullptr);
    if (count == 0) {
        return;
    }
    LspHint* items = hints_mut(hints);
    uint64_t total = lsp_hints_count(hints);
    for (uint64_t i = 0; i < total; i += 1U) {
        items[i].byte = undo_steps_map_pos(undo, steps, count, items[i].byte, ASSOC_AFTER);
    }
    hints_changed(hints, epoch_counter);
    hints->tooltips.len = 0;
    hints->tooltip_text.len = 0;
    hints->locations.len = 0;
    hints->location_uris.len = 0;
}

void lsp_symbols_init(LspSymbols* symbols) {
    assert(symbols != nullptr);
    *symbols = (LspSymbols){ 0 };
    heap_buf_init(&symbols->items);
    heap_buf_init(&symbols->names);
    symbols->stale = true;
}

void lsp_symbols_destroy(LspSymbols* symbols) {
    assert(symbols != nullptr);
    heap_buf_destroy(&symbols->items);
    heap_buf_destroy(&symbols->names);
}

void lsp_symbols_clear(LspSymbols* symbols) {
    assert(symbols != nullptr);
    symbols->items.len = 0;
    symbols->names.len = 0;
    symbols->due_ns = 0;
    symbols->stale = true;
}

uint64_t lsp_symbols_count(const LspSymbols* symbols) {
    return symbols->items.len / (uint64_t)sizeof(LspSymbol);
}

[[nodiscard]] ExecStatus lsp_symbols_push(
    LspSymbols* symbols,
    uint64_t start,
    uint64_t end,
    uint32_t depth,
    ByteSlice name
) {
    assert(symbols != nullptr);
    if (lsp_symbols_count(symbols) >= LSP_SYMBOLS_MAX) {
        return STATUS_OK;
    }
    uint64_t take = min_u64(name.len, LSP_SYMBOL_NAME_MAX);
    while (take < name.len && take > 0 && (name.ptr[take] & 0xC0U) == 0x80U) {
        take -= 1U;
    }
    LspSymbol sym = {
        .start = start,
        .end = end,
        .name_off = u32_from_u64(symbols->names.len),
        .name_len = u32_from_u64(take),
        .depth = depth,
    };
    ExecStatus st = heap_buf_append(&symbols->names, name.ptr, take);
    if (st == STATUS_OK) {
        st = heap_buf_append(&symbols->items, &sym, sizeof(sym));
    }
    return st;
}

static LspSymbol* symbols_mut(LspSymbols* symbols) {
    return (LspSymbol*)symbols->items.data;
}

void lsp_symbols_map(LspSymbols* symbols, const ChangeSet* changes) {
    assert(symbols != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    LspSymbol* items = symbols_mut(symbols);
    uint64_t count = lsp_symbols_count(symbols);
    for (uint64_t i = 0; i < count; i += 1U) {
        items[i].start = change_map_pos(changes, items[i].start, ASSOC_AFTER);
        items[i].end = max_u64(items[i].start, change_map_pos(changes, items[i].end, ASSOC_BEFORE));
    }
    symbols->stale = true;
    symbols->due_ns = 0;
}

void lsp_symbols_map_steps(
    LspSymbols* symbols,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
) {
    assert(symbols != nullptr);
    if (count == 0) {
        return;
    }
    LspSymbol* items = symbols_mut(symbols);
    uint64_t total = lsp_symbols_count(symbols);
    for (uint64_t i = 0; i < total; i += 1U) {
        items[i].start = undo_steps_map_pos(undo, steps, count, items[i].start, ASSOC_AFTER);
        items[i].end = max_u64(
            items[i].start, undo_steps_map_pos(undo, steps, count, items[i].end, ASSOC_BEFORE)
        );
    }
    symbols->stale = true;
    symbols->due_ns = 0;
}

ByteSlice lsp_symbol_at(const LspSymbols* symbols, uint64_t pos) {
    const LspSymbol* items = (const LspSymbol*)symbols->items.data;
    uint64_t count = lsp_symbols_count(symbols);
    const LspSymbol* best = nullptr;
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].start <= pos && pos < items[i].end
            && (best == nullptr || items[i].depth >= best->depth)) {
            best = &items[i];
        }
    }
    if (best == nullptr) {
        return slice_empty();
    }
    return slice_from_parts(symbols->names.data + best->name_off, best->name_len);
}

static bool symbol_outer(const LspSymbol* a, const LspSymbol* b) {
    return (a->end - a->start) > (b->end - b->start);
}

uint32_t lsp_symbol_chain(
    const LspSymbols* symbols,
    uint64_t pos,
    ByteSlice out_names[static LSP_SYMBOL_CHAIN_MAX]
) {
    assert(symbols != nullptr);
    const LspSymbol* items = (const LspSymbol*)symbols->items.data;
    uint64_t count = lsp_symbols_count(symbols);
    const LspSymbol* chain[LSP_SYMBOL_CHAIN_MAX];
    uint32_t n = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        const LspSymbol* sym = &items[i];
        if (sym->start > pos || pos >= sym->end) {
            continue;
        }
        uint32_t at = n;
        while (at > 0 && symbol_outer(sym, chain[at - 1U])) {
            at -= 1U;
        }
        if (n == LSP_SYMBOL_CHAIN_MAX) {
            if (at == 0) {
                continue;
            }
            for (uint32_t k = 1; k < at; k += 1U) {
                chain[k - 1U] = chain[k];
            }
            at -= 1U;
            chain[at] = sym;
            continue;
        }
        for (uint32_t k = n; k > at; k -= 1U) {
            chain[k] = chain[k - 1U];
        }
        chain[at] = sym;
        n += 1U;
    }
    for (uint32_t k = 0; k < n; k += 1U) {
        out_names[k] =
            slice_from_parts(symbols->names.data + chain[k]->name_off, chain[k]->name_len);
    }
    return n;
}

void lsp_sem_init(LspSemanticTokens* sem) {
    assert(sem != nullptr);
    *sem = (LspSemanticTokens){ 0 };
    heap_buf_init(&sem->spans);
    sem->stale = true;
}

void lsp_sem_destroy(LspSemanticTokens* sem) {
    assert(sem != nullptr);
    heap_buf_destroy(&sem->spans);
}

void lsp_sem_clear(LspSemanticTokens* sem) {
    assert(sem != nullptr);
    sem->spans.len = 0;
    sem->due_ns = 0;
    sem->stale = true;
}

uint64_t lsp_sem_count(const LspSemanticTokens* sem) {
    return sem->spans.len / (uint64_t)sizeof(SyntaxSpan);
}

const SyntaxSpan* lsp_sem_items(const LspSemanticTokens* sem) {
    return (const SyntaxSpan*)sem->spans.data;
}

[[nodiscard]] ExecStatus lsp_sem_push(
    LspSemanticTokens* sem,
    uint64_t start,
    uint64_t end,
    TokenKind kind
) {
    assert(sem != nullptr);
    if (start >= end) {
        return STATUS_OK;
    }
    uint64_t count = lsp_sem_count(sem);
    if (count > 0) {
        SyntaxSpan* prev = &((SyntaxSpan*)sem->spans.data)[count - 1U];
        if (start < prev->end) {
            return STATUS_OK;
        }
        if (start == prev->end && prev->kind == kind) {
            prev->end = end;
            return STATUS_OK;
        }
    }
    if (count >= LSP_SEM_TOKENS_MAX) {
        return STATUS_OK;
    }
    SyntaxSpan span = {
        .start = start,
        .end = end,
        .kind = kind,
    };
    return heap_buf_append(&sem->spans, &span, sizeof(span));
}

void lsp_sem_map(LspSemanticTokens* sem, const ChangeSet* changes) {
    assert(sem != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    SyntaxSpan* items = (SyntaxSpan*)sem->spans.data;
    uint64_t count = lsp_sem_count(sem);
    uint64_t out = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        uint64_t start = change_map_pos(changes, items[i].start, ASSOC_AFTER);
        uint64_t end = change_map_pos(changes, items[i].end, ASSOC_BEFORE);
        if (start < end) {
            items[out] = (SyntaxSpan){
                .start = start,
                .end = end,
                .kind = items[i].kind,
            };
            out += 1U;
        }
    }
    sem->spans.len = out * (uint64_t)sizeof(SyntaxSpan);
    sem->stale = true;
    sem->due_ns = 0;
}

void lsp_sem_map_steps(
    LspSemanticTokens* sem,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
) {
    assert(sem != nullptr);
    if (count == 0) {
        return;
    }
    SyntaxSpan* items = (SyntaxSpan*)sem->spans.data;
    uint64_t total = lsp_sem_count(sem);
    uint64_t out = 0;
    for (uint64_t i = 0; i < total; i += 1U) {
        uint64_t start = undo_steps_map_pos(undo, steps, count, items[i].start, ASSOC_AFTER);
        uint64_t end = undo_steps_map_pos(undo, steps, count, items[i].end, ASSOC_BEFORE);
        if (start < end) {
            items[out] = (SyntaxSpan){
                .start = start,
                .end = end,
                .kind = items[i].kind,
            };
            out += 1U;
        }
    }
    sem->spans.len = out * (uint64_t)sizeof(SyntaxSpan);
    sem->stale = true;
    sem->due_ns = 0;
}
