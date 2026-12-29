/*
 * author: Walter Linhares
 * created: 2026-10-17
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "grammar/parse.h"
#include "selection/motion.h"

/**
 * applies a cursor or selection motion across all active selections, extending
 * existing selections when in select mode and keeping goal columns aligned.
 *
 * @param edit active edit context, must not be null.
 * @param kind motion kind to perform.
 * @param count repeat count; zero is treated as one.
 * @param target optional target byte slice for character search motions.
 * @return success on completion, or a motion or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_motion(EditCtx* edit, MotionKind kind, u32 count, ByteSlice target);

/**
 * moves each selection cursor up or down by wrapped visual display rows and
 * resets goal columns after normalization.
 *
 * @param edit active edit context, must not be null.
 * @param down true to move down, false to move up.
 * @param count number of visual rows to move; zero is treated as one.
 * @return success on completion, or a buffer or selection normalization error.
 */
[[nodiscard]] ExecStatus cmd_visual_rows(EditCtx* edit, bool down, u32 count);

/**
 * selects the entire contents of the focused buffer and resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_select_all(EditCtx* edit);

/**
 * collapses every selection in the focused view to its single cursor cell and
 * resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_collapse(EditCtx* edit);

/**
 * discards all secondary selections, keeping only the primary selection, and
 * resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_keep_primary(EditCtx* edit);

/**
 * swaps the anchor and head of every active selection without changing covered
 * ranges.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection update error.
 */
[[nodiscard]] ExecStatus cmd_flip(EditCtx* edit);

/**
 * copies each active selection onto adjacent lines above or below at matching
 * display columns and resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @param down true to copy downward, false to copy upward.
 * @param count number of lines to copy onto; zero is treated as one.
 * @return success on completion, or a selection copy or goal update error.
 */
[[nodiscard]] ExecStatus cmd_copy_lines(EditCtx* edit, bool down, u32 count);

/**
 * moves or extends selections to the matching delimiter for each cursor and
 * resets goal columns.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a bracket search or goal update error.
 */
[[nodiscard]] ExecStatus cmd_match_bracket(EditCtx* edit);

/**
 * selects an inner or outer text object around each active cursor and resets
 * goal columns, or reports an unknown object message in the workspace.
 *
 * @param edit active edit context, must not be null.
 * @param key unicode scalar identifying the text object.
 * @param around true for around selection, false for inner selection.
 * @param count nesting count; zero is treated as one.
 * @return success on completion or unknown key, or an internal selection error.
 */
[[nodiscard]] ExecStatus cmd_textobj(EditCtx* edit, u32 key, bool around, u32 count);

/**
 * expands the primary selection to its smallest strictly enclosing AST node
 * and records the prior selection on the per-view AST history stack.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion or when no tree or enclosing node exists.
 */
[[nodiscard]] ExecStatus cmd_ast_expand(EditCtx* edit);

/**
 * restores the prior AST selection from the per-view history stack when it
 * matches the current selection, or shrinks to the first named child node.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion or when no tree or child node exists.
 */
[[nodiscard]] ExecStatus cmd_ast_shrink(EditCtx* edit);

/**
 * moves or extends the primary selection to the start of the next or previous
 * AST node matching kind, quietly doing nothing when no tree is active.
 *
 * @param edit active edit context, must not be null.
 * @param kind syntax node category to seek.
 * @param forward true to search forward, false to search backward.
 * @return success on completion or when no matching node exists.
 */
[[nodiscard]] ExecStatus cmd_ast_goto(EditCtx* edit, GrammarObjKind kind, bool forward);

/**
 * wraps every active selection with the delimiter pair corresponding to key
 * and updates selections and layout state.
 *
 * @param edit active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar selecting the pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_add(EditCtx* edit, u32 key);

/**
 * removes the nearest enclosing delimiter pair matching key around every
 * active selection.
 *
 * @param edit active edit context, must not be null and must not have an open edit group.
 * @param key ASCII delimiter scalar identifying the pair to remove.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_delete(EditCtx* edit, u32 key);

/**
 * replaces the nearest enclosing delimiter pair matching the source key with
 * the pair matching the target key around every active selection.
 *
 * @param edit active edit context, must not be null and must not have an open edit group.
 * @param from_key ASCII delimiter scalar of the existing pair.
 * @param to_key ASCII delimiter scalar of the replacement pair.
 * @return success on completion or user error message, or a buffer edit error.
 */
[[nodiscard]] ExecStatus cmd_surround_replace(EditCtx* edit, u32 from_key, u32 to_key);

/**
 * yanks all active selections into the active register, deletes their text
 * inside one undo group, and collapses selections to cursor cells.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_delete(EditCtx* edit);

/**
 * yanks all active selections into the active register, deletes their text
 * inside an open edit group, and resumes insert mode.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a register, edit group, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_change(EditCtx* edit);

/**
 * copies all active selections into the active register, emitting an OSC 52
 * clipboard sequence when targeting the clipboard register, and posts a status
 * message.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] ExecStatus cmd_yank(EditCtx* edit);

/**
 * pastes values from the active register before or after each selection,
 * placing linewise entries on whole lines, inside one undo group.
 *
 * @param edit active edit context, must not be null.
 * @param after true to paste after each selection, false to paste before.
 * @param frame frame scratch arena for paste planning arrays, must not be null.
 * @return success on completion or empty register notice, or an edit error.
 */
[[nodiscard]] ExecStatus cmd_paste(EditCtx* edit, bool after, Arena* frame);

/**
 * replaces every non-EOL grapheme inside each active selection with the given
 * replacement text while preserving existing line endings.
 *
 * @param edit active edit context, must not be null.
 * @param replacement UTF-8 replacement bytes for each character.
 * @param frame frame scratch arena for replacement slice pointers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_replace(EditCtx* edit, ByteSlice replacement, Arena* frame);

/**
 * indents or dedents every unique line touched by the active selections by the
 * configured indentation width inside one undo group.
 *
 * @param edit active edit context, must not be null.
 * @param dedent true to remove indentation, false to add indentation.
 * @param count number of indentation steps; zero is treated as one.
 * @param frame frame scratch arena for indentation buffers, must not be null.
 * @return success on completion, or an allocation, scan, or sweep error.
 */
[[nodiscard]] ExecStatus cmd_indent(EditCtx* edit, bool dedent, u32 count, Arena* frame);

/**
 * walks backward or forward through the focused buffer's undo tree and updates
 * view selections, layout caches, and scroll anchors.
 *
 * @param edit active edit context, must not be null.
 * @param redo true to redo forward, false to undo backward.
 * @param count number of history steps; zero is treated as one.
 * @return success on completion, or an undo tree or remap error.
 */
[[nodiscard]] ExecStatus cmd_history(EditCtx* edit, bool redo, u32 count);
