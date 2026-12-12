/*
 * author: Walter Linhares
 * created: 2026-11-10
 * modified: 2026-12-10
 */
#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/job.h"
#include "editor/workspace.h"
#include "regex/regex.h"

#include <stdint.h>

/**
 * opens the interactive search prompt in the requested direction and saves the
 * focused view's current selections and scroll anchor for live preview
 * restoration.
 *
 * @param workspace active workspace, must not be null.
 * @param dir initial search direction.
 * @param count repeat count applied when the search is confirmed.
 * @return success on completion, or an allocation or prompt open error.
 */
[[nodiscard]] ExecStatus search_prompt_open(Workspace* workspace, RegexDir dir, uint32_t count);

/**
 * cancels any active search job, restores the selections and scroll anchor
 * captured when the prompt opened, and closes the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a selection restoration error.
 */
[[nodiscard]] ExecStatus search_prompt_cancel(Workspace* workspace);

/**
 * updates incremental search preview from the current prompt text, restarting
 * the preview search from the selections saved when the prompt opened.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or restoration error.
 */
[[nodiscard]] ExecStatus search_prompt_changed(Workspace* workspace);

/**
 * restores the saved origin state, validates and stores the search pattern,
 * closes the prompt, and starts the confirmed search job.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or selection error.
 */
[[nodiscard]] ExecStatus search_prompt_confirm(Workspace* workspace);

/**
 * repeats the last committed search pattern in its stored direction, or in
 * the opposite direction when reversed.
 *
 * @param edit active edit context, must not be null.
 * @param reverse true to invert the last search direction.
 * @param count number of matches to advance across.
 * @return success on completion, or an allocation or search startup error.
 */
[[nodiscard]] ExecStatus search_repeat(EditCtx* edit, bool reverse, uint32_t count);

/**
 * escapes the primary selection's bytes into a literal regular expression and
 * commits it as the last forward search pattern.
 *
 * @param edit active edit context, must not be null.
 * @param frame scratch arena used for escaping, must not be null.
 * @return success on completion, or an allocation or buffer read error.
 */
[[nodiscard]] ExecStatus search_selection(EditCtx* edit, Arena* frame);

/**
 * publishes a human-readable error message describing why a regular
 * expression pattern failed to compile.
 *
 * @param workspace active workspace, must not be null.
 * @param error compilation error details and failing byte offset.
 */
void search_report_invalid_pattern(Workspace* workspace, RegexError error);

/**
 * stores the given pattern and direction as the workspace's last search and
 * updates the search register without disturbing the last yank register.
 *
 * @param workspace active workspace, must not be null.
 * @param pattern regular expression pattern bytes to store.
 * @param dir associated search direction.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus search_commit_last_pattern(
    Workspace* workspace,
    ByteSlice pattern,
    RegexDir dir
);

/**
 * restores the scroll anchor and clamped origin selections saved when the
 * interactive prompt opened.
 *
 * @param workspace active workspace, must not be null.
 * @param view target view to update, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] ExecStatus search_restore_origin(Workspace* workspace, View* view);

/**
 * moves a byte offset backward to the beginning of the UTF-8 codepoint it
 * falls inside, or clamps it to the buffer length when out of bounds.
 *
 * @param buffer source text buffer, must not be null.
 * @param offset candidate byte offset to align.
 * @return codepoint-aligned byte offset within the buffer.
 */
[[nodiscard]] uint64_t search_snap_cp(const Buffer* buffer, uint64_t offset);

/**
 * destroys compiled pattern and search state owned by a search job while
 * keeping its reusable hit buffer capacity.
 *
 * @param job search job to release, must not be null.
 */
void search_job_release(SearchJob* job);

/**
 * advances the active search job within the provided budget, wrapping once
 * around buffer boundaries and applying matched selections upon completion.
 *
 * @param workspace active workspace with a running search job, must not be null.
 * @param budget execution budget limiting bytes and wall time per slice.
 * @return success on slice completion or job finish, or a runtime error.
 */
[[nodiscard]] ExecStatus search_job_run(Workspace* workspace, RegexBudget budget);

/**
 * remaps accumulated search hits and the active search origin through a
 * position map after buffer edits or undo steps.
 *
 * @param workspace active workspace with a running search job, must not be null.
 * @param map position mapping describing the buffer edits, must not be null.
 * @return success after remapping the job state.
 */
[[nodiscard]] ExecStatus search_job_remap(Workspace* workspace, const PosMap* map);

/**
 * computes the active search job's completion progress as a whole percentage
 * capped below one hundred until the job finishes.
 *
 * @param workspace active workspace, must not be null.
 * @return completion percentage in the range zero through ninety-nine.
 */
[[nodiscard]] uint32_t search_job_progress_percent(const Workspace* workspace);
