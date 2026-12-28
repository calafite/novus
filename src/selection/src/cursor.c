/*
 * author: Walter Linhares
 * created: 2026-10-02
 * modified: 2026-12-28
 */
#include "selection/cursor.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/grapheme.h"

#include <assert.h>

static constexpr u64 WINDOW_HALF_INITIAL = 256U;
static constexpr u64 WINDOW_HALF_MAX = 1ULL << 20U;
static constexpr u64 WINDOW_EDGE_MARGIN = 16U;

typedef enum : u8 {
    BREAK_SNAP_FLOOR = 0,
    BREAK_PREV = 1,
    BREAK_NEXT = 2,
} BreakOp;

typedef struct {
    const Buffer* buffer;
    Arena* scratch;
    u64 position;
    u64 half;
    BreakOp operation;
} BreakWindow;

/**
 * read one window around a byte offset and locate the requested grapheme break.
 *
 * @param request window bounds, buffer, scratch arena, and break operation
 * @param out_position non-null output receiving the resolved absolute offset
 * @param out_touches_edge non-null output set when the result nears a clipped window edge
 * @return execution status; STATUS_OK on success or arena/buffer error
 */
[[nodiscard]] static ExecStatus break_in_window(
    const BreakWindow* request,
    u64* out_position,
    bool* out_touches_edge
) {
    const u64 total = buffer_total_bytes(request->buffer);
    u64 base = 0U;
    if (request->position > request->half) {
        base = request->position - request->half;
    }
    u64 end = total;
    if (request->position + request->half < total) {
        end = request->position + request->half;
    }
    const u64 length = end - base;
    void* raw = nullptr;
    TRY(arena_alloc(request->scratch, length, 1U, &raw));
    TRY(buffer_read(request->buffer, base, length, raw));
    const ByteSlice bytes = slice_from_parts(reinterpret_cast(const u8*, raw), length);
    const u64 relative = request->position - base;
    u64 found = 0U;
    switch (request->operation) {
    case BREAK_SNAP_FLOOR:
        found = grapheme_snap_floor(bytes, relative);
        *out_touches_edge = found < WINDOW_EDGE_MARGIN && base > 0U;
        break;
    case BREAK_PREV:
        found = grapheme_prev_break(bytes, relative);
        *out_touches_edge = found < WINDOW_EDGE_MARGIN && base > 0U;
        break;
    case BREAK_NEXT:
        found = grapheme_next_break(bytes, relative);
        *out_touches_edge = found + WINDOW_EDGE_MARGIN >= length && end < total;
        break;
    }
    *out_position = base + found;
    return STATUS_OK;
}

/**
 * locate a grapheme break around position using geometrically growing windows.
 *
 * @param buffer non-null buffer to read from
 * @param scratch non-null arena rewound before return
 * @param position byte offset within buffer bounds
 * @param operation break search mode
 * @param out_position non-null output receiving the resolved offset
 * @return execution status; STATUS_OK on success or arena/buffer error
 */
[[nodiscard]] static ExecStatus find_break(
    const Buffer* buffer,
    Arena* scratch,
    u64 position,
    BreakOp operation,
    u64* out_position
) {
    assert(position <= buffer_total_bytes(buffer));
    const ArenaMark mark = arena_mark(scratch);
    u64 half = WINDOW_HALF_INITIAL;
    ExecStatus status = STATUS_OK;
    while (true) {
        bool touches_edge = false;
        arena_rewind(scratch, mark);
        const BreakWindow request = {
            .buffer = buffer,
            .scratch = scratch,
            .position = position,
            .half = half,
            .operation = operation,
        };
        status = break_in_window(&request, out_position, &touches_edge);
        if (status != STATUS_OK || !touches_edge) {
            break;
        }
        if (half >= WINDOW_HALF_MAX) {
            break;
        }
        half *= 2U;
    }
    arena_rewind(scratch, mark);
    return status;
}

/**
 * snap a byte offset downward to the nearest grapheme cluster boundary.
 *
 * @param buffer non-null buffer to inspect
 * @param scratch non-null arena used for temporary reads
 * @param position byte offset to snap, clamped to buffer length
 * @param out_position non-null output receiving the snapped offset
 * @return execution status; STATUS_OK on success or buffer/arena error
 */
[[nodiscard]] ExecStatus sel_snap_grapheme(
    const Buffer* buffer,
    Arena* scratch,
    u64 position,
    u64* out_position
) {
    assert(buffer != nullptr);
    assert(scratch != nullptr);
    assert(out_position != nullptr);
    const u64 clamped = min_u64(position, buffer_total_bytes(buffer));
    return find_break(buffer, scratch, clamped, BREAK_SNAP_FLOOR, out_position);
}

/**
 * snap both endpoints of a selection downward to grapheme boundaries.
 *
 * @param buffer non-null buffer to inspect
 * @param scratch non-null arena used for temporary reads
 * @param selection non-null selection to update in place
 * @return execution status; STATUS_OK on success or buffer/arena error
 */
[[nodiscard]] ExecStatus sel_snap(const Buffer* buffer, Arena* scratch, Selection* selection) {
    assert(selection != nullptr);
    u64 anchor = 0U;
    TRY(sel_snap_grapheme(buffer, scratch, selection->anchor, &anchor));
    u64 head = 0U;
    TRY(sel_snap_grapheme(buffer, scratch, selection->head, &head));
    selection->anchor = anchor;
    selection->head = head;
    return STATUS_OK;
}

/**
 * compute the block cursor grapheme cell implied by a selection.
 *
 * @param buffer non-null buffer to inspect
 * @param scratch non-null arena used for temporary reads
 * @param selection selection whose head locates the cursor cell
 * @param out_cell non-null output receiving the resolved cursor cell
 * @return execution status; STATUS_OK on success or buffer/arena error
 */
[[nodiscard]] ExecStatus sel_cursor_cell(
    const Buffer* buffer,
    Arena* scratch,
    Selection selection,
    CursorCell* out_cell
) {
    assert(out_cell != nullptr);
    const u64 total = buffer_total_bytes(buffer);
    u64 head = 0U;
    TRY(sel_snap_grapheme(buffer, scratch, selection.head, &head));
    if (selection.head > selection.anchor) {
        u64 start = 0U;
        TRY(find_break(buffer, scratch, head, BREAK_PREV, &start));
        *out_cell = (CursorCell){ .start = start, .end = head, .is_eof = false };
        return STATUS_OK;
    }
    if (head >= total) {
        *out_cell = (CursorCell){ .start = total, .end = total, .is_eof = true };
        return STATUS_OK;
    }
    u64 end = 0U;
    TRY(find_break(buffer, scratch, head, BREAK_NEXT, &end));
    *out_cell = (CursorCell){ .start = head, .end = end, .is_eof = false };
    return STATUS_OK;
}
