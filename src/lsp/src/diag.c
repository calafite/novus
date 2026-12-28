/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "lsp/diag.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "diag_internal.h"

#include <assert.h>
#include <stdint.h>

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
 * initialize an embedded diagnostic set using allocator.
 */
void lsp_diags_init(LspDiagSet* set, Allocator allocator) {
    assert(set != nullptr);
    assert(allocator_is_valid(allocator));
    *set = (LspDiagSet){ .allocator = allocator };
}

/**
 * release all buffers owned by set without freeing set itself.
 */
void lsp_diags_deinit(LspDiagSet* set) {
    assert(set != nullptr);
    Allocator allocator = set->allocator;
    byte_buffer_destroy(set->items);
    byte_buffer_destroy(set->msgs);
    *set = (LspDiagSet){ .allocator = allocator };
}

/**
 * allocate an opaque empty diagnostic set backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_diags_create(Allocator allocator, LspDiagSet** out_set) {
    if (out_set == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_set = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspDiagSet), alignof(LspDiagSet), &raw));
    LspDiagSet* set = reinterpret_cast(LspDiagSet*, raw);
    lsp_diags_init(set, allocator);
    *out_set = set;
    return STATUS_OK;
}

/**
 * release all memory owned by set and free set itself; ignores null.
 */
void lsp_diags_destroy(LspDiagSet* set) {
    if (set == nullptr) {
        return;
    }
    Allocator allocator = set->allocator;
    lsp_diags_deinit(set);
    allocator_free(allocator, set, sizeof(LspDiagSet));
}

/**
 * return the number of stored diagnostics with severity.
 */
[[nodiscard]] u32 lsp_diags_severity_count(const LspDiagSet* set, LspSeverity severity) {
    assert(set != nullptr);
    u32 index = static_cast(u32, severity);
    if (index >= LSP_SEV_COUNT) {
        return 0;
    }
    return set->counts[index];
}

/**
 * discard all diagnostics and zero every severity bucket count.
 */
void lsp_diags_clear(LspDiagSet* set) {
    assert(set != nullptr);
    byte_buffer_clear(set->items);
    byte_buffer_clear(set->msgs);
    for (u32 index = 0; index < LSP_SEV_COUNT; index += 1U) {
        set->counts[index] = 0;
    }
}

/**
 * return the count of diagnostics currently stored.
 */
u64 lsp_diags_count(const LspDiagSet* set) {
    return byte_buffer_length(set->items) / static_cast(u64, sizeof(LspDiag));
}

/**
 * return a const pointer to the stored diagnostic array.
 */
const LspDiag* lsp_diags_items(const LspDiagSet* set) {
    return reinterpret_cast(
        const LspDiag*, reinterpret_cast(const void*, byte_buffer_data(set->items))
    );
}

/**
 * return a mutable pointer to the stored diagnostic array.
 */
static LspDiag* items_mut(LspDiagSet* set) {
    return reinterpret_cast(
        LspDiag*, reinterpret_cast(void*, byte_buffer_mutable_data(set->items))
    );
}

/**
 * borrow the message bytes stored for diag inside set.
 */
ByteSlice lsp_diag_message(const LspDiagSet* set, const LspDiag* diag) {
    return slice_from_parts(byte_buffer_data(set->msgs) + diag->msg_off, diag->msg_len);
}

/**
 * return the exclusive end offset covered by diag, expanding empty ranges by one byte.
 */
u64 lsp_diag_cover_end(const LspDiag* diag) {
    if (diag->end > diag->start) {
        return diag->end;
    }
    return diag->start + 1U;
}

/**
 * record one diagnostic entry up to LSP_DIAGS_MAX with message truncation.
 */
[[nodiscard]] ExecStatus lsp_diags_push(
    LspDiagSet* set,
    u64 start,
    u64 end,
    LspSeverity severity,
    ByteSlice message
) {
    assert(set != nullptr);
    assert(severity >= LSP_SEV_ERROR && severity <= LSP_SEV_HINT);
    if (lsp_diags_count(set) >= LSP_DIAGS_MAX) {
        return STATUS_OK;
    }
    ByteSlice text = slice_take(message, LSP_DIAG_MESSAGE_MAX);
    TRY(ensure_buf(set->allocator, &set->msgs));
    TRY(ensure_buf(set->allocator, &set->items));
    LspDiag diag = {
        .start = start,
        .end = max_u64(start, end),
        .msg_off = narrow_u32(byte_buffer_length(set->msgs)),
        .msg_len = narrow_u32(text.len),
        .severity = severity,
    };
    ExecStatus status = byte_buffer_append(set->msgs, text);
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            set->items, slice_from_parts(reinterpret_cast(const u8*, &diag), sizeof(diag))
        );
    }
    if (status == STATUS_OK) {
        set->counts[severity] += 1U;
    }
    return status;
}

/**
 * return true when left starts strictly before right.
 */
static bool diag_before(const LspDiag* left, const LspDiag* right) {
    return left->start < right->start;
}

/**
 * merge two adjacent sorted diagnostic runs from source into target.
 */
static void merge_run(const LspDiag* source, LspDiag* target, u64 low, u64 middle, u64 high) {
    u64 left = low;
    u64 right = middle;
    u64 out = low;
    while (left < middle && right < high) {
        if (diag_before(&source[right], &source[left])) {
            target[out] = source[right];
            right += 1U;
        } else {
            target[out] = source[left];
            left += 1U;
        }
        out += 1U;
    }
    while (left < middle) {
        target[out] = source[left];
        left += 1U;
        out += 1U;
    }
    while (right < high) {
        target[out] = source[right];
        right += 1U;
        out += 1U;
    }
}

/**
 * stably sort diagnostics by start offset using bottom-up merge sort.
 */
[[nodiscard]] ExecStatus lsp_diags_finish(LspDiagSet* set) {
    u64 count = lsp_diags_count(set);
    if (count < 2U) {
        return STATUS_OK;
    }
    ByteBuffer* scratch = nullptr;
    TRY(byte_buffer_create(set->allocator, 0, &scratch));
    u64 byte_len = byte_buffer_length(set->items);
    ExecStatus status = byte_buffer_resize(scratch, byte_len);
    LspDiag* source = items_mut(set);
    LspDiag* target =
        reinterpret_cast(LspDiag*, reinterpret_cast(void*, byte_buffer_mutable_data(scratch)));
    for (u64 width = 1; status == STATUS_OK && width < count; width *= 2U) {
        for (u64 low = 0; low < count; low += 2U * width) {
            u64 middle = min_u64(low + width, count);
            u64 high = min_u64(low + (2U * width), count);
            merge_run(source, target, low, middle, high);
        }
        LspDiag* swap = source;
        source = target;
        target = swap;
    }
    if (status == STATUS_OK && source != items_mut(set)) {
        core_memcpy(byte_buffer_mutable_data(set->items), source, byte_len);
    }
    byte_buffer_destroy(scratch);
    return status;
}

/**
 * recompute per-severity diagnostic counts after remapping or deletion.
 */
static void recount(LspDiagSet* set) {
    for (u32 index = 0; index < LSP_SEV_COUNT; index += 1U) {
        set->counts[index] = 0;
    }
    u64 count = lsp_diags_count(set);
    LspDiag* items = items_mut(set);
    for (u64 index = 0; index < count; index += 1U) {
        set->counts[items[index].severity] += 1U;
    }
}

/**
 * remap diagnostic byte spans through changes and compact away erased spans.
 */
void lsp_diags_map(LspDiagSet* set, const ChangeSet* changes) {
    assert(set != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    LspDiag* items = items_mut(set);
    u64 count = lsp_diags_count(set);
    u64 kept = 0;
    for (u64 index = 0; index < count; index += 1U) {
        LspDiag diag = items[index];
        u64 start = change_map_pos(changes, diag.start, ASSOC_AFTER);
        u64 end = change_map_pos(changes, diag.end, ASSOC_BEFORE);
        bool erased = diag.end > diag.start && end <= start;
        if (erased) {
            continue;
        }
        diag.start = start;
        diag.end = max_u64(start, end);
        items[kept] = diag;
        kept += 1U;
    }
    if (set->items != nullptr) {
        static_cast(void, byte_buffer_resize(set->items, kept * static_cast(u64, sizeof(LspDiag))));
    }
    recount(set);
}

/**
 * remap diagnostic byte spans through undo steps and compact away erased spans.
 */
void lsp_diags_map_steps(LspDiagSet* set, const UndoTree* undo, const UndoStep* steps, u64 count) {
    assert(set != nullptr);
    LspDiag* items = items_mut(set);
    u64 total = lsp_diags_count(set);
    u64 kept = 0;
    UndoStepSlice step_slice = { .items = steps, .count = count };
    for (u64 index = 0; index < total; index += 1U) {
        LspDiag diag = items[index];
        u64 start = undo_steps_map_pos(undo, step_slice, diag.start, ASSOC_AFTER);
        u64 end = undo_steps_map_pos(undo, step_slice, diag.end, ASSOC_BEFORE);
        bool erased = diag.end > diag.start && end <= start;
        if (erased) {
            continue;
        }
        diag.start = start;
        diag.end = max_u64(start, end);
        items[kept] = diag;
        kept += 1U;
    }
    if (set->items != nullptr) {
        static_cast(void, byte_buffer_resize(set->items, kept * static_cast(u64, sizeof(LspDiag))));
    }
    recount(set);
}

/**
 * find the highest-severity diagnostic covering offset, or UINT64_MAX when none matches.
 */
u64 lsp_diags_at(const LspDiagSet* set, u64 offset) {
    const LspDiag* items = lsp_diags_items(set);
    u64 count = lsp_diags_count(set);
    u64 best = UINT64_MAX;
    for (u64 index = 0; index < count && items[index].start <= offset; index += 1U) {
        if (offset >= lsp_diag_cover_end(&items[index])) {
            continue;
        }
        if (best == UINT64_MAX || items[index].severity < items[best].severity) {
            best = index;
        }
    }
    return best;
}

/**
 * locate the next or previous diagnostic relative to offset with wraparound.
 */
u64 lsp_diags_neighbor(const LspDiagSet* set, u64 offset, bool forward) {
    const LspDiag* items = lsp_diags_items(set);
    u64 count = lsp_diags_count(set);
    if (count == 0) {
        return UINT64_MAX;
    }
    if (forward) {
        for (u64 index = 0; index < count; index += 1U) {
            if (items[index].start > offset) {
                return index;
            }
        }
        return 0;
    }
    for (u64 index = count; index > 0; index -= 1U) {
        if (items[index - 1U].start < offset) {
            return index - 1U;
        }
    }
    return count - 1U;
}

/**
 * map a severity enum value to its lowercase name.
 */
ByteSlice lsp_severity_name(LspSeverity severity) {
    switch (severity) {
    case LSP_SEV_ERROR:
        return SLICE_LIT("error");
    case LSP_SEV_WARNING:
        return SLICE_LIT("warning");
    case LSP_SEV_INFO:
        return SLICE_LIT("info");
    case LSP_SEV_HINT:
        return SLICE_LIT("hint");
    }
    return SLICE_LIT("error");
}
