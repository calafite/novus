#pragma once

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/width.h"

#include <stdint.h>

typedef enum : uint8_t {
    MOTION_LEFT = 0,
    MOTION_RIGHT,
    MOTION_UP,
    MOTION_DOWN,
    MOTION_WORD_NEXT_START,
    MOTION_WORD_NEXT_END,
    MOTION_WORD_PREV_START,
    MOTION_LONG_WORD_NEXT_START,
    MOTION_LONG_WORD_NEXT_END,
    MOTION_LONG_WORD_PREV_START,
    MOTION_FIND_NEXT,
    MOTION_TILL_NEXT,
    MOTION_FIND_PREV,
    MOTION_TILL_PREV,
    MOTION_SELECT_LINE,
    MOTION_GOTO_LINE,
    MOTION_GOTO_LAST_LINE,
    MOTION_GOTO_LINE_START,
    MOTION_GOTO_LINE_END,
    MOTION_GOTO_FIRST_NONBLANK,
} MotionKind;

typedef struct {
    const Buffer* buf;
    uint32_t tabstop;
    WidthMode width_mode;
} MotionCtx;

typedef struct {
    MotionKind kind;
    uint32_t count;
    bool extend;
    ByteSlice target;
} MotionSpec;

constexpr uint32_t GOAL_COL_NONE = UINT32_MAX;

/*
 * Goal display columns for MOTION_UP / MOTION_DOWN, one uint32_t per selection, index-aligned
 * with the set. motion_apply keeps them aligned across sorting and merging. Any other code that
 * rewrites the set (edits, geometry ops, text objects, surround) must call goal_cols_reset.
 */
typedef struct {
    HeapBuf cols;
} GoalCols;

void goal_cols_init(GoalCols* goals);
void goal_cols_destroy(GoalCols* goals);
[[nodiscard]] ExecStatus goal_cols_reset(GoalCols* goals, uint64_t count);
uint32_t goal_cols_get(const GoalCols* goals, uint64_t index);

/*
 * Applies the motion to every selection and normalizes. Positions are snapped to grapheme
 * boundaries first. Normal mode (extend false) replaces each selection per Helix; extend keeps
 * the anchor cell and moves the head. A selection whose motion fails (no match for f/t/F/T, a
 * buffer edge) is left as it was. count must be at least 1; for MOTION_GOTO_LINE it is the
 * 1-based line number. target is one grapheme for the find/till kinds and is ignored otherwise.
 *
 * Costs per selection: h/l/w/b/e are proportional to the traversed text, f/t/F/T scan the
 * current line, j/k scan the source and destination lines to convert display columns (tabs
 * advance to the next multiple of tabstop, invalid bytes count 4, other control characters 1).
 * Vertical motions land on the grapheme containing the goal column, clamped to the last
 * grapheme of the line (the terminator cell for an empty line).
 */
[[nodiscard]] ExecStatus motion_apply(
    const MotionCtx* ctx,
    SelectionSet* set,
    GoalCols* goals,
    MotionSpec spec
);
