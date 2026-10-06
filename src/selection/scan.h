#pragma once

#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/width.h"

#include <stdint.h>

constexpr uint64_t SCAN_WINDOW = 8192;
constexpr uint64_t SCAN_MARGIN = 1024;

typedef struct {
    uint64_t start;
    uint64_t end;
    uint32_t cp;
    bool is_raw;
} ScanUnit;

typedef struct {
    uint64_t start;
    uint64_t content_end;
    uint64_t end;
} ScanLine;

/*
 * A cached read window over the buffer used for unit-by-unit scanning without a buffer read
 * per step. Failures are sticky: the first read error is stored in status, every later call
 * reports "no unit" and loops terminate naturally; callers check status once at the end.
 * A unit is one grapheme cluster. Clusters longer than SCAN_MARGIN bytes are cut.
 */
typedef struct {
    const Buffer* buf;
    uint64_t total;
    uint64_t base;
    uint64_t len;
    ExecStatus status;
    uint8_t win[SCAN_WINDOW];
} Scan;

void scan_init(Scan* s, const Buffer* buf);

bool scan_byte(Scan* s, uint64_t pos, uint8_t* out);
bool scan_unit_at(Scan* s, uint64_t pos, ScanUnit* out);
bool scan_unit_before(Scan* s, uint64_t pos, ScanUnit* out);
ByteSlice scan_unit_bytes(const Scan* s, ScanUnit unit);
uint64_t scan_snap(Scan* s, uint64_t pos);
uint64_t scan_next_boundary(Scan* s, uint64_t pos);
uint64_t scan_prev_boundary(Scan* s, uint64_t pos);
bool scan_unit_is_eol(ScanUnit unit);

uint64_t scan_unit_width(
    const Scan* s,
    ScanUnit unit,
    uint64_t col,
    uint32_t tabstop,
    WidthMode mode
);
uint64_t scan_column_of(
    Scan* s,
    uint32_t tabstop,
    WidthMode mode,
    uint64_t line_start,
    uint64_t pos
);

void scan_line_at(Scan* s, uint64_t line, ScanLine* out);
uint64_t scan_line_of(Scan* s, uint64_t pos);
uint64_t scan_line_start_or_total(Scan* s, uint64_t line);
uint64_t scan_last_line(Scan* s);

uint64_t scan_cursor(Scan* s, Selection sel);
Selection scan_cell(Scan* s, uint64_t cursor);
uint64_t scan_extend_anchor(Scan* s, Selection sel);
/*
 * Helix put_cursor with extension: the anchor cell stays, the result covers it and the cursor
 * cell, forward when anchor_cell <= cursor, otherwise backward including the anchor cell.
 */
Selection scan_place(Scan* s, uint64_t anchor_cell, uint64_t cursor);
