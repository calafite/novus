/*
 * author: Walter Linhares
 * created: 2026-11-04
 * modified: 2026-12-31
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "workspace.h"
#include "term/input.h"

/**
 * parse and execute a single ex command line in the workspace using scratch memory.
 *
 * @param workspace active editor workspace receiving state changes and status messages.
 * @param scratch temporary arena rewound before returning.
 * @param line raw command text without requiring a leading colon.
 * @return status from parsing or the selected command handler.
 */
[[nodiscard]] ExecStatus ex_exec_line(Workspace* workspace, Arena* scratch, ByteSlice line);

/**
 * execute newline-delimited ex commands attributed to the default rc source name.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used for line parsing and execution.
 * @param text script text containing ex commands and optional comments.
 * @return success unless an out-of-memory error occurs.
 */
[[nodiscard]] ExecStatus ex_source_text(Workspace* workspace, Arena* scratch, ByteSlice text);

/**
 * execute newline-delimited ex commands and record per-line failures against file.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used for line parsing and execution.
 * @param file source label recorded with any reported configuration errors.
 * @param text script text containing ex commands and optional comments.
 * @return success unless an out-of-memory error occurs.
 */
[[nodiscard]] ExecStatus ex_source_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice file,
    ByteSlice text
);

/**
 * load and source the startup rc script unless skip_rc is set.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used while reading and executing the file.
 * @param custom_path optional explicit rc file path; empty uses the default location.
 * @param skip_rc true to skip loading any rc script.
 * @return success when skipped, missing by default, or sourced; otherwise an I/O or OOM error.
 */
[[nodiscard]] ExecStatus ex_load_rc(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice custom_path,
    bool skip_rc
);

/**
 * open a command or search prompt and enter command mode, ending an insert first.
 *
 * @param workspace active editor workspace.
 * @param kind prompt variant to activate.
 * @return success on success, or an error from ending the insert.
 */
[[nodiscard]] ExecStatus ex_prompt_open(Workspace* workspace, PromptKind kind);

/**
 * open the command prompt pre-populated with text and place the cursor at the end.
 *
 * @param workspace active editor workspace.
 * @param text initial bytes inserted into the prompt buffer.
 * @return success on success, or an allocation error.
 */
[[nodiscard]] ExecStatus ex_prompt_prefill(Workspace* workspace, ByteSlice text);

/**
 * close the prompt and return to its prior mode without restoring search state.
 *
 * @param workspace active editor workspace.
 */
void ex_prompt_close(Workspace* workspace);

/**
 * cancel the active prompt, restoring selections and scroll for search prompts.
 *
 * @param workspace active editor workspace.
 * @return success on success, or a restoration error from the search prompt owner.
 */
[[nodiscard]] ExecStatus ex_prompt_cancel(Workspace* workspace);

/**
 * process one key or paste event for the active prompt and refresh completions.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena used for completion and command execution.
 * @param event incoming input event.
 * @return success on success, or an allocation or handler error.
 */
[[nodiscard]] ExecStatus ex_prompt_key(Workspace* workspace, Arena* frame, const InputEvent* event);

/**
 * report whether the command prompt completion popup should be displayed.
 *
 * true while auto_completion is enabled, candidates exist for the token at the cursor,
 * and esc has not hidden the popup since the text last changed.
 *
 * @param workspace active editor workspace to inspect.
 * @return true when the completion popup is visible.
 */
bool ex_popup_visible(const Workspace* workspace);

/**
 * highlight a completion popup candidate and optionally accept it into the prompt.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena used when accepting the candidate.
 * @param index zero-based candidate index inside the popup.
 * @param accept true to fill the candidate into the prompt as if enter were pressed.
 * @return success on success, or an allocation error.
 */
[[nodiscard]] ExecStatus ex_prompt_click(
    Workspace* workspace,
    Arena* frame,
    u32 index,
    bool accept
);
