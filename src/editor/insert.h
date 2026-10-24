#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "selection/motion.h"

#include <stdint.h>

typedef enum : uint8_t {
    INSERT_AT_START = 0,
    INSERT_AT_END,
    INSERT_LINE_START,
    INSERT_LINE_END,
    INSERT_OPEN_BELOW,
    INSERT_OPEN_ABOVE,
} InsertEntry;

/*
 * Insert mode keeps one typing cursor per selection. Typing inserts at the head and never moves
 * text that was selected: `i` keeps each selection as a backward range so typed text lands in
 * front of it, every other entry uses points. One group is open from the first edit (or from
 * the entering command itself) until Esc, a cursor movement, a save or the idle timeout.
 */
[[nodiscard]] ExecStatus ins_enter(EditCtx* ed, InsertEntry entry, Arena* frame);

/* Switches to Insert mode for a command (`c`) that already opened its group and edited. */
void ins_resume(EditCtx* ed);

[[nodiscard]] ExecStatus ins_text(EditCtx* ed, ByteSlice text);
[[nodiscard]] ExecStatus ins_tab(EditCtx* ed, Arena* frame);
[[nodiscard]] ExecStatus ins_delete(EditCtx* ed, bool backward);
[[nodiscard]] ExecStatus ins_move(EditCtx* ed, MotionKind kind);
[[nodiscard]] ExecStatus ins_escape(EditCtx* ed);

/* Commits the open group, if any, with the current set as its post selection. */
[[nodiscard]] ExecStatus ins_commit(EditCtx* ed);
