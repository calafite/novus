/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-10
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "selection/motion.h"

#include <stdint.h>

/**
 * identifies how insert mode was entered so selections align to the intended
 * insertion anchor.
 */
typedef enum : uint8_t {
    INSERT_AT_START = 0,
    INSERT_AT_END,
    INSERT_LINE_START,
    INSERT_LINE_END,
    INSERT_OPEN_BELOW,
    INSERT_OPEN_ABOVE,
} InsertEntry;

/**
 * enters insert mode from normal or select mode, opens an undo edit group, and
 * aligns every active selection according to the entry mode. entering at the
 * start of existing selections preserves backward ranges so typed text stays
 * before the selected region; every other entry mode produces point cursors.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param entry how insert mode is being entered.
 * @param frame frame scratch arena used for line opening allocations, must not be null.
 * @return success on completion, or an edit group, scan, or allocation error.
 */
[[nodiscard]] ExecStatus ins_enter(EditCtx* ed, InsertEntry entry, Arena* frame);

/**
 * switches back to insert mode while an undo edit group is already open,
 * typically after a change command removed selected text.
 *
 * @param ed active edit context, must not be null with an open edit group.
 */
void ins_resume(EditCtx* ed);

/**
 * inserts raw text at every active insert cursor, opening an edit group on
 * demand when none is currently open.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param text UTF-8 bytes to insert before each cursor.
 * @return success on completion, or an edit group or sweep error.
 */
[[nodiscard]] ExecStatus ins_text(EditCtx* ed, ByteSlice text);

/**
 * inserts a literal tab or spaces up to the next tabstop across every active
 * cursor according to buffer indentation options.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param frame frame scratch arena for computed space slices, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus ins_tab(EditCtx* ed, Arena* frame);

/**
 * deletes one grapheme cluster before or after every active cursor, or deletes
 * both delimiters when backspacing directly between a matching automatic pair.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param backward true to delete before each cursor, false to delete forward.
 * @return success on completion, or a scan, selection, or edit sweep error.
 */
[[nodiscard]] ExecStatus ins_delete(EditCtx* ed, bool backward);

/**
 * commits any open insert edit group and moves every insert cursor using the
 * requested motion while keeping point cursors.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @param kind motion kind to execute.
 * @return success on completion, or a commit, motion, or selection error.
 */
[[nodiscard]] ExecStatus ins_move(EditCtx* ed, MotionKind kind);

/**
 * leaves insert mode, converts empty point cursors back into single-cell
 * normal selections, closes completion popups, commits the open edit group, and
 * resets goal columns.
 *
 * @param ed active edit context in insert mode, must not be null.
 * @return success on completion, or a scan, normalization, or commit error.
 */
[[nodiscard]] ExecStatus ins_escape(EditCtx* ed);

/**
 * commits the active buffer slot edit group if one is open.
 *
 * @param ed active edit context, must not be null.
 * @return success when already closed or committed, or an undo commit error.
 */
[[nodiscard]] ExecStatus ins_commit(EditCtx* ed);
