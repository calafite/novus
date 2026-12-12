/*
 * author: Walter Linhares
 * created: 2026-11-13
 * modified: 2026-12-10
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/job.h"
#include "editor/workspace.h"
#include "regex/regex.h"

#include <stdint.h>

/**
 * opens a structural selection prompt, cancelling any active background job and
 * capturing the focused view's current selections and scroll anchor for live
 * preview restoration.
 *
 * @param workspace active workspace, must not be null.
 * @param kind structural prompt variant determining the operation.
 * @return success on completion, or an allocation or prompt open error.
 */
[[nodiscard]] ExecStatus structural_prompt_open(Workspace* workspace, PromptKind kind);

/**
 * restarts a preview structural selection job over the saved origin
 * selections whenever the prompt pattern changes, restoring the origin state
 * when the pattern is empty or invalid.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or restoration error.
 */
[[nodiscard]] ExecStatus structural_prompt_changed(Workspace* workspace);

/**
 * restores the saved origin selections, validates and stores the pattern,
 * closes the prompt, and starts the confirmed structural selection job.
 * results that would leave zero selections are discarded.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or selection error.
 */
[[nodiscard]] ExecStatus structural_prompt_confirm(Workspace* workspace);

/**
 * replaces the first match, or every match when global is true, inside each
 * selection of the focused view using template expansion, committing all edits
 * in a single undo group once scanning finishes. an empty pattern reuses the
 * last committed search pattern.
 *
 * @param workspace active workspace, must not be null.
 * @param pattern regular expression pattern bytes, or empty to reuse last search.
 * @param replacement expansion template applied to each match.
 * @param global true to replace every match inside each selection.
 * @return success on job start, invalid status on unusable pattern, or an error.
 */
[[nodiscard]] ExecStatus structural_substitute(
    Workspace* workspace,
    ByteSlice pattern,
    ByteSlice replacement,
    bool global
);

/**
 * destroys compiled pattern, iterator, and scratch buffer state owned by a
 * structural job while keeping reusable buffer capacity.
 *
 * @param job structural job to release, must not be null.
 */
void structural_job_release(StructJob* job);

/**
 * advances the active structural job within the provided budget across source
 * selections, applying selection updates or substitution edits on completion.
 *
 * @param workspace active workspace with a running structural job, must not be null.
 * @param budget execution budget limiting bytes and wall time per slice.
 * @return success on slice completion or job finish, or a runtime error.
 */
[[nodiscard]] ExecStatus structural_job_run(Workspace* workspace, RegexBudget budget);

/**
 * remaps source selections across a position map after buffer edits or undo
 * steps and restarts the structural scan from the mapped selections.
 *
 * @param workspace active workspace with a running structural job, must not be null.
 * @param map position mapping describing the buffer edits, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] ExecStatus structural_job_remap(Workspace* workspace, const PosMap* map);

/**
 * computes the active structural job's completion progress as a whole
 * percentage capped below one hundred until the job finishes.
 *
 * @param workspace active workspace, must not be null.
 * @return completion percentage in the range zero through ninety-nine.
 */
[[nodiscard]] uint32_t structural_job_progress_percent(const Workspace* workspace);
