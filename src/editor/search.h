#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/job.h"
#include "editor/workspace.h"
#include "regex/regex.h"

#include <stdint.h>

/*
 * Interactive search. The prompt (see ex_prompt_open) is shared with the command line; while a
 * search prompt is open every pattern edit restarts a PREVIEW job from the selections the prompt
 * was opened with, and cancelling restores them together with the scroll anchor. Confirming
 * stores the pattern as the last search and starts a CONFIRM job. In Normal mode a found match
 * replaces all selections; in Select mode it is added as a new primary selection. A match found
 * going backward yields a backward selection.
 */
[[nodiscard]] ExecStatus search_prompt_open(Workspace* ws, RegexDir dir, uint32_t count);
[[nodiscard]] ExecStatus search_prompt_cancel(Workspace* ws);
[[nodiscard]] ExecStatus search_prompt_changed(Workspace* ws);
[[nodiscard]] ExecStatus search_prompt_confirm(Workspace* ws);

/* n and N: repeats the last search in its own direction, or the opposite one when reverse. */
[[nodiscard]] ExecStatus search_repeat(EditCtx* ed, bool reverse, uint32_t count);

/* Makes the escaped text of the primary selection the last search, going forward. */
[[nodiscard]] ExecStatus search_selection(EditCtx* ed, Arena* frame);

void search_job_release(SearchJob* job);
[[nodiscard]] ExecStatus search_job_run(Workspace* ws, RegexBudget budget);
[[nodiscard]] ExecStatus search_job_remap(Workspace* ws, const PosMap* map);
uint32_t search_job_progress_percent(const Workspace* ws);
