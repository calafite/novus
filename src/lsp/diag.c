#include "lsp/diag.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

void lsp_diags_init(LspDiagSet* set) {
    assert(set != nullptr);
    *set = (LspDiagSet){ 0 };
    heap_buf_init(&set->items);
    heap_buf_init(&set->msgs);
}

void lsp_diags_destroy(LspDiagSet* set) {
    assert(set != nullptr);
    heap_buf_destroy(&set->items);
    heap_buf_destroy(&set->msgs);
}

void lsp_diags_clear(LspDiagSet* set) {
    assert(set != nullptr);
    set->items.len = 0;
    set->msgs.len = 0;
    for (uint32_t i = 0; i < LSP_SEV_COUNT; i += 1U) {
        set->counts[i] = 0;
    }
}

uint64_t lsp_diags_count(const LspDiagSet* set) {
    return set->items.len / (uint64_t)sizeof(LspDiag);
}

const LspDiag* lsp_diags_items(const LspDiagSet* set) {
    return (const LspDiag*)set->items.data;
}

static LspDiag* items_mut(LspDiagSet* set) {
    return (LspDiag*)set->items.data;
}

ByteSlice lsp_diag_message(const LspDiagSet* set, const LspDiag* diag) {
    return slice_from_parts(set->msgs.data + diag->msg_off, diag->msg_len);
}

uint64_t lsp_diag_cover_end(const LspDiag* diag) {
    return diag->end > diag->start ? diag->end : diag->start + 1U;
}

[[nodiscard]] ExecStatus lsp_diags_push(
    LspDiagSet* set,
    uint64_t start,
    uint64_t end,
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
        .msg_off = u32_from_u64(set->msgs.len),
        .msg_len = u32_from_u64(text.len),
        .severity = severity,
    };
    ExecStatus st = heap_buf_append(&set->msgs, text.ptr, text.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(&set->items, &diag, sizeof(diag));
    }
    if (st == STATUS_OK) {
        set->counts[severity] += 1U;
    }
    return st;
}

static bool before(const LspDiag* a, const LspDiag* b) {
    return a->start < b->start;
}

[[nodiscard]] ExecStatus lsp_diags_finish(LspDiagSet* set) {
    uint64_t count = lsp_diags_count(set);
    HeapBuf tmp = { 0 };
    heap_buf_init(&tmp);
    ExecStatus st = heap_buf_resize(&tmp, set->items.len);
    LspDiag* src = items_mut(set);
    LspDiag* dst = (LspDiag*)tmp.data;
    for (uint64_t width = 1; st == STATUS_OK && width < count; width *= 2U) {
        for (uint64_t lo = 0; lo < count; lo += 2U * width) {
            uint64_t mid = min_u64(lo + width, count);
            uint64_t hi = min_u64(lo + 2U * width, count);
            uint64_t a = lo;
            uint64_t b = mid;
            uint64_t o = lo;
            while (a < mid && b < hi) {
                if (before(&src[b], &src[a])) {
                    dst[o] = src[b];
                    b += 1U;
                } else {
                    dst[o] = src[a];
                    a += 1U;
                }
                o += 1U;
            }
            while (a < mid) {
                dst[o] = src[a];
                a += 1U;
                o += 1U;
            }
            while (b < hi) {
                dst[o] = src[b];
                b += 1U;
                o += 1U;
            }
        }
        LspDiag* swap = src;
        src = dst;
        dst = swap;
    }
    if (st == STATUS_OK && src != items_mut(set)) {
        core_memcpy(set->items.data, src, set->items.len);
    }
    heap_buf_destroy(&tmp);
    return st;
}

static void recount(LspDiagSet* set) {
    for (uint32_t i = 0; i < LSP_SEV_COUNT; i += 1U) {
        set->counts[i] = 0;
    }
    uint64_t count = lsp_diags_count(set);
    for (uint64_t i = 0; i < count; i += 1U) {
        set->counts[items_mut(set)[i].severity] += 1U;
    }
}

void lsp_diags_map(LspDiagSet* set, const ChangeSet* changes) {
    assert(set != nullptr);
    if (change_set_count(changes) == 0) {
        return;
    }
    LspDiag* items = items_mut(set);
    uint64_t count = lsp_diags_count(set);
    uint64_t kept = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        LspDiag diag = items[i];
        uint64_t start = change_map_pos(changes, diag.start, ASSOC_AFTER);
        uint64_t end = change_map_pos(changes, diag.end, ASSOC_BEFORE);
        bool erased = diag.end > diag.start && end <= start;
        if (erased) {
            continue;
        }
        diag.start = start;
        diag.end = max_u64(start, end);
        items[kept] = diag;
        kept += 1U;
    }
    set->items.len = kept * (uint64_t)sizeof(LspDiag);
    recount(set);
}

void lsp_diags_map_steps(
    LspDiagSet* set,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
) {
    assert(set != nullptr);
    LspDiag* items = items_mut(set);
    uint64_t total = lsp_diags_count(set);
    uint64_t kept = 0;
    for (uint64_t i = 0; i < total; i += 1U) {
        LspDiag diag = items[i];
        uint64_t start = undo_steps_map_pos(undo, steps, count, diag.start, ASSOC_AFTER);
        uint64_t end = undo_steps_map_pos(undo, steps, count, diag.end, ASSOC_BEFORE);
        bool erased = diag.end > diag.start && end <= start;
        if (erased) {
            continue;
        }
        diag.start = start;
        diag.end = max_u64(start, end);
        items[kept] = diag;
        kept += 1U;
    }
    set->items.len = kept * (uint64_t)sizeof(LspDiag);
    recount(set);
}

uint64_t lsp_diags_at(const LspDiagSet* set, uint64_t pos) {
    const LspDiag* items = lsp_diags_items(set);
    uint64_t count = lsp_diags_count(set);
    uint64_t best = UINT64_MAX;
    for (uint64_t i = 0; i < count && items[i].start <= pos; i += 1U) {
        if (pos < lsp_diag_cover_end(&items[i])
            && (best == UINT64_MAX || items[i].severity < items[best].severity)) {
            best = i;
        }
    }
    return best;
}

uint64_t lsp_diags_neighbor(const LspDiagSet* set, uint64_t pos, bool forward) {
    const LspDiag* items = lsp_diags_items(set);
    uint64_t count = lsp_diags_count(set);
    if (count == 0) {
        return UINT64_MAX;
    }
    if (forward) {
        for (uint64_t i = 0; i < count; i += 1U) {
            if (items[i].start > pos) {
                return i;
            }
        }
        return 0;
    }
    for (uint64_t i = count; i > 0; i -= 1U) {
        if (items[i - 1U].start < pos) {
            return i - 1U;
        }
    }
    return count - 1U;
}

ByteSlice lsp_severity_name(LspSeverity severity) {
    switch (severity) {
    case LSP_SEV_ERROR:
        return slice_from_cstr("error");
    case LSP_SEV_WARNING:
        return slice_from_cstr("warning");
    case LSP_SEV_INFO:
        return slice_from_cstr("info");
    case LSP_SEV_HINT:
        return slice_from_cstr("hint");
    }
    return slice_from_cstr("error");
}
