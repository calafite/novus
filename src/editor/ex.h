#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "term/input.h"

[[nodiscard]] ExecStatus ex_exec_line(Workspace* ws, Arena* scratch, ByteSlice line);
[[nodiscard]] ExecStatus ex_source_text(Workspace* ws, Arena* scratch, ByteSlice text);
[[nodiscard]] ExecStatus ex_load_rc(
    Workspace* ws,
    Arena* scratch,
    ByteSlice custom_path,
    bool skip_rc
);
[[nodiscard]] ExecStatus ex_prompt_open(Workspace* ws);
void ex_prompt_cancel(Workspace* ws);
[[nodiscard]] ExecStatus ex_prompt_handle_key(
    Workspace* ws,
    Arena* frame,
    const InputEvent* ev
);
