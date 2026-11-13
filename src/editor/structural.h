#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/job.h"
#include "editor/workspace.h"
#include "regex/regex.h"

#include <stdint.h>

/*
 * Regex operations over the selections of the focused view, all running as JOB_STRUCTURAL.
 * The four selection operations share the pattern prompt of interactive search (see
 * search.h): every pattern edit restarts a PREVIEW job from the selections the prompt was
 * opened with, cancelling restores them, and confirming stores the pattern as the last search
 * and starts a CONFIRM job. An empty or invalid pattern previews nothing. A result that would
 * leave no selection is discarded and the selections stay as they were.
 *
 * SELECT replaces each selection by the non-empty matches inside it (empty matches are
 * dropped). SPLIT replaces each non-empty selection by the pieces between non-empty matches;
 * zero-width pieces between adjacent matches or before a leading match are kept as points, a
 * trailing zero-width piece is dropped, and zero-width selections pass through. KEEP and
 * REMOVE keep only the selections that do, respectively do not, contain a match of any width.
 * The primary selection of the result is the first one derived from the old primary, else the
 * next one after it, else the last.
 */
[[nodiscard]] ExecStatus structural_prompt_open(Workspace* ws, PromptKind kind);
[[nodiscard]] ExecStatus structural_prompt_changed(Workspace* ws);
[[nodiscard]] ExecStatus structural_prompt_confirm(Workspace* ws);

/*
 * :s. Replaces the first match, or every match when global, inside each selection of the
 * focused view by the expansion of replacement (regex_expand syntax), in one undo group applied
 * when the scan has finished. An empty pattern reuses the last search. STATUS_ERR_INVALID
 * reports an unusable pattern through the message line.
 */
[[nodiscard]] ExecStatus structural_substitute(
    Workspace* ws,
    ByteSlice pattern,
    ByteSlice replacement,
    bool global
);

void structural_job_release(StructJob* job);
[[nodiscard]] ExecStatus structural_job_run(Workspace* ws, RegexBudget budget);
[[nodiscard]] ExecStatus structural_job_remap(Workspace* ws, const PosMap* map);
uint32_t structural_job_progress_percent(const Workspace* ws);
