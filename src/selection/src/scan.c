/*
 * author: Walter Linhares
 * created: 2026-10-06
 * modified: 2026-12-27
 */
#include "selection/scan.h"

#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>

/**
 * initialize a cached read-window scanner over a buffer.
 *
 * @param scan non-null scanner state to initialize
 * @param buffer non-null buffer to read from
 */
void scan_init(Scan* scan, const Buffer* buffer) {
    assert(scan != nullptr);
    assert(buffer != nullptr);
    scan->buf = buffer;
    scan->total = buffer_total_bytes(buffer);
    scan->base = 0U;
    scan->len = 0U;
    scan->status = STATUS_OK;
}

/**
 * test whether the active window already covers the byte range low..high.
 *
 * @param scan scanner state to inspect
 * @param low inclusive starting byte offset
 * @param high exclusive ending byte offset
 * @return true when cached bytes span the full requested range
 */
[[nodiscard]] static bool covers(const Scan* scan, u64 low, u64 high) {
    return scan->len > 0U && scan->base <= low && high <= scan->base + scan->len;
}

/**
 * ensure the cached read window covers a margin around position.
 *
 * @param scan scanner state updated in place on cache miss or sticky error
 * @param position target byte offset
 * @return true when the window is valid around position
 */
[[nodiscard]] static bool load(Scan* scan, u64 position) {
    if (scan->status != STATUS_OK) {
        return false;
    }
    u64 low = 0U;
    if (position > SCAN_MARGIN) {
        low = position - SCAN_MARGIN;
    }
    const u64 high = min_u64(scan->total, position + SCAN_MARGIN);
    if (covers(scan, low, high)) {
        return true;
    }
    const u64 half = SCAN_WINDOW / 2U;
    u64 base = 0U;
    if (position > half) {
        base = position - half;
    }
    const u64 length = min_u64(SCAN_WINDOW, scan->total - base);
    const ExecStatus status = buffer_read(scan->buf, base, length, scan->win);
    if (status != STATUS_OK) {
        scan->status = status;
        return false;
    }
    scan->base = base;
    scan->len = length;
    return true;
}

/**
 * return a slice covering all bytes currently loaded in the scanner window.
 *
 * @param scan scanner state to inspect
 * @return byte slice over cached window contents
 */
[[nodiscard]] static ByteSlice window(const Scan* scan) {
    return slice_from_parts(scan->win, scan->len);
}

/**
 * read one byte at a buffer offset through the scanner cache.
 *
 * @param scan non-null scanner state
 * @param position byte offset to read
 * @param out_byte non-null output receiving the byte value
 * @return true when a byte was read, false at EOF or on sticky error
 */
[[nodiscard]] bool scan_byte(Scan* scan, u64 position, u8* out_byte) {
    if (position >= scan->total || !load(scan, position)) {
        return false;
    }
    *out_byte = scan->win[position - scan->base];
    return true;
}

/**
 * decode the grapheme unit starting at a byte offset.
 *
 * @param scan non-null scanner state
 * @param position byte offset where the unit starts
 * @param out_unit non-null output receiving the decoded unit
 * @return true when a unit was decoded, false at EOF or on sticky error
 */
[[nodiscard]] bool scan_unit_at(Scan* scan, u64 position, ScanUnit* out_unit) {
    if (position >= scan->total || !load(scan, position)) {
        return false;
    }
    const ByteSlice bytes = window(scan);
    const u64 relative = position - scan->base;
    const u64 next = grapheme_next_break(bytes, relative);
    TextToken token = { 0 };
    [[maybe_unused]] const bool decoded = utf8_decode_next(bytes, relative, &token);
    assert(decoded);
    u32 codepoint = token.codepoint;
    if (token.is_raw_byte) {
        codepoint = token.raw_byte;
    }
    *out_unit = (ScanUnit){
        .start = position,
        .end = scan->base + next,
        .cp = codepoint,
        .is_raw = token.is_raw_byte,
    };
    return true;
}

/**
 * decode the grapheme unit ending at a byte offset.
 *
 * @param scan non-null scanner state
 * @param position byte offset immediately after the unit
 * @param out_unit non-null output receiving the decoded unit
 * @return true when a unit was decoded, false at offset zero or on sticky error
 */
[[nodiscard]] bool scan_unit_before(Scan* scan, u64 position, ScanUnit* out_unit) {
    if (position == 0U || position > scan->total) {
        return false;
    }
    if (!load(scan, position - 1U)) {
        return false;
    }
    const ByteSlice bytes = window(scan);
    const u64 relative = position - scan->base;
    const u64 prev = grapheme_prev_break(bytes, relative);
    TextToken token = { 0 };
    [[maybe_unused]] const bool decoded = utf8_decode_next(bytes, prev, &token);
    assert(decoded);
    u32 codepoint = token.codepoint;
    if (token.is_raw_byte) {
        codepoint = token.raw_byte;
    }
    *out_unit = (ScanUnit){
        .start = scan->base + prev,
        .end = position,
        .cp = codepoint,
        .is_raw = token.is_raw_byte,
    };
    return true;
}

/**
 * return a byte slice viewing the bytes of a unit inside the active window.
 *
 * @param scan non-null scanner state holding the unit bytes
 * @param unit previously decoded unit within the active window
 * @return slice over the unit bytes
 */
[[nodiscard]] ByteSlice scan_unit_bytes(const Scan* scan, ScanUnit unit) {
    assert(unit.start >= scan->base && unit.end <= scan->base + scan->len);
    return slice_sub(window(scan), unit.start - scan->base, unit.end - scan->base);
}

/**
 * snap a byte offset downward to a grapheme cluster boundary.
 *
 * @param scan non-null scanner state
 * @param position byte offset to snap, clamped to buffer length
 * @return snapped grapheme boundary offset
 */
[[nodiscard]] u64 scan_snap(Scan* scan, u64 position) {
    const u64 clamped = min_u64(position, scan->total);
    if (clamped == 0U || clamped == scan->total) {
        return clamped;
    }
    if (!load(scan, clamped)) {
        return clamped;
    }
    return scan->base + grapheme_snap_boundary_floor(window(scan), clamped - scan->base);
}

/**
 * advance from a byte offset to the end of the next grapheme unit.
 *
 * @param scan non-null scanner state
 * @param position starting byte offset
 * @return next grapheme boundary, or position when at EOF or on error
 */
[[nodiscard]] u64 scan_next_boundary(Scan* scan, u64 position) {
    ScanUnit unit = { 0 };
    if (scan_unit_at(scan, position, &unit)) {
        return unit.end;
    }
    return position;
}

/**
 * step backward from a byte offset to the start of the previous grapheme unit.
 *
 * @param scan non-null scanner state
 * @param position starting byte offset
 * @return previous grapheme boundary, or position when at zero or on error
 */
[[nodiscard]] u64 scan_prev_boundary(Scan* scan, u64 position) {
    ScanUnit unit = { 0 };
    if (scan_unit_before(scan, position, &unit)) {
        return unit.start;
    }
    return position;
}

/**
 * test whether a scanned unit represents a line terminator codepoint.
 *
 * @param unit decoded grapheme unit
 * @return true when unit is an EOL codepoint
 */
[[nodiscard]] bool scan_unit_is_eol(ScanUnit unit) {
    if (unit.is_raw) {
        return false;
    }
    switch (unit.cp) {
    case 0x0AU:
    case 0x0BU:
    case 0x0CU:
    case 0x0DU:
    case 0x85U:
    case 0x2028U:
    case 0x2029U:
        return true;
    default:
        return false;
    }
}

/**
 * populate byte offsets for a zero-based line index.
 *
 * @param scan non-null scanner state
 * @param line zero-based line index
 * @param out_line non-null output receiving start, content_end, and end offsets
 */
void scan_line_at(Scan* scan, u64 line, ScanLine* out_line) {
    u64 start = 0U;
    u64 end_excl_lf = 0U;
    const ExecStatus status = buffer_line_range(scan->buf, line, &start, &end_excl_lf);
    if (status != STATUS_OK) {
        scan->status = status;
        *out_line = (ScanLine){
            .start = scan->total,
            .content_end = scan->total,
            .end = scan->total,
        };
        return;
    }
    const bool has_lf = end_excl_lf < scan->total;
    u64 content_end = end_excl_lf;
    u8 byte = 0U;
    if (has_lf && content_end > start) {
        if (scan_byte(scan, content_end - 1U, &byte) && byte == '\r') {
            content_end -= 1U;
        }
    }
    u64 end = end_excl_lf;
    if (has_lf) {
        end = end_excl_lf + 1U;
    }
    *out_line = (ScanLine){
        .start = start,
        .content_end = content_end,
        .end = end,
    };
}

/**
 * resolve the zero-based line index containing a byte offset.
 *
 * @param scan non-null scanner state
 * @param position byte offset clamped to buffer length
 * @return zero-based line index, or zero on sticky error
 */
[[nodiscard]] u64 scan_line_of(Scan* scan, u64 position) {
    u64 line = 0U;
    u64 line_start = 0U;
    const ExecStatus status =
        buffer_byte_to_line(scan->buf, min_u64(position, scan->total), &line, &line_start);
    if (status != STATUS_OK) {
        scan->status = status;
        return 0U;
    }
    return line;
}

/**
 * return the start byte offset of a line, or total buffer bytes past the end.
 *
 * @param scan non-null scanner state
 * @param line zero-based line index
 * @return line start offset or buffer total byte length
 */
[[nodiscard]] u64 scan_line_start_or_total(Scan* scan, u64 line) {
    if (line >= buffer_line_count(scan->buf)) {
        return scan->total;
    }
    u64 start = 0U;
    const ExecStatus status = buffer_line_start(scan->buf, line, &start);
    if (status != STATUS_OK) {
        scan->status = status;
        return scan->total;
    }
    return start;
}

/**
 * return the index of the final line in the scanned buffer.
 *
 * @param scan non-null scanner state
 * @return zero-based last line index
 */
[[nodiscard]] u64 scan_last_line(Scan* scan) {
    return buffer_line_count(scan->buf) - 1U;
}

/**
 * return the start byte offset of the block cursor implied by a selection.
 *
 * @param scan non-null scanner state
 * @param selection selection range to inspect
 * @return block cursor byte offset
 */
[[nodiscard]] u64 scan_cursor(Scan* scan, Selection selection) {
    if (selection.head > selection.anchor) {
        return scan_prev_boundary(scan, selection.head);
    }
    return selection.head;
}

/**
 * construct a single-grapheme forward selection starting at cursor.
 *
 * @param scan non-null scanner state
 * @param cursor starting byte offset of the cell
 * @return selection spanning one grapheme cell
 */
[[nodiscard]] Selection scan_cell(Scan* scan, u64 cursor) {
    return (Selection){ .anchor = cursor, .head = scan_next_boundary(scan, cursor) };
}

/**
 * return the start byte offset of the anchor cell when extending a selection.
 *
 * @param scan non-null scanner state
 * @param selection selection range being extended
 * @return anchor cell byte offset
 */
[[nodiscard]] u64 scan_extend_anchor(Scan* scan, Selection selection) {
    if (selection.anchor > selection.head) {
        return scan_prev_boundary(scan, selection.anchor);
    }
    return selection.anchor;
}

/**
 * construct an extended selection covering both anchor_cell and cursor.
 *
 * @param scan non-null scanner state
 * @param anchor_cell start byte offset of the fixed anchor grapheme
 * @param cursor start byte offset of the target cursor grapheme
 * @return forward or backward selection covering both cells
 */
[[nodiscard]] Selection scan_place(Scan* scan, u64 anchor_cell, u64 cursor) {
    if (anchor_cell <= cursor) {
        return (Selection){ .anchor = anchor_cell, .head = scan_next_boundary(scan, cursor) };
    }
    return (Selection){ .anchor = scan_next_boundary(scan, anchor_cell), .head = cursor };
}

/**
 * compute the display column width of a scanned unit.
 *
 * @param scan non-null scanner state containing unit bytes
 * @param unit decoded grapheme unit
 * @param column current display column for tab stop alignment
 * @param tabstop positive spaces per tab stop
 * @param mode terminal width measurement mode
 * @return display column width in cells
 */
[[nodiscard]] u64 scan_unit_width(
    const Scan* scan,
    ScanUnit unit,
    u64 column,
    u32 tabstop,
    WidthMode mode
) {
    assert(tabstop >= 1U);
    if (unit.is_raw) {
        return 4U;
    }
    if (unit.cp == '\t') {
        return tabstop - (column % tabstop);
    }
    const bool is_c1 = unit.cp >= 0x7FU && unit.cp <= 0x9FU;
    if (unit.cp < 0x20U || is_c1) {
        return 1U;
    }
    return grapheme_width(scan_unit_bytes(scan, unit), mode);
}

/**
 * compute the display column of a position relative to a line start.
 *
 * @param scan non-null scanner state
 * @param tabstop positive spaces per tab stop
 * @param mode terminal width measurement mode
 * @param line_start byte offset where the line begins
 * @param position target byte offset on the line
 * @return accumulated display column width
 */
[[nodiscard]] u64 scan_column_of(
    Scan* scan,
    u32 tabstop,
    WidthMode mode,
    u64 line_start,
    u64 position
) {
    u64 column = 0U;
    u64 walk = line_start;
    ScanUnit unit = { 0 };
    while (walk < position && scan_unit_at(scan, walk, &unit)) {
        column += scan_unit_width(scan, unit, column, tabstop, mode);
        walk = unit.end;
    }
    return column;
}
