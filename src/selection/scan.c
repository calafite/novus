#include "selection/scan.h"

#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

void scan_init(Scan* s, const Buffer* buf) {
    assert(s != nullptr);
    assert(buf != nullptr);
    s->buf = buf;
    s->total = buffer_total_bytes(buf);
    s->base = 0;
    s->len = 0;
    s->status = STATUS_OK;
}

static bool covers(const Scan* s, uint64_t lo, uint64_t hi) {
    return s->len > 0 && s->base <= lo && hi <= s->base + s->len;
}

static bool load(Scan* s, uint64_t pos) {
    if (s->status != STATUS_OK) {
        return false;
    }
    uint64_t lo = pos > SCAN_MARGIN ? pos - SCAN_MARGIN : 0;
    uint64_t hi = min_u64(s->total, pos + SCAN_MARGIN);
    if (covers(s, lo, hi)) {
        return true;
    }
    uint64_t half = SCAN_WINDOW / 2;
    uint64_t base = pos > half ? pos - half : 0;
    uint64_t len = min_u64(SCAN_WINDOW, s->total - base);
    ExecStatus st = buffer_read(s->buf, base, len, s->win);
    if (st != STATUS_OK) {
        s->status = st;
        return false;
    }
    s->base = base;
    s->len = len;
    return true;
}

static ByteSlice window(const Scan* s) {
    return slice_from_parts(s->win, s->len);
}

bool scan_byte(Scan* s, uint64_t pos, uint8_t* out) {
    if (pos >= s->total || !load(s, pos)) {
        return false;
    }
    *out = s->win[pos - s->base];
    return true;
}

bool scan_unit_at(Scan* s, uint64_t pos, ScanUnit* out) {
    if (pos >= s->total || !load(s, pos)) {
        return false;
    }
    ByteSlice win = window(s);
    uint64_t rel = pos - s->base;
    uint64_t next = grapheme_next_break(win, rel);
    TextToken tok = { 0 };
    bool decoded = utf8_decode_next(win, rel, &tok);
    assert(decoded);
    (void)decoded;
    *out = (ScanUnit){
        .start = pos,
        .end = s->base + next,
        .cp = tok.is_raw_byte ? tok.raw_byte : tok.codepoint,
        .is_raw = tok.is_raw_byte,
    };
    return true;
}

bool scan_unit_before(Scan* s, uint64_t pos, ScanUnit* out) {
    if (pos == 0 || pos > s->total || !load(s, pos - 1)) {
        return false;
    }
    ByteSlice win = window(s);
    uint64_t rel = pos - s->base;
    uint64_t prev = grapheme_prev_break(win, rel);
    TextToken tok = { 0 };
    bool decoded = utf8_decode_next(win, prev, &tok);
    assert(decoded);
    (void)decoded;
    *out = (ScanUnit){
        .start = s->base + prev,
        .end = pos,
        .cp = tok.is_raw_byte ? tok.raw_byte : tok.codepoint,
        .is_raw = tok.is_raw_byte,
    };
    return true;
}

ByteSlice scan_unit_bytes(const Scan* s, ScanUnit unit) {
    assert(unit.start >= s->base && unit.end <= s->base + s->len);
    return slice_sub(window(s), unit.start - s->base, unit.end - s->base);
}

uint64_t scan_snap(Scan* s, uint64_t pos) {
    uint64_t clamped = min_u64(pos, s->total);
    if (clamped == 0 || clamped == s->total) {
        return clamped;
    }
    if (!load(s, clamped)) {
        return clamped;
    }
    return s->base + grapheme_snap_boundary_floor(window(s), clamped - s->base);
}

uint64_t scan_next_boundary(Scan* s, uint64_t pos) {
    ScanUnit unit = { 0 };
    return scan_unit_at(s, pos, &unit) ? unit.end : pos;
}

uint64_t scan_prev_boundary(Scan* s, uint64_t pos) {
    ScanUnit unit = { 0 };
    return scan_unit_before(s, pos, &unit) ? unit.start : pos;
}

bool scan_unit_is_eol(ScanUnit unit) {
    if (unit.is_raw) {
        return false;
    }
    switch (unit.cp) {
    case 0x0A:
    case 0x0B:
    case 0x0C:
    case 0x0D:
    case 0x85:
    case 0x2028:
    case 0x2029:
        return true;
    default:
        return false;
    }
}

void scan_line_at(Scan* s, uint64_t line, ScanLine* out) {
    uint64_t start = 0;
    uint64_t end_excl_lf = 0;
    ExecStatus st = buffer_line_range(s->buf, line, &start, &end_excl_lf);
    if (st != STATUS_OK) {
        s->status = st;
        *out = (ScanLine){ .start = s->total, .content_end = s->total, .end = s->total };
        return;
    }
    bool has_lf = end_excl_lf < s->total;
    uint64_t content_end = end_excl_lf;
    uint8_t byte = 0;
    if (has_lf && content_end > start && scan_byte(s, content_end - 1, &byte) && byte == '\r') {
        content_end -= 1;
    }
    *out = (ScanLine){
        .start = start,
        .content_end = content_end,
        .end = has_lf ? end_excl_lf + 1 : end_excl_lf,
    };
}

uint64_t scan_line_of(Scan* s, uint64_t pos) {
    uint64_t line = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(s->buf, min_u64(pos, s->total), &line, &line_start);
    if (st != STATUS_OK) {
        s->status = st;
        return 0;
    }
    return line;
}

uint64_t scan_line_start_or_total(Scan* s, uint64_t line) {
    if (line >= buffer_line_count(s->buf)) {
        return s->total;
    }
    uint64_t start = 0;
    ExecStatus st = buffer_line_start(s->buf, line, &start);
    if (st != STATUS_OK) {
        s->status = st;
        return s->total;
    }
    return start;
}

uint64_t scan_last_line(Scan* s) {
    return buffer_line_count(s->buf) - 1;
}

uint64_t scan_cursor(Scan* s, Selection sel) {
    if (sel.head > sel.anchor) {
        return scan_prev_boundary(s, sel.head);
    }
    return sel.head;
}

Selection scan_cell(Scan* s, uint64_t cursor) {
    return (Selection){ .anchor = cursor, .head = scan_next_boundary(s, cursor) };
}

uint64_t scan_extend_anchor(Scan* s, Selection sel) {
    if (sel.anchor > sel.head) {
        return scan_prev_boundary(s, sel.anchor);
    }
    return sel.anchor;
}

Selection scan_place(Scan* s, uint64_t anchor_cell, uint64_t cursor) {
    if (anchor_cell <= cursor) {
        return (Selection){ .anchor = anchor_cell, .head = scan_next_boundary(s, cursor) };
    }
    return (Selection){ .anchor = scan_next_boundary(s, anchor_cell), .head = cursor };
}

uint64_t scan_unit_width(
    const Scan* s,
    ScanUnit unit,
    uint64_t col,
    uint32_t tabstop,
    WidthMode mode
) {
    assert(tabstop >= 1);
    if (unit.is_raw) {
        return 4;
    }
    if (unit.cp == '\t') {
        return tabstop - (col % tabstop);
    }
    if (unit.cp < 0x20 || (unit.cp >= 0x7F && unit.cp <= 0x9F)) {
        return 1;
    }
    return grapheme_width(scan_unit_bytes(s, unit), mode);
}

uint64_t scan_column_of(
    Scan* s,
    uint32_t tabstop,
    WidthMode mode,
    uint64_t line_start,
    uint64_t pos
) {
    uint64_t col = 0;
    uint64_t p = line_start;
    ScanUnit unit = { 0 };
    while (p < pos && scan_unit_at(s, p, &unit)) {
        col += scan_unit_width(s, unit, col, tabstop, mode);
        p = unit.end;
    }
    return col;
}
