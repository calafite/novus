#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "selection/motion.h"
#include "selection/textobj.h"

#include <stdint.h>

/*
 * Normal and Select mode commands. Each one is a single undo group (or a selection-only change)
 * and leaves ed->sel normalized with goal columns aligned to it. Select mode is the `extend`
 * flavour of the motions; every other command behaves the same in both modes.
 */
[[nodiscard]] ExecStatus cmd_motion(Editor* ed, MotionKind kind, uint32_t count, ByteSlice target);
[[nodiscard]] ExecStatus cmd_visual_rows(Editor* ed, bool down, uint32_t count);
[[nodiscard]] ExecStatus cmd_select_all(Editor* ed);
[[nodiscard]] ExecStatus cmd_collapse(Editor* ed);
[[nodiscard]] ExecStatus cmd_keep_primary(Editor* ed);
[[nodiscard]] ExecStatus cmd_flip(Editor* ed);
[[nodiscard]] ExecStatus cmd_copy_lines(Editor* ed, bool down, uint32_t count);

[[nodiscard]] ExecStatus cmd_match_bracket(Editor* ed);
[[nodiscard]] ExecStatus cmd_textobj(Editor* ed, uint32_t key, bool around, uint32_t count);
[[nodiscard]] ExecStatus cmd_surround_add(Editor* ed, uint32_t key);
[[nodiscard]] ExecStatus cmd_surround_delete(Editor* ed, uint32_t key);
[[nodiscard]] ExecStatus cmd_surround_replace(Editor* ed, uint32_t from_key, uint32_t to_key);

[[nodiscard]] ExecStatus cmd_delete(Editor* ed);
[[nodiscard]] ExecStatus cmd_change(Editor* ed);
[[nodiscard]] ExecStatus cmd_yank(Editor* ed);
[[nodiscard]] ExecStatus cmd_paste(Editor* ed, bool after, Arena* frame);
[[nodiscard]] ExecStatus cmd_replace(Editor* ed, ByteSlice replacement, Arena* frame);
[[nodiscard]] ExecStatus cmd_indent(Editor* ed, bool dedent, uint32_t count, Arena* frame);
[[nodiscard]] ExecStatus cmd_history(Editor* ed, bool redo, uint32_t count);
