/*
 * author: Walter Linhares
 * created: 2026-12-12
 * modified: 2026-12-12
 */
#pragma once

#include "core/types.h"
#include "editor/workspace.h"

/**
 * toggles line comments across all selected lines as one undoable edit.
 *
 * @param workspace active workspace, must not be null.
 * @return success when edits are applied or no prefix is available, or an edit error.
 */
[[nodiscard]] ExecStatus toggle_comment(Workspace* workspace);
