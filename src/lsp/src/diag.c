/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/diag.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

/**
 * initialize an empty diagnostic set and its backing buffers.
 */
void lsp_diags_init(LspDiagSet* set) {
    assert(set != nullptr);
    *set = (LspDiagSet){ 0 };
    heap_buf_init(&set->items);
    heap_buf_init(&set->msgs);
}

/**
 * free the backing buffers owned by a diagnostic set.
 */
void lsp_diags_destroy(LspDiagSet* set) {
    assert(set != nullptr);
    heap_buf_destroy(&set->items);
    heap_buf_destroy(&set->msgs);
}

/**
 * discard all diagnostics and zero every severity bucket count.
 */
void lsp_diags_clear(LspDiagSet* set) {
    assert(set != nullptr);
    set->items.len = 0;
    set->msgs.len = 0;
    for (u32 index = 0; index < LSP_SEV_COUNT; index += 1U) {
        set->counts[index] = 0;
    }
}

/**
 * return the count of diagnostics currently stored.
 */
u64 lsp_diags_count(const LspDiagSet* set) {
    return set->items.len / static_cast(u64, sizeof(LspDiag));
}

/**
 * return a const pointer to the stored diagnostic array.
 */
const LspDiag* lsp_diags_items(const LspDiagSet* set) {
    return reinterpret_cast(const LspDiag*, set->items.data);
}

/**
 * return a mutable pointer to the stored diagnostic array.
 */
static LspDiag* items_mut(LspDiagSet* set) {
    return reinterpret_cast(LspDiag*, set->items.data);
}

/**
 * borrow the message bytes stored for diag inside set.
 */
ByteSlice lsp_diag_message(const LspDiagSet* set, const LspDiag* diag) {
    return slice_from_parts(set->msgs.data + diag->msg_off, diag->msg_len);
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
    LspDiag diag = {
        .start = start,
        .end = max_u64(start, end),
        .msg_off = narrow_u32(set->msgs.len),
        .msg_len = narrow_u32(text.len),
        .severity = severity,
    };
    ExecStatus status = heap_buf_append(&set->msgs, text.ptr, text.len);
    if (status == STATUS_OK) {
        status = heap_buf_append(&set->items, &diag, sizeof(diag));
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
    HeapBuf scratch = { 0 };
    heap_buf_init(&scratch);
    ExecStatus status = heap_buf_resize(&scratch, set->items.len);
    LspDiag* source = items_mut(set);
    LspDiag* target = reinterpret_cast(LspDiag*, scratch.data);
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
        core_memcpy(set->items.data, source, set->items.len);
    }
    heap_buf_destroy(&scratch);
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
    set->items.len = kept * static_cast(u64, sizeof(LspDiag));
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
    for (u64 index = 0; index < total; index += 1U) {
        LspDiag diag = items[index];
        u64 start = undo_steps_map_pos(undo, steps, count, diag.start, ASSOC_AFTER);
        u64 end = undo_steps_map_pos(undo, steps, count, diag.end, ASSOC_BEFORE);
        bool erased = diag.end > diag.start && end <= start;
        if (erased) {
            continue;
        }
        diag.start = start;
        diag.end = max_u64(start, end);
        items[kept] = diag;
        kept += 1U;
    }
    set->items.len = kept * static_cast(u64, sizeof(LspDiag));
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
