/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#pragma once

#include "cmd_registry.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "workspace.h"

/**
 * register the :grep command dynamically in registry with workspace as its context.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the command callback.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus grep_register(CommandRegistry* registry, Workspace* workspace);

/**
 * open the live grep picker rooted at root_dir and start searching pattern when non-empty.
 *
 * @param workspace active workspace owning the picker and grep state, must not be null.
 * @param scratch temporary arena used for initial directory probing, must not be null.
 * @param pattern regex pattern to search, or empty to open the prompt awaiting input.
 * @param root_dir directory root to traverse; empty or "." searches the current directory.
 * @return success on completion, STATUS_ERR_INVALID for an invalid regex, or an allocation error.
 */
[[nodiscard]] ExecStatus grep_open(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice pattern,
    ByteSlice root_dir
);

/**
 * restart an active live grep session against a new query pattern while keeping the picker open.
 *
 * invalid regex patterns clear results and publish an error message without closing the picker.
 *
 * @param workspace active workspace owning the grep picker, must not be null.
 * @param scratch temporary arena used for initial stepping, must not be null.
 * @param pattern updated regex pattern from the picker query bar.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus grep_restart_query(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice pattern
);

/**
 * advance an active live grep job within the supplied time budget in nanoseconds.
 *
 * @param workspace active workspace owning the grep state, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns time budget in nanoseconds for this slice.
 * @return success on completion, or an allocation error, which also ends the scan.
 */
[[nodiscard]] ExecStatus grep_step(Workspace* workspace, u64 now_ns, u64 budget_ns);

/**
 * report whether a live grep scan is still running in workspace.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true while additional files remain to be searched.
 */
[[nodiscard]] bool grep_is_active(const Workspace* workspace);

/**
 * cancel any active live grep job and release all owned resources.
 *
 * safely handles workspaces with no active grep state.
 *
 * @param workspace workspace owning the grep state, must not be null.
 */
void grep_cancel(Workspace* workspace);
