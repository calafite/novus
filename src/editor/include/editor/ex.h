/*
 * author: Walter Linhares
 * created: 2026-11-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "term/input.h"

[[nodiscard]] ExecStatus ex_exec_line(Workspace* ws, Arena* scratch, ByteSlice line);
[[nodiscard]] ExecStatus ex_source_text(Workspace* ws, Arena* scratch, ByteSlice text);
[[nodiscard]] ExecStatus ex_source_file_text(
    Workspace* ws,
    Arena* scratch,
    ByteSlice file,
    ByteSlice text
);
[[nodiscard]] ExecStatus ex_load_rc(
    Workspace* ws,
    Arena* scratch,
    ByteSlice custom_path,
    bool skip_rc
);
[[nodiscard]] ExecStatus ex_prompt_open(Workspace* ws, PromptKind kind);

/* Closes the prompt and returns to the mode it was opened from, restoring nothing else. */
/* Opens the command prompt with text already typed and the cursor after it. */
[[nodiscard]] ExecStatus ex_prompt_prefill(Workspace* ws, ByteSlice text);
void ex_prompt_close(Workspace* ws);

/* Closes the prompt; a search prompt first restores the selections and scroll it replaced. */
[[nodiscard]] ExecStatus ex_prompt_cancel(Workspace* ws);
[[nodiscard]] ExecStatus ex_prompt_handle_key(Workspace* ws, Arena* frame, const InputEvent* ev);

/*
 * True while the command prompt shows its completion popup: auto_completion is on, candidates
 * exist for the token at the cursor, and Esc has not hidden them since the text last changed.
 * The candidates are ws->prompt.cands; match_idx is highlighted while ws->prompt.completing.
 */
bool ex_prompt_popup_visible(const Workspace* ws);

/*
 * A click on candidate index of the command prompt's popup: highlights it, and with accept
 * fills it into the prompt like Enter on a highlighted candidate.
 */
[[nodiscard]] ExecStatus ex_prompt_click_candidate(
    Workspace* ws,
    Arena* frame,
    uint32_t index,
    bool accept
);
