/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/types.h"
#include "workspace.h"

typedef struct GitHunkUi GitHunkUi;

/**
 * allocate and attach interactive git hunk UI state to workspace.
 *
 * subscribes to workspace bus dismissal events, registers :git-preview, :git-stage, and
 * :git-revert commands, and mounts the hunk preview overlay on workspace->overlays. leaves out_ui
 * unchanged on error.
 *
 * @param workspace non-null workspace with initialized bus, commands, and overlays.
 * @param out_ui non-null output receiving the created handle.
 * @return execution status; STATUS_OK on success, or an invalid or allocation error.
 */
[[nodiscard]] ExecStatus githunk_create(Workspace* workspace, GitHunkUi** out_ui);

/**
 * unsubscribe from the workspace bus and release all storage owned by ui.
 *
 * safely ignores a null pointer. must run before ws_bus_destroy and overlay_stack_destroy.
 *
 * @param ui handle to destroy, or null for a no-op.
 */
void githunk_destroy(GitHunkUi* ui);

/**
 * toggle the unified diff preview popup for the hunk at the primary cursor line.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] ExecStatus githunk_preview(Workspace* workspace, Arena* scratch);

/**
 * stage only the hunk covering the primary cursor line into the git index.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] ExecStatus githunk_stage(Workspace* workspace, Arena* scratch);

/**
 * revert the hunk covering the primary cursor line in the active buffer inside one undoable step.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] ExecStatus githunk_revert(Workspace* workspace, Arena* scratch);

/**
 * report whether the hunk preview popup is currently open.
 *
 * @param ui hunk UI handle, or null.
 * @return true when the preview overlay is active.
 */
[[nodiscard]] bool githunk_is_open(const GitHunkUi* ui);

/**
 * close the hunk preview popup without touching buffer contents.
 *
 * @param ui hunk UI handle, or null for a no-op.
 */
void githunk_dismiss(GitHunkUi* ui);
