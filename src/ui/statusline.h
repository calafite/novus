#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/theme.h"
#include "term/grid.h"
#include "text/width.h"
#include "ui/githead.h"
#include "ui/icons.h"

#include <stdint.h>

typedef enum : uint8_t {
    STATUS_MODE_NORMAL = 0,
    STATUS_MODE_INSERT,
    STATUS_MODE_SELECT,
    STATUS_MODE_COMMAND,
} StatusMode;

typedef enum : uint32_t {
    STATUS_SEG_SYMBOL = 1U << 0,
    STATUS_SEG_PATH = 1U << 1,
    STATUS_SEG_GIT = 1U << 2,
    STATUS_SEG_LANG = 1U << 3,
    STATUS_SEG_DIAG = 1U << 4,
    STATUS_SEG_SEL = 1U << 5,
    STATUS_SEG_PERCENT = 1U << 6,
    STATUS_SEG_CLOCK = 1U << 7,
} StatusSeg;

constexpr uint32_t STATUS_SEG_COUNT = 8;

/*
 * Everything the powerline status row shows, already resolved by the caller. The mode block and
 * the line:col block are always drawn. The other segments are dropped from the middle outward
 * while the row is too narrow, in the order of StatusSeg: the breadcrumb symbol, the breadcrumb
 * path, the git branch, the language, the diagnostics, the selection count, the scroll percent
 * and the clock. extra is the message and pending-state text; it takes the room that is left,
 * at most half the row, and is dropped only after every segment above.
 */
typedef struct {
    StatusMode mode;
    bool focused;
    GitHead git;
    uint64_t errors;
    uint64_t warnings;
    ByteSlice path;
    ByteSlice symbol;
    ByteSlice language;
    IconId language_icon;
    IconId file_icon;
    uint64_t selections;
    uint32_t percent;
    uint64_t line;
    uint64_t col;
    int32_t clock_minute;
    ByteSlice extra;
    bool extra_error;
    bool dirty;
} StatusInfo;

[[nodiscard]] uint32_t statusline_plan(
    const StatusInfo* info,
    uint32_t cols,
    bool nerd,
    WidthMode width_mode
);

[[nodiscard]] ExecStatus statusline_draw(
    CellGrid* grid,
    uint16_t row,
    uint16_t x,
    uint16_t cols,
    const StatusInfo* info,
    const Theme* theme,
    bool nerd,
    WidthMode width_mode
);
