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
 * and leaves ed->view->sel normalized with goal columns aligned to it. Select mode is the `extend`
 * flavour of the motions; every other command behaves the same in both modes.
 */
[[nodiscard]] ExecStatus cmd_motion(EditCtx* ed, MotionKind kind, uint32_t count, ByteSlice target);
[[nodiscard]] ExecStatus cmd_visual_rows(EditCtx* ed, bool down, uint32_t count);
[[nodiscard]] ExecStatus cmd_select_all(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_collapse(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_keep_primary(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_flip(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_copy_lines(EditCtx* ed, bool down, uint32_t count);

[[nodiscard]] ExecStatus cmd_match_bracket(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_textobj(EditCtx* ed, uint32_t key, bool around, uint32_t count);
[[nodiscard]] ExecStatus cmd_surround_add(EditCtx* ed, uint32_t key);
[[nodiscard]] ExecStatus cmd_surround_delete(EditCtx* ed, uint32_t key);
[[nodiscard]] ExecStatus cmd_surround_replace(EditCtx* ed, uint32_t from_key, uint32_t to_key);

[[nodiscard]] ExecStatus cmd_delete(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_change(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_yank(EditCtx* ed);
[[nodiscard]] ExecStatus cmd_paste(EditCtx* ed, bool after, Arena* frame);
[[nodiscard]] ExecStatus cmd_replace(EditCtx* ed, ByteSlice replacement, Arena* frame);
[[nodiscard]] ExecStatus cmd_indent(EditCtx* ed, bool dedent, uint32_t count, Arena* frame);
[[nodiscard]] ExecStatus cmd_history(EditCtx* ed, bool redo, uint32_t count);
