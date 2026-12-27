/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-27
 */
#include "editor/words.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t SCAN_CHUNK = 4096;
constexpr uint32_t HASH_SEED = 2166136261U;
constexpr uint32_t HASH_PRIME = 16777619U;

bool word_is_byte(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
           || (byte >= '0' && byte <= '9') || byte == '_' || byte >= 0x80U;
}

void words_init(WordIndex* idx) {
    *idx = (WordIndex){ 0 };
    heap_buf_init(&idx->occ);
}

void words_destroy(WordIndex* idx) {
    heap_buf_destroy(&idx->occ);
    idx->valid = false;
}

void words_invalidate(WordIndex* idx) {
    idx->valid = false;
    idx->occ.len = 0;
}

uint64_t words_count(const WordIndex* idx) {
    return idx->occ.len / (uint64_t)sizeof(WordOcc);
}

const WordOcc* words_items(const WordIndex* idx) {
    return (const WordOcc*)idx->occ.data;
}

typedef struct {
    uint64_t start;
    uint64_t len;
    uint32_t hash;
    uint8_t first;
    bool active;
} Run;

static ExecStatus emit(HeapBuf* out, const Run* run) {
    bool fits = run->len >= WORD_LEN_MIN && run->len <= WORD_LEN_MAX
                && !(run->first >= '0' && run->first <= '9');
    if (!fits) {
        return STATUS_OK;
    }
    if (out->len / (uint64_t)sizeof(WordOcc) >= WORD_OCC_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    WordOcc occ = { .start = run->start, .len = (uint32_t)run->len, .hash = run->hash };
    return heap_buf_append(out, &occ, (uint64_t)sizeof(occ));
}

/* Both ends of [from, to) lie on word boundaries, so the words inside are whole. */
static ExecStatus scan_range(const Buffer* buf, uint64_t from, uint64_t to, HeapBuf* out) {
    uint8_t chunk[SCAN_CHUNK];
    Run run = { 0 };
    ExecStatus st = STATUS_OK;
    uint64_t pos = from;
    while (st == STATUS_OK && pos < to) {
        uint64_t take = min_u64(SCAN_CHUNK, to - pos);
        st = buffer_read(buf, pos, take, chunk);
        for (uint64_t i = 0; st == STATUS_OK && i < take; i += 1U) {
            uint8_t byte = chunk[i];
            if (word_is_byte(byte)) {
                if (!run.active) {
                    run =
                        (Run){ .start = pos + i, .hash = HASH_SEED, .first = byte, .active = true };
                }
                run.hash = (run.hash ^ byte) * HASH_PRIME;
                run.len += 1U;
            } else if (run.active) {
                st = emit(out, &run);
                run.active = false;
            }
        }
        pos += take;
    }
    if (st == STATUS_OK && run.active) {
        st = emit(out, &run);
    }
    return st;
}

[[nodiscard]] ExecStatus words_rebuild(WordIndex* idx, const Buffer* buf) {
    words_invalidate(idx);
    uint64_t total = buffer_total_bytes(buf);
    if (total > WORD_BUFFER_BYTES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = scan_range(buf, 0, total, &idx->occ);
    if (st != STATUS_OK) {
        words_invalidate(idx);
        return st;
    }
    idx->total = total;
    idx->valid = true;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus words_ensure(WordIndex* idx, const Buffer* buf) {
    if (idx->valid && idx->total == buffer_total_bytes(buf)) {
        return STATUS_OK;
    }
    return words_rebuild(idx, buf);
}

typedef struct {
    uint64_t lo;
    uint64_t hi;
} Span;

static bool byte_is_word_at(const Buffer* buf, uint64_t pos) {
    uint8_t byte = 0;
    return buffer_read(buf, pos, 1, &byte) == STATUS_OK && word_is_byte(byte);
}

static ExecStatus push_span(HeapBuf* spans, uint64_t lo, uint64_t hi) {
    uint64_t count = spans->len / (uint64_t)sizeof(Span);
    if (count > 0) {
        Span* last = &((Span*)spans->data)[count - 1U];
        if (lo <= last->hi) {
            last->hi = hi > last->hi ? hi : last->hi;
            return STATUS_OK;
        }
    }
    Span span = { .lo = lo, .hi = hi };
    return heap_buf_append(spans, &span, (uint64_t)sizeof(span));
}

static ExecStatus dirty_spans(const Buffer* buf, const ChangeSet* cs, HeapBuf* spans) {
    uint64_t total = buffer_total_bytes(buf);
    const Change* items = change_set_items(cs);
    const uint64_t* starts = change_set_new_starts(cs);
    uint64_t count = change_set_count(cs);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        uint64_t lo = starts[i];
        uint64_t hi = lo + items[i].inserted_len;
        assert(hi <= total);
        while (lo > 0 && byte_is_word_at(buf, lo - 1U)) {
            lo -= 1U;
        }
        while (hi < total && byte_is_word_at(buf, hi)) {
            hi += 1U;
        }
        st = push_span(spans, lo, hi);
    }
    return st;
}

static bool touches_change(
    const Change* items,
    uint64_t count,
    uint64_t* cursor,
    const WordOcc* occ
) {
    uint64_t end = occ->start + occ->len;
    while (*cursor < count && items[*cursor].pos + items[*cursor].deleted_len < occ->start) {
        *cursor += 1U;
    }
    return *cursor < count && items[*cursor].pos <= end;
}

static ExecStatus keep_survivors(const WordIndex* idx, const ChangeSet* cs, HeapBuf* kept) {
    const Change* items = change_set_items(cs);
    uint64_t count = change_set_count(cs);
    const WordOcc* occ = words_items(idx);
    uint64_t n = words_count(idx);
    uint64_t cursor = 0;
    ChangeCursor map = { 0 };
    change_cursor_init(&map, cs, false);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; st == STATUS_OK && i < n; i += 1U) {
        if (touches_change(items, count, &cursor, &occ[i])) {
            continue;
        }
        WordOcc moved = occ[i];
        moved.start = change_cursor_map(&map, occ[i].start, ASSOC_BEFORE);
        st = heap_buf_append(kept, &moved, (uint64_t)sizeof(moved));
    }
    return st;
}

static ExecStatus merge_sorted(const HeapBuf* a, const HeapBuf* b, HeapBuf* out) {
    const WordOcc* pa = (const WordOcc*)a->data;
    const WordOcc* pb = (const WordOcc*)b->data;
    uint64_t na = a->len / (uint64_t)sizeof(WordOcc);
    uint64_t nb = b->len / (uint64_t)sizeof(WordOcc);
    if (na + nb > WORD_OCC_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = heap_buf_reserve(out, (na + nb) * (uint64_t)sizeof(WordOcc));
    uint64_t i = 0;
    uint64_t j = 0;
    while (st == STATUS_OK && (i < na || j < nb)) {
        bool take_a = j >= nb || (i < na && pa[i].start < pb[j].start);
        const WordOcc* pick = take_a ? &pa[i] : &pb[j];
        st = heap_buf_append(out, pick, (uint64_t)sizeof(WordOcc));
        i += take_a ? 1U : 0U;
        j += take_a ? 0U : 1U;
    }
    return st;
}

[[nodiscard]] ExecStatus words_on_changes(WordIndex* idx, const Buffer* buf, const ChangeSet* cs) {
    if (!idx->valid) {
        return STATUS_OK;
    }
    uint64_t total = buffer_total_bytes(buf);
    if (total > WORD_BUFFER_BYTES_MAX) {
        words_invalidate(idx);
        return STATUS_OK;
    }
    HeapBuf kept = { 0 };
    HeapBuf fresh = { 0 };
    HeapBuf spans = { 0 };
    HeapBuf merged = { 0 };
    heap_buf_init(&kept);
    heap_buf_init(&fresh);
    heap_buf_init(&spans);
    heap_buf_init(&merged);
    ExecStatus st = keep_survivors(idx, cs, &kept);
    if (st == STATUS_OK) {
        st = dirty_spans(buf, cs, &spans);
    }
    const Span* list = (const Span*)spans.data;
    uint64_t span_count = spans.len / (uint64_t)sizeof(Span);
    for (uint64_t i = 0; st == STATUS_OK && i < span_count; i += 1U) {
        st = scan_range(buf, list[i].lo, list[i].hi, &fresh);
    }
    if (st == STATUS_OK) {
        st = merge_sorted(&kept, &fresh, &merged);
    }
    if (st == STATUS_OK) {
        HeapBuf old = idx->occ;
        idx->occ = merged;
        merged = old;
        idx->total = total;
    } else if (st == STATUS_ERR_OVERFLOW) {
        words_invalidate(idx);
        st = STATUS_OK;
    }
    heap_buf_destroy(&kept);
    heap_buf_destroy(&fresh);
    heap_buf_destroy(&spans);
    heap_buf_destroy(&merged);
    return st;
}

[[nodiscard]] ExecStatus words_on_steps(
    WordIndex* idx,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
) {
    if (!idx->valid) {
        return STATUS_OK;
    }
    if (count != 1U) {
        words_invalidate(idx);
        return STATUS_OK;
    }
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), steps[0].node_id);
    if (!steps[0].is_inverse) {
        return words_on_changes(idx, buf, undo_node_changes(node));
    }
    ChangeSet* inverse = nullptr;
    ExecStatus st = change_set_invert(allocator_heap(), undo_node_changes(node), &inverse);
    if (st == STATUS_OK) {
        st = words_on_changes(idx, buf, inverse);
    }
    change_set_destroy(inverse);
    return st;
}
