/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#pragma once

#include "core/types.h"
#include "comp_types.h"
#include "editor.h"

/**
 * accepts the selected completion using the existing edit and undo contract.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a sweep, selection, or reopen error.
 */
[[nodiscard]] ExecStatus comp_accept(Workspace* workspace);

/**
 * checks whether the primary cursor remains in the buffer and line of the
 * active completion request and computes its column delta since request time.
 *
 * @param edit active edit context, must not be null.
 * @param comp completion state, must not be null.
 * @param out_delta destination for signed column offset from request column.
 * @return true when the cursor is still on the same buffer and line.
 */
[[nodiscard]] bool comp_cursor_context(const EditCtx* edit, const CompState* comp, i64* out_delta);
