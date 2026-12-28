/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "lsp/overlay.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp_test_internal.h"
#include "overlay_internal.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/layout.h"

#include <assert.h>

/**
 * lazily allocate a ByteBuffer owned by allocator when slot is null.
 */
static ExecStatus ensure_buf(Allocator allocator, ByteBuffer** slot) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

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
 * initialize embedded inlay hint storage using allocator.
 */
void lsp_hints_init(LspHints* hints, Allocator allocator) {
    assert(hints != nullptr);
    assert(allocator_is_valid(allocator));
    *hints = (LspHints){ .allocator = allocator, .stale = true };
}

/**
 * release all buffers owned by hints without freeing hints itself.
 */
void lsp_hints_deinit(LspHints* hints) {
    assert(hints != nullptr);
    Allocator allocator = hints->allocator;
    byte_buffer_destroy(hints->items);
    byte_buffer_destroy(hints->text);
    byte_buffer_destroy(hints->tooltips);
    byte_buffer_destroy(hints->tooltip_text);
    byte_buffer_destroy(hints->locations);
    byte_buffer_destroy(hints->location_uris);
    *hints = (LspHints){ .allocator = allocator };
}

/**
 * allocate an opaque empty inlay hint store backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_hints_create(Allocator allocator, LspHints** out_hints) {
    if (out_hints == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_hints = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspHints), alignof(LspHints), &raw));
    LspHints* hints = reinterpret_cast(LspHints*, raw);
    lsp_hints_init(hints, allocator);
    *out_hints = hints;
    return STATUS_OK;
}

/**
 * release all heap storage owned by hints and free hints itself; ignores null.
 */
void lsp_hints_destroy(LspHints* hints) {
    if (hints == nullptr) {
        return;
    }
    Allocator allocator = hints->allocator;
    lsp_hints_deinit(hints);
    allocator_free(allocator, hints, sizeof(LspHints));
}

/**
 * return a read-only pointer to the packed hint label text bytes.
 */
[[nodiscard]] const u8* lsp_hints_text(const LspHints* hints) {
    assert(hints != nullptr);
    return byte_buffer_data(hints->text);
}

/**
 * return the monotonic layout epoch associated with hints.
 */
[[nodiscard]] u64 lsp_hints_epoch(const LspHints* hints) {
    assert(hints != nullptr);
    return hints->epoch;
}

/**
 * return true when hints are marked stale and awaiting refresh.
 */
[[nodiscard]] bool lsp_hints_is_stale(const LspHints* hints) {
    assert(hints != nullptr);
    return hints->stale;
}

/**
 * override the stale flag on hints for whitebox test setup.
 */
void lsp_hints_set_stale(LspHints* hints, bool stale) {
    assert(hints != nullptr);
    hints->stale = stale;
}

/**
 * return the last requested hint line range for whitebox test assertions.
 */
void lsp_hints_range(const LspHints* hints, u32* out_lo, u32* out_hi) {
    assert(hints != nullptr);
    *out_lo = hints->lo_line;
    *out_hi = hints->hi_line;
}

/**
 * return true when stored document symbols are marked stale.
 */
[[nodiscard]] bool lsp_symbols_is_stale(const LspSymbols* symbols) {
    assert(symbols != nullptr);
    return symbols->stale;
}

/**
 * clear the current hint response and invalidate its range and metadata.
 */
void lsp_hints_clear(LspHints* hints) {
    assert(hints != nullptr);
    byte_buffer_clear(hints->items);
    byte_buffer_clear(hints->text);
    byte_buffer_clear(hints->tooltips);
    byte_buffer_clear(hints->tooltip_text);
    byte_buffer_clear(hints->locations);
    byte_buffer_clear(hints->location_uris);
    hints->due_ns = 0;
    hints->have_range = false;
    hints->stale = true;
}

/**
 * return the number of stored inlay hints.
 */
u64 lsp_hints_count(const LspHints* hints) {
    return byte_buffer_length(hints->items) / static_cast(u64, sizeof(LspHint));
}

/**
 * return a const pointer to the stored inlay hint array.
 */
const LspHint* lsp_hints_items(const LspHints* hints) {
    return reinterpret_cast(
        const LspHint*, reinterpret_cast(const void*, byte_buffer_data(hints->items))
    );
}

/**
 * return a mutable pointer to the stored inlay hint array.
 */
static LspHint* hints_mut(LspHints* hints) {
    return reinterpret_cast(
        LspHint*, reinterpret_cast(void*, byte_buffer_mutable_data(hints->items))
    );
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
    TRY(ensure_buf(hints->allocator, &hints->text));
    TRY(ensure_buf(hints->allocator, &hints->items));
    u64 take = clamp_utf8(text, min_u64(text.len, LSP_HINT_TEXT_MAX));
    LspHint hint = {
        .byte = byte,
        .text_off = narrow_u32(byte_buffer_length(hints->text)),
        .text_len = narrow_u32(take),
        .style = style,
    };
    ExecStatus status = byte_buffer_append(hints->text, slice_take(text, take));
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            hints->items, slice_from_parts(reinterpret_cast(const u8*, &hint), sizeof(hint))
        );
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
    u64 count = byte_buffer_length(hints->tooltips) / static_cast(u64, sizeof(LspHintTooltip));
    u64 text_len = byte_buffer_length(hints->tooltip_text);
    if (count >= LSP_HINT_TOOLTIPS_MAX || text_len >= LSP_HINT_TOOLTIP_BYTES_MAX) {
        return STATUS_OK;
    }
    u64 room = LSP_HINT_TOOLTIP_BYTES_MAX - text_len;
    u64 take = min_u64(min_u64(text.len, LSP_HINT_TOOLTIP_TEXT_MAX), room);
    take = clamp_utf8(text, take);
    if (take == 0) {
        return STATUS_OK;
    }
    TRY(ensure_buf(hints->allocator, &hints->tooltip_text));
    TRY(ensure_buf(hints->allocator, &hints->tooltips));
    LspHintTooltip item = {
        .byte = byte,
        .text_off = narrow_u32(text_len),
        .text_len = narrow_u32(take),
        .literal = literal,
    };
    ExecStatus status = byte_buffer_append(hints->tooltip_text, slice_take(text, take));
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(
        hints->tooltips, slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item))
    );
    if (status != STATUS_OK) {
        static_cast(void, byte_buffer_resize(hints->tooltip_text, item.text_off));
    }
    return status;
}

/**
 * return the last tooltip at one exact source byte, or empty when none exists.
 */
ByteSlice lsp_hint_tooltip_at(const LspHints* hints, u64 byte, bool* literal) {
    assert(hints != nullptr);
    assert(literal != nullptr);
    const LspHintTooltip* items = reinterpret_cast(
        const LspHintTooltip*, reinterpret_cast(const void*, byte_buffer_data(hints->tooltips))
    );
    u64 count = byte_buffer_length(hints->tooltips) / static_cast(u64, sizeof(LspHintTooltip));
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
    return slice_from_parts(
        byte_buffer_data(hints->tooltip_text) + found->text_off, found->text_len
    );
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
    u64 count = byte_buffer_length(hints->locations) / static_cast(u64, sizeof(LspHintLocation));
    if (count >= LSP_HINT_TOOLTIPS_MAX || uri.len == 0) {
        return STATUS_OK;
    }
    if (uri.len > LSP_HINT_TOOLTIP_TEXT_MAX) {
        return STATUS_OK;
    }
    u64 uris_len = byte_buffer_length(hints->location_uris);
    if (uris_len > LSP_HINT_TOOLTIP_BYTES_MAX - uri.len) {
        return STATUS_OK;
    }
    TRY(ensure_buf(hints->allocator, &hints->location_uris));
    TRY(ensure_buf(hints->allocator, &hints->locations));
    LspHintLocation item = {
        .byte = byte,
        .uri_off = narrow_u32(uris_len),
        .uri_len = narrow_u32(uri.len),
        .line = line,
        .character = character,
    };
    ExecStatus status = byte_buffer_append(hints->location_uris, uri);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(
        hints->locations, slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item))
    );
    if (status != STATUS_OK) {
        static_cast(void, byte_buffer_resize(hints->location_uris, item.uri_off));
    }
    return status;
}

/**
 * count locations belonging to one exact source byte.
 */
u64 lsp_hint_locations(const LspHints* hints, u64 byte) {
    assert(hints != nullptr);
    const LspHintLocation* items = reinterpret_cast(
        const LspHintLocation*, reinterpret_cast(const void*, byte_buffer_data(hints->locations))
    );
    u64 count = byte_buffer_length(hints->locations) / static_cast(u64, sizeof(LspHintLocation));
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
    const LspHintLocation* items = reinterpret_cast(
        const LspHintLocation*, reinterpret_cast(const void*, byte_buffer_data(hints->locations))
    );
    u64 count = byte_buffer_length(hints->locations) / static_cast(u64, sizeof(LspHintLocation));
    u64 found = 0;
    for (u64 slot = 0; slot < count; slot += 1U) {
        if (items[slot].byte != byte) {
            continue;
        }
        if (found == index) {
            out->uri = slice_from_parts(
                byte_buffer_data(hints->location_uris) + items[slot].uri_off, items[slot].uri_len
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
    byte_buffer_clear(hints->tooltips);
    byte_buffer_clear(hints->tooltip_text);
    byte_buffer_clear(hints->locations);
    byte_buffer_clear(hints->location_uris);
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
    UndoStepSlice step_slice = { .items = steps, .count = count };
    for (u64 index = 0; index < total; index += 1U) {
        items[index].byte = undo_steps_map_pos(undo, step_slice, items[index].byte, ASSOC_AFTER);
    }
    hints_changed(hints, epoch_counter);
}

/**
 * initialize embedded symbol outline storage using allocator.
 */
void lsp_symbols_init(LspSymbols* symbols, Allocator allocator) {
    assert(symbols != nullptr);
    assert(allocator_is_valid(allocator));
    *symbols = (LspSymbols){ .allocator = allocator, .stale = true };
}

/**
 * release all buffers owned by symbols without freeing symbols itself.
 */
void lsp_symbols_deinit(LspSymbols* symbols) {
    assert(symbols != nullptr);
    Allocator allocator = symbols->allocator;
    byte_buffer_destroy(symbols->items);
    byte_buffer_destroy(symbols->names);
    *symbols = (LspSymbols){ .allocator = allocator };
}

/**
 * allocate an opaque empty symbol outline store backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_symbols_create(Allocator allocator, LspSymbols** out_symbols) {
    if (out_symbols == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_symbols = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspSymbols), alignof(LspSymbols), &raw));
    LspSymbols* symbols = reinterpret_cast(LspSymbols*, raw);
    lsp_symbols_init(symbols, allocator);
    *out_symbols = symbols;
    return STATUS_OK;
}

/**
 * release all heap storage owned by symbols and free symbols itself; ignores null.
 */
void lsp_symbols_destroy(LspSymbols* symbols) {
    if (symbols == nullptr) {
        return;
    }
    Allocator allocator = symbols->allocator;
    lsp_symbols_deinit(symbols);
    allocator_free(allocator, symbols, sizeof(LspSymbols));
}

/**
 * clear stored symbols and mark the outline stale.
 */
void lsp_symbols_clear(LspSymbols* symbols) {
    assert(symbols != nullptr);
    byte_buffer_clear(symbols->items);
    byte_buffer_clear(symbols->names);
    symbols->due_ns = 0;
    symbols->stale = true;
}

/**
 * return the number of stored symbol entries.
 */
u64 lsp_symbols_count(const LspSymbols* symbols) {
    return byte_buffer_length(symbols->items) / static_cast(u64, sizeof(LspSymbol));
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
    TRY(ensure_buf(symbols->allocator, &symbols->names));
    TRY(ensure_buf(symbols->allocator, &symbols->items));
    u64 take = clamp_utf8(name, min_u64(name.len, LSP_SYMBOL_NAME_MAX));
    LspSymbol symbol = {
        .start = start,
        .end = end,
        .name_off = narrow_u32(byte_buffer_length(symbols->names)),
        .name_len = narrow_u32(take),
        .depth = depth,
    };
    ExecStatus status = byte_buffer_append(symbols->names, slice_take(name, take));
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            symbols->items, slice_from_parts(reinterpret_cast(const u8*, &symbol), sizeof(symbol))
        );
    }
    return status;
}

/**
 * return a mutable pointer to the stored symbol array.
 */
static LspSymbol* symbols_mut(LspSymbols* symbols) {
    return reinterpret_cast(
        LspSymbol*, reinterpret_cast(void*, byte_buffer_mutable_data(symbols->items))
    );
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
    UndoStepSlice step_slice = { .items = steps, .count = count };
    for (u64 index = 0; index < total; index += 1U) {
        items[index].start = undo_steps_map_pos(undo, step_slice, items[index].start, ASSOC_AFTER);
        u64 mapped_end = undo_steps_map_pos(undo, step_slice, items[index].end, ASSOC_BEFORE);
        items[index].end = max_u64(items[index].start, mapped_end);
    }
    symbols->stale = true;
    symbols->due_ns = 0;
}

/**
 * return the deepest symbol name whose range contains offset.
 */
ByteSlice lsp_symbol_at(const LspSymbols* symbols, u64 offset) {
    const LspSymbol* items = reinterpret_cast(
        const LspSymbol*, reinterpret_cast(const void*, byte_buffer_data(symbols->items))
    );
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
    return slice_from_parts(byte_buffer_data(symbols->names) + best->name_off, best->name_len);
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
    const LspSymbol* items = reinterpret_cast(
        const LspSymbol*, reinterpret_cast(const void*, byte_buffer_data(symbols->items))
    );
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
    const u8* name_bytes = byte_buffer_data(symbols->names);
    for (u32 slot = 0; slot < length; slot += 1U) {
        out_names[slot] =
            slice_from_parts(name_bytes + chain[slot]->name_off, chain[slot]->name_len);
    }
    return length;
}

/**
 * initialize embedded semantic token storage using allocator.
 */
void lsp_sem_init(LspSemanticTokens* semantic, Allocator allocator) {
    assert(semantic != nullptr);
    assert(allocator_is_valid(allocator));
    *semantic = (LspSemanticTokens){ .allocator = allocator, .stale = true };
}

/**
 * release all buffers owned by semantic without freeing semantic itself.
 */
void lsp_sem_deinit(LspSemanticTokens* semantic) {
    assert(semantic != nullptr);
    Allocator allocator = semantic->allocator;
    byte_buffer_destroy(semantic->spans);
    *semantic = (LspSemanticTokens){ .allocator = allocator };
}

/**
 * allocate an opaque empty semantic token store backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_sem_create(Allocator allocator, LspSemanticTokens** out_semantic) {
    if (out_semantic == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_semantic = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspSemanticTokens), alignof(LspSemanticTokens), &raw));
    LspSemanticTokens* semantic = reinterpret_cast(LspSemanticTokens*, raw);
    lsp_sem_init(semantic, allocator);
    *out_semantic = semantic;
    return STATUS_OK;
}

/**
 * release all heap storage owned by semantic and free semantic itself; ignores null.
 */
void lsp_sem_destroy(LspSemanticTokens* semantic) {
    if (semantic == nullptr) {
        return;
    }
    Allocator allocator = semantic->allocator;
    lsp_sem_deinit(semantic);
    allocator_free(allocator, semantic, sizeof(LspSemanticTokens));
}

/**
 * return true when the stored semantic tokens are marked stale and awaiting refresh.
 */
[[nodiscard]] bool lsp_sem_is_stale(const LspSemanticTokens* semantic) {
    assert(semantic != nullptr);
    return semantic->stale;
}

/**
 * clear semantic token spans and mark them stale.
 */
void lsp_sem_clear(LspSemanticTokens* semantic) {
    assert(semantic != nullptr);
    byte_buffer_clear(semantic->spans);
    semantic->due_ns = 0;
    semantic->stale = true;
}

/**
 * return the number of stored semantic token spans.
 */
u64 lsp_sem_count(const LspSemanticTokens* semantic) {
    return byte_buffer_length(semantic->spans) / static_cast(u64, sizeof(SyntaxSpan));
}

/**
 * return a const pointer to stored semantic token spans.
 */
const SyntaxSpan* lsp_sem_items(const LspSemanticTokens* semantic) {
    return reinterpret_cast(
        const SyntaxSpan*, reinterpret_cast(const void*, byte_buffer_data(semantic->spans))
    );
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
        SyntaxSpan* spans = reinterpret_cast(
            SyntaxSpan*, reinterpret_cast(void*, byte_buffer_mutable_data(semantic->spans))
        );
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
    TRY(ensure_buf(semantic->allocator, &semantic->spans));
    SyntaxSpan span = {
        .start = start,
        .end = end,
        .kind = kind,
    };
    return byte_buffer_append(
        semantic->spans, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
    );
}

/**
 * remap semantic token spans through a change set and drop empty results.
 */
void lsp_sem_map(LspSemanticTokens* semantic, const ChangeSet* changes) {
    assert(semantic != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    SyntaxSpan* items = reinterpret_cast(
        SyntaxSpan*, reinterpret_cast(void*, byte_buffer_mutable_data(semantic->spans))
    );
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
    if (semantic->spans != nullptr) {
        static_cast(
            void, byte_buffer_resize(semantic->spans, kept * static_cast(u64, sizeof(SyntaxSpan)))
        );
    }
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
    SyntaxSpan* items = reinterpret_cast(
        SyntaxSpan*, reinterpret_cast(void*, byte_buffer_mutable_data(semantic->spans))
    );
    u64 total = lsp_sem_count(semantic);
    u64 kept = 0;
    UndoStepSlice step_slice = { .items = steps, .count = count };
    for (u64 index = 0; index < total; index += 1U) {
        u64 start = undo_steps_map_pos(undo, step_slice, items[index].start, ASSOC_AFTER);
        u64 end = undo_steps_map_pos(undo, step_slice, items[index].end, ASSOC_BEFORE);
        if (start < end) {
            items[kept] = (SyntaxSpan){
                .start = start,
                .end = end,
                .kind = items[index].kind,
            };
            kept += 1U;
        }
    }
    if (semantic->spans != nullptr) {
        static_cast(
            void, byte_buffer_resize(semantic->spans, kept * static_cast(u64, sizeof(SyntaxSpan)))
        );
    }
    semantic->stale = true;
    semantic->due_ns = 0;
}
