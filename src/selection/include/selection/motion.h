/*
 * author: Walter Linhares
 * created: 2026-10-08
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"
#include "text/width.h"

typedef enum : u8 {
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
    u32 tabstop;
    WidthMode width_mode;
} MotionCtx;

typedef struct {
    MotionKind kind;
    u32 count;
    bool extend;
    ByteSlice target;
} MotionSpec;

constexpr u32 GOAL_COL_NONE = UINT32_MAX;

typedef struct {
    Allocator allocator;
    ByteBuffer* cols;
} GoalCols;

/**
 * initialize an empty goal-column array bound to allocator.
 *
 * @param goals non-null goal column store to initialize
 * @param allocator valid allocator owning goal column storage
 */
void goal_cols_init(GoalCols* goals, Allocator allocator);

/**
 * release memory owned by a goal-column array.
 *
 * @param goals non-null goal column store to destroy
 */
void goal_cols_destroy(GoalCols* goals);

/**
 * resize and clear goal columns to GOAL_COL_NONE for count selections.
 *
 * @param goals non-null goal column store to reset
 * @param count number of selection slots to prepare
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus goal_cols_reset(GoalCols* goals, u64 count);

/**
 * read the stored goal display column for one selection index.
 *
 * returns GOAL_COL_NONE when index is outside the allocated range.
 *
 * @param goals non-null goal column store to inspect
 * @param index zero-based selection index
 * @return saved display column or GOAL_COL_NONE
 */
[[nodiscard]] u32 goal_cols_get(const GoalCols* goals, u64 index);

/**
 * apply a motion to every selection in a set and re-normalize.
 *
 * snaps positions to grapheme boundaries before moving. when goals is non-null, goal display
 * columns remain index-aligned across sorting and merging for vertical motions.
 *
 * @param context non-null motion context holding buffer, tabstop, and width mode
 * @param set non-null selection set updated in place
 * @param goals optional goal column store synchronized with set
 * @param spec motion kind, repeat count, extension mode, and find target
 * @return execution status; STATUS_OK on success or read/allocation failure
 */
[[nodiscard]] ExecStatus motion_apply(
    const MotionCtx* context,
    SelectionSet* set,
    GoalCols* goals,
    MotionSpec spec
);
