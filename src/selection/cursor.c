#include "selection/cursor.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/grapheme.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t WINDOW_HALF_INITIAL = 256;
constexpr uint64_t WINDOW_HALF_MAX = 1ULL << 20;
constexpr uint64_t WINDOW_EDGE_MARGIN = 16;

typedef enum : uint8_t {
    BREAK_SNAP_FLOOR = 0,
    BREAK_PREV = 1,
    BREAK_NEXT = 2,
} BreakOp;

static ExecStatus break_in_window(
    const Buffer* buf,
    Arena* scratch,
    uint64_t pos,
    uint64_t half,
    BreakOp op,
    uint64_t* out_pos,
    bool* out_touches_edge
) {
    uint64_t total = buffer_total_bytes(buf);
    uint64_t base = pos > half ? pos - half : 0;
    uint64_t end = pos + half < total ? pos + half : total;
    uint64_t len = end - base;
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, len, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    st = buffer_read(buf, base, len, raw);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice bytes = slice_from_parts(raw, len);
    uint64_t rel = pos - base;
    uint64_t found = 0;
    switch (op) {
    case BREAK_SNAP_FLOOR:
        found = grapheme_snap_boundary_floor(bytes, rel);
        *out_touches_edge = found < WINDOW_EDGE_MARGIN && base > 0;
        break;
    case BREAK_PREV:
        found = grapheme_prev_break(bytes, rel);
        *out_touches_edge = found < WINDOW_EDGE_MARGIN && base > 0;
        break;
    case BREAK_NEXT:
        found = grapheme_next_break(bytes, rel);
        *out_touches_edge = found + WINDOW_EDGE_MARGIN >= len && end < total;
        break;
    }
    *out_pos = base + found;
    return STATUS_OK;
}

static ExecStatus find_break(
    const Buffer* buf,
    Arena* scratch,
    uint64_t pos,
    BreakOp op,
    uint64_t* out_pos
) {
    uint64_t total = buffer_total_bytes(buf);
    assert(pos <= total);
    (void)total;
    ArenaMark mark = arena_mark(scratch);
    uint64_t half = WINDOW_HALF_INITIAL;
    ExecStatus st = STATUS_OK;
    while (true) {
        bool touches_edge = false;
        arena_rewind(scratch, mark);
        st = break_in_window(buf, scratch, pos, half, op, out_pos, &touches_edge);
        if (st != STATUS_OK || !touches_edge || half >= WINDOW_HALF_MAX) {
            break;
        }
        half *= 2;
    }
    arena_rewind(scratch, mark);
    return st;
}

[[nodiscard]] ExecStatus sel_snap_grapheme(
    const Buffer* buf,
    Arena* scratch,
    uint64_t pos,
    uint64_t* out_pos
) {
    assert(buf != nullptr);
    assert(scratch != nullptr);
    assert(out_pos != nullptr);
    uint64_t clamped = min_u64(pos, buffer_total_bytes(buf));
    return find_break(buf, scratch, clamped, BREAK_SNAP_FLOOR, out_pos);
}

[[nodiscard]] ExecStatus sel_snap(
    const Buffer* buf,
    Arena* scratch,
    Selection* sel
) {
    assert(sel != nullptr);
    uint64_t anchor = 0;
    ExecStatus st = sel_snap_grapheme(buf, scratch, sel->anchor, &anchor);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t head = 0;
    st = sel_snap_grapheme(buf, scratch, sel->head, &head);
    if (st != STATUS_OK) {
        return st;
    }
    sel->anchor = anchor;
    sel->head = head;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus sel_cursor_cell(
    const Buffer* buf,
    Arena* scratch,
    Selection sel,
    CursorCell* out_cell
) {
    assert(out_cell != nullptr);
    uint64_t total = buffer_total_bytes(buf);
    uint64_t head = 0;
    ExecStatus st = sel_snap_grapheme(buf, scratch, sel.head, &head);
    if (st != STATUS_OK) {
        return st;
    }
    if (sel.head > sel.anchor) {
        uint64_t start = 0;
        st = find_break(buf, scratch, head, BREAK_PREV, &start);
        if (st != STATUS_OK) {
            return st;
        }
        *out_cell = (CursorCell){ .start = start, .end = head, .is_eof = false };
        return STATUS_OK;
    }
    if (head >= total) {
        *out_cell = (CursorCell){ .start = total, .end = total, .is_eof = true };
        return STATUS_OK;
    }
    uint64_t end = 0;
    st = find_break(buf, scratch, head, BREAK_NEXT, &end);
    if (st != STATUS_OK) {
        return st;
    }
    *out_cell = (CursorCell){ .start = head, .end = end, .is_eof = false };
    return STATUS_OK;
}
