/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#include "lsp/overlay.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/layout.h"

#include <assert.h>

/**
 * trim a candidate prefix length backward so it does not split a UTF-8 sequence.
 */
static u64 clamp_utf8(ByteSlice text, u64 take) {
    while (take < text.len && take > 0) {
        if ((text.ptr[take] & 0xC0U) != 0x80U) {
            break;
        }
        take -= 1U;
    }
    return take;
}

/**
 * initialize empty hint, label, tooltip, and location storage for one document.
 */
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

/**
 * release all owned hint, label, tooltip, and location storage for one document.
 */
void lsp_hints_destroy(LspHints* hints) {
    assert(hints != nullptr);
    heap_buf_destroy(&hints->items);
    heap_buf_destroy(&hints->text);
    heap_buf_destroy(&hints->tooltips);
    heap_buf_destroy(&hints->tooltip_text);
    heap_buf_destroy(&hints->locations);
    heap_buf_destroy(&hints->location_uris);
}

/**
 * clear the current hint response and invalidate its range and metadata.
 */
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

/**
 * return the number of stored inlay hints.
 */
u64 lsp_hints_count(const LspHints* hints) {
    return hints->items.len / static_cast(u64, sizeof(LspHint));
}

/**
 * return a const pointer to the stored inlay hint array.
 */
const LspHint* lsp_hints_items(const LspHints* hints) {
    return reinterpret_cast(const LspHint*, hints->items.data);
}

/**
 * return a mutable pointer to the stored inlay hint array.
 */
static LspHint* hints_mut(LspHints* hints) {
    return reinterpret_cast(LspHint*, hints->items.data);
}

/**
 * store bounded label text with the ordinary virtual-text role.
 */
[[nodiscard]] ExecStatus lsp_hints_push(LspHints* hints, u64 byte, ByteSlice text) {
    return lsp_hints_push_kind(hints, byte, text, LAYOUT_VIRT_STYLE_DEFAULT);
}

/**
 * store bounded label text and its rendering role, truncating on a UTF-8 boundary.
 */
[[nodiscard]] ExecStatus lsp_hints_push_kind(
    LspHints* hints,
    u64 byte,
    ByteSlice text,
    LayoutVirtualStyle style
) {
    assert(hints != nullptr);
    if (lsp_hints_count(hints) >= LSP_HINTS_MAX) {
        return STATUS_OK;
    }
    u64 take = clamp_utf8(text, min_u64(text.len, LSP_HINT_TEXT_MAX));
    LspHint hint = {
        .byte = byte,
        .text_off = narrow_u32(hints->text.len),
        .text_len = narrow_u32(take),
        .style = style,
    };
    ExecStatus status = heap_buf_append(&hints->text, text.ptr, take);
    if (status == STATUS_OK) {
        status = heap_buf_append(&hints->items, &hint, sizeof(hint));
    }
    return status;
}

/**
 * copy one bounded tooltip for its exact source byte without publishing partial state on OOM.
 */
[[nodiscard]] ExecStatus lsp_hint_tooltip_push(
    LspHints* hints,
    u64 byte,
    ByteSlice text,
    bool literal
) {
    assert(hints != nullptr);
    u64 count = hints->tooltips.len / static_cast(u64, sizeof(LspHintTooltip));
    if (count >= LSP_HINT_TOOLTIPS_MAX || hints->tooltip_text.len >= LSP_HINT_TOOLTIP_BYTES_MAX) {
        return STATUS_OK;
    }
    u64 room = LSP_HINT_TOOLTIP_BYTES_MAX - hints->tooltip_text.len;
    u64 take = min_u64(min_u64(text.len, LSP_HINT_TOOLTIP_TEXT_MAX), room);
    take = clamp_utf8(text, take);
    if (take == 0) {
        return STATUS_OK;
    }
    LspHintTooltip item = {
        .byte = byte,
        .text_off = narrow_u32(hints->tooltip_text.len),
        .text_len = narrow_u32(take),
        .literal = literal,
    };
    ExecStatus status = heap_buf_append(&hints->tooltip_text, text.ptr, take);
    if (status != STATUS_OK) {
        return status;
    }
    status = heap_buf_append(&hints->tooltips, &item, sizeof(item));
    if (status != STATUS_OK) {
        hints->tooltip_text.len = item.text_off;
    }
    return status;
}

/**
 * return the last tooltip at one exact source byte, or empty when none exists.
 */
ByteSlice lsp_hint_tooltip_at(const LspHints* hints, u64 byte, bool* literal) {
    assert(hints != nullptr);
    assert(literal != nullptr);
    const LspHintTooltip* items = reinterpret_cast(const LspHintTooltip*, hints->tooltips.data);
    u64 count = hints->tooltips.len / static_cast(u64, sizeof(LspHintTooltip));
    const LspHintTooltip* found = nullptr;
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].byte == byte) {
            found = &items[index];
        }
    }
    if (found == nullptr) {
        return slice_empty();
    }
    *literal = found->literal;
    return slice_from_parts(hints->tooltip_text.data + found->text_off, found->text_len);
}

/**
 * store one bounded location from a label part without publishing partial state on OOM.
 */
[[nodiscard]] ExecStatus lsp_hint_location_push(
    LspHints* hints,
    u64 byte,
    ByteSlice uri,
    u32 line,
    u32 character
) {
    assert(hints != nullptr);
    u64 count = hints->locations.len / static_cast(u64, sizeof(LspHintLocation));
    if (count >= LSP_HINT_TOOLTIPS_MAX || uri.len == 0) {
        return STATUS_OK;
    }
    if (uri.len > LSP_HINT_TOOLTIP_TEXT_MAX) {
        return STATUS_OK;
    }
    if (hints->location_uris.len > LSP_HINT_TOOLTIP_BYTES_MAX - uri.len) {
        return STATUS_OK;
    }
    LspHintLocation item = {
        .byte = byte,
        .uri_off = narrow_u32(hints->location_uris.len),
        .uri_len = narrow_u32(uri.len),
        .line = line,
        .character = character,
    };
    ExecStatus status = heap_buf_append(&hints->location_uris, uri.ptr, uri.len);
    if (status != STATUS_OK) {
        return status;
    }
    status = heap_buf_append(&hints->locations, &item, sizeof(item));
    if (status != STATUS_OK) {
        hints->location_uris.len = item.uri_off;
    }
    return status;
}

/**
 * count locations belonging to one exact source byte.
 */
u64 lsp_hint_location_count_at(const LspHints* hints, u64 byte) {
    assert(hints != nullptr);
    const LspHintLocation* items = reinterpret_cast(const LspHintLocation*, hints->locations.data);
    u64 count = hints->locations.len / static_cast(u64, sizeof(LspHintLocation));
    u64 found = 0;
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].byte == byte) {
            found += 1U;
        }
    }
    return found;
}

/**
 * return one location at an exact anchor in original label-part order.
 */
bool lsp_hint_location_at(const LspHints* hints, u64 byte, u64 index, LspHintLoc* out) {
    assert(hints != nullptr);
    assert(out != nullptr);
    const LspHintLocation* items = reinterpret_cast(const LspHintLocation*, hints->locations.data);
    u64 count = hints->locations.len / static_cast(u64, sizeof(LspHintLocation));
    u64 found = 0;
    for (u64 slot = 0; slot < count; slot += 1U) {
        if (items[slot].byte != byte) {
            continue;
        }
        if (found == index) {
            out->uri = slice_from_parts(
                hints->location_uris.data + items[slot].uri_off, items[slot].uri_len
            );
            out->line = items[slot].line;
            out->character = items[slot].character;
            return true;
        }
        found += 1U;
    }
    return false;
}

/**
 * stably sort hints by byte offset using insertion sort and bump the epoch counter.
 */
void lsp_hints_finish(LspHints* hints, u64* epoch_counter) {
    LspHint* items = hints_mut(hints);
    u64 count = lsp_hints_count(hints);
    for (u64 index = 1; index < count; index += 1U) {
        LspHint current = items[index];
        u64 slot = index;
        while (slot > 0 && items[slot - 1U].byte > current.byte) {
            items[slot] = items[slot - 1U];
            slot -= 1U;
        }
        items[slot] = current;
    }
    *epoch_counter += 1U;
    hints->epoch = *epoch_counter;
}

/**
 * mark hints stale, clear invalidated metadata, and advance the epoch counter.
 */
static void hints_changed(LspHints* hints, u64* epoch_counter) {
    *epoch_counter += 1U;
    hints->epoch = *epoch_counter;
    hints->stale = true;
    hints->due_ns = 0;
    hints->tooltips.len = 0;
    hints->tooltip_text.len = 0;
    hints->locations.len = 0;
    hints->location_uris.len = 0;
}

/**
 * remap hint anchors through changes and discard stale metadata.
 */
void lsp_hints_map(LspHints* hints, const ChangeSet* changes, u64* epoch_counter) {
    assert(hints != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    LspHint* items = hints_mut(hints);
    u64 count = lsp_hints_count(hints);
    for (u64 index = 0; index < count; index += 1U) {
        items[index].byte = change_map_pos(changes, items[index].byte, ASSOC_AFTER);
    }
    hints_changed(hints, epoch_counter);
}

/**
 * remap hint anchors through undo steps and discard stale metadata.
 */
void lsp_hints_map_steps(
    LspHints* hints,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count,
    u64* epoch_counter
) {
    assert(hints != nullptr);
    if (count == 0) {
        return;
    }
    LspHint* items = hints_mut(hints);
    u64 total = lsp_hints_count(hints);
    for (u64 index = 0; index < total; index += 1U) {
        items[index].byte = undo_steps_map_pos(undo, steps, count, items[index].byte, ASSOC_AFTER);
    }
    hints_changed(hints, epoch_counter);
}

/**
 * initialize empty symbol outline storage.
 */
void lsp_symbols_init(LspSymbols* symbols) {
    assert(symbols != nullptr);
    *symbols = (LspSymbols){ 0 };
    heap_buf_init(&symbols->items);
    heap_buf_init(&symbols->names);
    symbols->stale = true;
}

/**
 * free backing buffers owned by symbols.
 */
void lsp_symbols_destroy(LspSymbols* symbols) {
    assert(symbols != nullptr);
    heap_buf_destroy(&symbols->items);
    heap_buf_destroy(&symbols->names);
}

/**
 * clear stored symbols and mark the outline stale.
 */
void lsp_symbols_clear(LspSymbols* symbols) {
    assert(symbols != nullptr);
    symbols->items.len = 0;
    symbols->names.len = 0;
    symbols->due_ns = 0;
    symbols->stale = true;
}

/**
 * return the number of stored symbol entries.
 */
u64 lsp_symbols_count(const LspSymbols* symbols) {
    return symbols->items.len / static_cast(u64, sizeof(LspSymbol));
}

/**
 * append one bounded symbol entry with UTF-8 boundary truncation.
 */
[[nodiscard]] ExecStatus lsp_symbols_push(
    LspSymbols* symbols,
    u64 start,
    u64 end,
    u32 depth,
    ByteSlice name
) {
    assert(symbols != nullptr);
    if (lsp_symbols_count(symbols) >= LSP_SYMBOLS_MAX) {
        return STATUS_OK;
    }
    u64 take = clamp_utf8(name, min_u64(name.len, LSP_SYMBOL_NAME_MAX));
    LspSymbol symbol = {
        .start = start,
        .end = end,
        .name_off = narrow_u32(symbols->names.len),
        .name_len = narrow_u32(take),
        .depth = depth,
    };
    ExecStatus status = heap_buf_append(&symbols->names, name.ptr, take);
    if (status == STATUS_OK) {
        status = heap_buf_append(&symbols->items, &symbol, sizeof(symbol));
    }
    return status;
}

/**
 * return a mutable pointer to the stored symbol array.
 */
static LspSymbol* symbols_mut(LspSymbols* symbols) {
    return reinterpret_cast(LspSymbol*, symbols->items.data);
}

/**
 * remap symbol byte ranges through a change set.
 */
void lsp_symbols_map(LspSymbols* symbols, const ChangeSet* changes) {
    assert(symbols != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    LspSymbol* items = symbols_mut(symbols);
    u64 count = lsp_symbols_count(symbols);
    for (u64 index = 0; index < count; index += 1U) {
        items[index].start = change_map_pos(changes, items[index].start, ASSOC_AFTER);
        u64 mapped_end = change_map_pos(changes, items[index].end, ASSOC_BEFORE);
        items[index].end = max_u64(items[index].start, mapped_end);
    }
    symbols->stale = true;
    symbols->due_ns = 0;
}

/**
 * remap symbol byte ranges through undo steps.
 */
void lsp_symbols_map_steps(
    LspSymbols* symbols,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count
) {
    assert(symbols != nullptr);
    if (count == 0) {
        return;
    }
    LspSymbol* items = symbols_mut(symbols);
    u64 total = lsp_symbols_count(symbols);
    for (u64 index = 0; index < total; index += 1U) {
        items[index].start =
            undo_steps_map_pos(undo, steps, count, items[index].start, ASSOC_AFTER);
        u64 mapped_end = undo_steps_map_pos(undo, steps, count, items[index].end, ASSOC_BEFORE);
        items[index].end = max_u64(items[index].start, mapped_end);
    }
    symbols->stale = true;
    symbols->due_ns = 0;
}

/**
 * return the deepest symbol name whose range contains offset.
 */
ByteSlice lsp_symbol_at(const LspSymbols* symbols, u64 offset) {
    const LspSymbol* items = reinterpret_cast(const LspSymbol*, symbols->items.data);
    u64 count = lsp_symbols_count(symbols);
    const LspSymbol* best = nullptr;
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].start > offset || offset >= items[index].end) {
            continue;
        }
        if (best == nullptr || items[index].depth >= best->depth) {
            best = &items[index];
        }
    }
    if (best == nullptr) {
        return slice_empty();
    }
    return slice_from_parts(symbols->names.data + best->name_off, best->name_len);
}

/**
 * return true when left spans strictly more bytes than right.
 */
static bool symbol_outer(const LspSymbol* left, const LspSymbol* right) {
    return (left->end - left->start) > (right->end - right->start);
}

/**
 * insert one enclosing symbol into the bounded outermost-first chain.
 */
static void chain_insert(
    const LspSymbol* chain[static LSP_SYMBOL_CHAIN_MAX],
    u32* count,
    const LspSymbol* symbol
) {
    u32 at = *count;
    while (at > 0 && symbol_outer(symbol, chain[at - 1U])) {
        at -= 1U;
    }
    if (*count == LSP_SYMBOL_CHAIN_MAX) {
        if (at == 0) {
            return;
        }
        for (u32 shift = 1; shift < at; shift += 1U) {
            chain[shift - 1U] = chain[shift];
        }
        chain[at - 1U] = symbol;
        return;
    }
    for (u32 shift = *count; shift > at; shift -= 1U) {
        chain[shift] = chain[shift - 1U];
    }
    chain[at] = symbol;
    *count += 1U;
}

/**
 * collect up to LSP_SYMBOL_CHAIN_MAX enclosing symbols ordered from outermost to innermost.
 */
u32 lsp_symbol_chain(
    const LspSymbols* symbols,
    u64 offset,
    ByteSlice out_names[static LSP_SYMBOL_CHAIN_MAX]
) {
    assert(symbols != nullptr);
    const LspSymbol* items = reinterpret_cast(const LspSymbol*, symbols->items.data);
    u64 count = lsp_symbols_count(symbols);
    const LspSymbol* chain[LSP_SYMBOL_CHAIN_MAX];
    u32 length = 0;
    for (u64 index = 0; index < count; index += 1U) {
        const LspSymbol* symbol = &items[index];
        if (symbol->start > offset || offset >= symbol->end) {
            continue;
        }
        chain_insert(chain, &length, symbol);
    }
    for (u32 slot = 0; slot < length; slot += 1U) {
        out_names[slot] =
            slice_from_parts(symbols->names.data + chain[slot]->name_off, chain[slot]->name_len);
    }
    return length;
}

/**
 * initialize empty semantic token span storage.
 */
void lsp_sem_init(LspSemanticTokens* semantic) {
    assert(semantic != nullptr);
    *semantic = (LspSemanticTokens){ 0 };
    heap_buf_init(&semantic->spans);
    semantic->stale = true;
}

/**
 * free backing storage owned by semantic token spans.
 */
void lsp_sem_destroy(LspSemanticTokens* semantic) {
    assert(semantic != nullptr);
    heap_buf_destroy(&semantic->spans);
}

/**
 * clear semantic token spans and mark them stale.
 */
void lsp_sem_clear(LspSemanticTokens* semantic) {
    assert(semantic != nullptr);
    semantic->spans.len = 0;
    semantic->due_ns = 0;
    semantic->stale = true;
}

/**
 * return the number of stored semantic token spans.
 */
u64 lsp_sem_count(const LspSemanticTokens* semantic) {
    return semantic->spans.len / static_cast(u64, sizeof(SyntaxSpan));
}

/**
 * return a const pointer to stored semantic token spans.
 */
const SyntaxSpan* lsp_sem_items(const LspSemanticTokens* semantic) {
    return reinterpret_cast(const SyntaxSpan*, semantic->spans.data);
}

/**
 * append one non-empty semantic token span, coalescing adjacent spans of equal kind.
 */
[[nodiscard]] ExecStatus lsp_sem_push(
    LspSemanticTokens* semantic,
    u64 start,
    u64 end,
    TokenKind kind
) {
    assert(semantic != nullptr);
    if (start >= end) {
        return STATUS_OK;
    }
    u64 count = lsp_sem_count(semantic);
    if (count > 0) {
        SyntaxSpan* spans = reinterpret_cast(SyntaxSpan*, semantic->spans.data);
        SyntaxSpan* previous = &spans[count - 1U];
        if (start < previous->end) {
            return STATUS_OK;
        }
        if (start == previous->end && previous->kind == kind) {
            previous->end = end;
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
    return heap_buf_append(&semantic->spans, &span, sizeof(span));
}

/**
 * remap semantic token spans through a change set and drop empty results.
 */
void lsp_sem_map(LspSemanticTokens* semantic, const ChangeSet* changes) {
    assert(semantic != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    SyntaxSpan* items = reinterpret_cast(SyntaxSpan*, semantic->spans.data);
    u64 count = lsp_sem_count(semantic);
    u64 kept = 0;
    for (u64 index = 0; index < count; index += 1U) {
        u64 start = change_map_pos(changes, items[index].start, ASSOC_AFTER);
        u64 end = change_map_pos(changes, items[index].end, ASSOC_BEFORE);
        if (start < end) {
            items[kept] = (SyntaxSpan){
                .start = start,
                .end = end,
                .kind = items[index].kind,
            };
            kept += 1U;
        }
    }
    semantic->spans.len = kept * static_cast(u64, sizeof(SyntaxSpan));
    semantic->stale = true;
    semantic->due_ns = 0;
}

/**
 * remap semantic token spans through undo steps and drop empty results.
 */
void lsp_sem_map_steps(
    LspSemanticTokens* semantic,
    const UndoTree* undo,
    const UndoStep* steps,
    u64 count
) {
    assert(semantic != nullptr);
    if (count == 0) {
        return;
    }
    SyntaxSpan* items = reinterpret_cast(SyntaxSpan*, semantic->spans.data);
    u64 total = lsp_sem_count(semantic);
    u64 kept = 0;
    for (u64 index = 0; index < total; index += 1U) {
        u64 start = undo_steps_map_pos(undo, steps, count, items[index].start, ASSOC_AFTER);
        u64 end = undo_steps_map_pos(undo, steps, count, items[index].end, ASSOC_BEFORE);
        if (start < end) {
            items[kept] = (SyntaxSpan){
                .start = start,
                .end = end,
                .kind = items[index].kind,
            };
            kept += 1U;
        }
    }
    semantic->spans.len = kept * static_cast(u64, sizeof(SyntaxSpan));
    semantic->stale = true;
    semantic->due_ns = 0;
}
