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
 * applies a cursor or selection motion across all active selections, extending
 * existing selections when in select mode and keeping goal columns aligned.
 *
 * @param ed active edit context, must not be null.
 * @param kind motion kind to perform.
 * @param count repeat count; zero is treated as one.
 * @param target optional target byte slice for character search motions.
 * @return success on completion, or a motion or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_motion(EditCtx* ed, MotionKind kind, uint32_t count, ByteSlice target);

/**
 * moves each selection cursor up or down by wrapped visual display rows and
 * resets goal columns after normalization.
 *
 * @param ed active edit context, must not be null.
 * @param down true to move down, false to move up.
 * @param count number of visual rows to move; zero is treated as one.
 * @return success on completion, or a buffer or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_visual_rows(EditCtx* ed, bool down, uint32_t count);

/**
 * selects the entire contents of the focused buffer and resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_select_all(EditCtx* ed);

/**
 * collapses every selection in the focused view to its single cursor cell and
 * resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_collapse(EditCtx* ed);

/**
 * discards all secondary selections, keeping only the primary selection, and
 * resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_keep_primary(EditCtx* ed);

/**
 * swaps the anchor and head of every active selection without changing covered
 * ranges.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_flip(EditCtx* ed);

/**
 * copies each active selection onto adjacent lines above or below at matching
 * display columns and resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @param down true to copy downward, false to copy upward.
 * @param count number of lines to copy onto; zero is treated as one.
 * @return success on completion, or a selection copy or goal update error.
 */
[[nodiscard]] ExecStatus cmd_copy_lines(EditCtx* ed, bool down, uint32_t count);

/**
 * moves or extends selections to the matching delimiter for each cursor and
 * resets goal columns.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a bracket search or goal update error.
 */
[[nodiscard]] ExecStatus cmd_match_bracket(EditCtx* ed);

/**
 * selects an inner or outer text object around each active cursor and resets
 * goal columns, or reports an unknown object message in the workspace.
 *
 * @param ed active edit context, must not be null.
 * @param key unicode scalar identifying the text object.
 * @param around true for around selection, false for inner selection.
 * @param count nesting count; zero is treated as one.
 * @return success on completion or unknown key, or an internal selection error.
 */
[[nodiscard]] ExecStatus cmd_textobj(EditCtx* ed, uint32_t key, bool around, uint32_t count);

/**
 * wraps every active selection with the delimiter pair corresponding to key
 * and updates selections and layout state.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar selecting the pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_add(EditCtx* ed, uint32_t key);

/**
 * removes the nearest enclosing delimiter pair matching key around every
 * active selection.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar identifying the pair to remove.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_delete(EditCtx* ed, uint32_t key);

/**
 * replaces the nearest enclosing delimiter pair matching the source key with
 * the pair matching the target key around every active selection.
 *
 * @param ed active edit context, must not be null and must not have an open edit group.
 * @param from_key ASCII delimiter scalar of the existing pair.
 * @param to_key ASCII delimiter scalar of the replacement pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_replace(EditCtx* ed, uint32_t from_key, uint32_t to_key);

/**
 * yanks all active selections into the active register, deletes their text
 * inside one undo group, and collapses selections to cursor cells.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_delete(EditCtx* ed);

/**
 * yanks all active selections into the active register, deletes their text
 * inside an open edit group, and resumes insert mode.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_change(EditCtx* ed);

/**
 * copies all active selections into the active register, emitting an OSC 52
 * clipboard sequence when targeting the clipboard register, and posts a status
 * message.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] ExecStatus cmd_yank(EditCtx* ed);

/**
 * pastes values from the active register before or after each selection,
 * placing linewise entries on whole lines, inside one undo group.
 *
 * @param ed active edit context, must not be null.
 * @param after true to paste after each selection, false to paste before.
 * @param frame frame scratch arena for paste planning arrays, must not be null.
 * @return success on completion or empty register notice, or an edit error.
 */
[[nodiscard]] ExecStatus cmd_paste(EditCtx* ed, bool after, Arena* frame);

/**
 * replaces every non-EOL grapheme inside each active selection with the given
 * replacement text while preserving existing line endings.
 *
 * @param ed active edit context, must not be null.
 * @param replacement UTF-8 replacement bytes for each character.
 * @param frame frame scratch arena for replacement slice pointers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_replace(EditCtx* ed, ByteSlice replacement, Arena* frame);

/**
 * indents or dedents every unique line touched by the active selections by the
 * configured indentation width inside one undo group.
 *
 * @param ed active edit context, must not be null.
 * @param dedent true to remove indentation, false to add indentation.
 * @param count number of indentation steps; zero is treated as one.
 * @param frame frame scratch arena for indentation buffers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_indent(EditCtx* ed, bool dedent, uint32_t count, Arena* frame);

/**
 * walks backward or forward through the focused buffer's undo tree and updates
 * view selections, layout caches, and scroll anchors.
 *
 * @param ed active edit context, must not be null.
 * @param redo true to redo forward, false to undo backward.
 * @param count number of history steps; zero is treated as one.
 * @return success on completion, or an undo tree or remap error.
 */
[[nodiscard]] ExecStatus cmd_history(EditCtx* ed, bool redo, uint32_t count);
