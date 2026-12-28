/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/githead.h"
#include "ui/icons.h"
#include "ui/theme.h"

typedef enum : u8 {
    STATUS_MODE_NORMAL = 0,
    STATUS_MODE_INSERT,
    STATUS_MODE_SELECT,
    STATUS_MODE_COMMAND,
} StatusMode;

typedef enum : u32 {
    STATUS_SEG_CLOCK = 1U << 0,
    STATUS_SEG_PERCENT = 1U << 1,
    STATUS_SEG_SYMBOL = 1U << 2,
    STATUS_SEG_LANG = 1U << 3,
    STATUS_SEG_SEL = 1U << 4,
    STATUS_SEG_GIT = 1U << 5,
    STATUS_SEG_DIAG = 1U << 6,
    STATUS_SEG_PATH = 1U << 7,
    STATUS_SEG_ENCODING = 1U << 8,
} StatusSeg;

constexpr u32 STATUS_SEG_COUNT = 9U;

typedef struct {
    ByteSlice path;
    ByteSlice symbol;
    ByteSlice language;
    ByteSlice encoding;
    IconId language_icon;
    IconId file_icon;
    bool dirty;
} StatusDocument;

typedef struct {
    u64 selections;
    u32 percent;
    u64 line;
    u64 column;
} StatusCursor;

typedef struct {
    u64 errors;
    u64 warnings;
} StatusDiagnostics;

typedef struct {
    StatusMode mode;
    bool focused;
    GitHead git;
    i32 clock_minute;
    ByteSlice extra;
    bool extra_error;
} StatusMeta;

/**
 * holds resolved status row data ready for powerline planning and drawing.
 *
 * mode and line:col always appear. optional segments drop from least to most
 * important according to StatusSeg bit order as the row narrows.
 */
typedef struct {
    StatusMeta meta;
    StatusDocument doc;
    StatusCursor cursor;
    StatusDiagnostics diag;
} StatusInfo;

/**
 * groups the target coordinates, data, theme, and rendering flags for statusline_draw.
 */
typedef struct {
    u16 row;
    u16 column;
    u16 cols;
    const StatusInfo* info;
    const Theme* theme;
    bool nerd;
    WidthMode width_mode;
} StatusDrawRequest;

/**
 * reports cell spans of clickable segments relative to the status row origin.
 */
typedef struct {
    u16 diag_x;
    u16 diag_w;
} StatusSpans;

/**
 * computes the bitmask of optional StatusSeg segments fitting within cols cells.
 *
 * @param info non-null resolved status metadata.
 * @param cols available row width in terminal cells.
 * @param nerd true when Nerd Font glyphs are enabled.
 * @param width_mode terminal grapheme width policy.
 * @return bitmask of StatusSeg values to draw.
 */
[[nodiscard]] u32 statusline_plan(
    const StatusInfo* info,
    u32 cols,
    bool nerd,
    WidthMode width_mode
);

/**
 * draws one powerline status row into grid and reports clickable spans.
 *
 * @param grid non-null target cell grid.
 * @param request row position, width, data, theme, and display options.
 * @param out_spans non-null output receiving clickable segment spans.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus statusline_draw(
    CellGrid* grid,
    StatusDrawRequest request,
    StatusSpans* out_spans
);
