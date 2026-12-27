/*
 * author: Walter Linhares
 * created: 2026-10-06
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/width.h"

constexpr u64 SCAN_WINDOW = 8192;
constexpr u64 SCAN_MARGIN = 1024;

typedef struct {
    u64 start;
    u64 end;
    u32 cp;
    bool is_raw;
} ScanUnit;

typedef struct {
    u64 start;
    u64 content_end;
    u64 end;
} ScanLine;

typedef struct {
    const Buffer* buf;
    u64 total;
    u64 base;
    u64 len;
    ExecStatus status;
    u8 win[SCAN_WINDOW];
} Scan;

/**
 * initialize a cached read-window scanner over a buffer.
 *
 * read errors are sticky in status; loops stop naturally and callers inspect status once.
 *
 * @param scan non-null scanner state to initialize
 * @param buffer non-null buffer to read from
 */
void scan_init(Scan* scan, const Buffer* buffer);

/**
 * read one byte at a buffer offset through the scanner cache.
 *
 * @param scan non-null scanner state
 * @param position byte offset to read
 * @param out_byte non-null output receiving the byte value
 * @return true when a byte was read, false at EOF or on sticky error
 */
[[nodiscard]] bool scan_byte(Scan* scan, u64 position, u8* out_byte);

/**
 * decode the grapheme unit starting at a byte offset.
 *
 * @param scan non-null scanner state
 * @param position byte offset where the unit starts
 * @param out_unit non-null output receiving the decoded unit
 * @return true when a unit was decoded, false at EOF or on sticky error
 */
[[nodiscard]] bool scan_unit_at(Scan* scan, u64 position, ScanUnit* out_unit);

/**
 * decode the grapheme unit ending at a byte offset.
 *
 * @param scan non-null scanner state
 * @param position byte offset immediately after the unit
 * @param out_unit non-null output receiving the decoded unit
 * @return true when a unit was decoded, false at offset zero or on sticky error
 */
[[nodiscard]] bool scan_unit_before(Scan* scan, u64 position, ScanUnit* out_unit);

/**
 * return a byte slice viewing the bytes of a unit inside the active window.
 *
 * @param scan non-null scanner state holding the unit bytes
 * @param unit previously decoded unit within the active window
 * @return slice over the unit bytes
 */
[[nodiscard]] ByteSlice scan_unit_bytes(const Scan* scan, ScanUnit unit);

/**
 * snap a byte offset downward to a grapheme cluster boundary.
 *
 * @param scan non-null scanner state
 * @param position byte offset to snap, clamped to buffer length
 * @return snapped grapheme boundary offset
 */
[[nodiscard]] u64 scan_snap(Scan* scan, u64 position);

/**
 * advance from a byte offset to the end of the next grapheme unit.
 *
 * @param scan non-null scanner state
 * @param position starting byte offset
 * @return next grapheme boundary, or position when at EOF or on error
 */
[[nodiscard]] u64 scan_next_boundary(Scan* scan, u64 position);

/**
 * step backward from a byte offset to the start of the previous grapheme unit.
 *
 * @param scan non-null scanner state
 * @param position starting byte offset
 * @return previous grapheme boundary, or position when at zero or on error
 */
[[nodiscard]] u64 scan_prev_boundary(Scan* scan, u64 position);

/**
 * test whether a scanned unit represents a line terminator codepoint.
 *
 * @param unit decoded grapheme unit
 * @return true when unit is an EOL codepoint
 */
[[nodiscard]] bool scan_unit_is_eol(ScanUnit unit);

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
);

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
);

/**
 * populate byte offsets for a zero-based line index.
 *
 * @param scan non-null scanner state
 * @param line zero-based line index
 * @param out_line non-null output receiving start, content_end, and end offsets
 */
void scan_line_at(Scan* scan, u64 line, ScanLine* out_line);

/**
 * resolve the zero-based line index containing a byte offset.
 *
 * @param scan non-null scanner state
 * @param position byte offset clamped to buffer length
 * @return zero-based line index, or zero on sticky error
 */
[[nodiscard]] u64 scan_line_of(Scan* scan, u64 position);

/**
 * return the start byte offset of a line, or total buffer bytes past the end.
 *
 * @param scan non-null scanner state
 * @param line zero-based line index
 * @return line start offset or buffer total byte length
 */
[[nodiscard]] u64 scan_line_start_or_total(Scan* scan, u64 line);

/**
 * return the index of the final line in the scanned buffer.
 *
 * @param scan non-null scanner state
 * @return zero-based last line index
 */
[[nodiscard]] u64 scan_last_line(Scan* scan);

/**
 * return the start byte offset of the block cursor implied by a selection.
 *
 * @param scan non-null scanner state
 * @param selection selection range to inspect
 * @return block cursor byte offset
 */
[[nodiscard]] u64 scan_cursor(Scan* scan, Selection selection);

/**
 * construct a single-grapheme forward selection starting at cursor.
 *
 * @param scan non-null scanner state
 * @param cursor starting byte offset of the cell
 * @return selection spanning one grapheme cell
 */
[[nodiscard]] Selection scan_cell(Scan* scan, u64 cursor);

/**
 * return the start byte offset of the anchor cell when extending a selection.
 *
 * @param scan non-null scanner state
 * @param selection selection range being extended
 * @return anchor cell byte offset
 */
[[nodiscard]] u64 scan_extend_anchor(Scan* scan, Selection selection);

/**
 * construct an extended selection covering both anchor_cell and cursor.
 *
 * @param scan non-null scanner state
 * @param anchor_cell start byte offset of the fixed anchor grapheme
 * @param cursor start byte offset of the target cursor grapheme
 * @return forward or backward selection covering both cells
 */
[[nodiscard]] Selection scan_place(Scan* scan, u64 anchor_cell, u64 cursor);
