/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#pragma once

#include "core/types.h"
#include "comp_types.h"
#include "workspace.h"

/**
 * expands the selected snippet once and replaces its trigger at every cursor,
 * joining the open insert undo group.
 *
 * the popup closes before the provider runs. nothing is inserted when a cursor
 * does not follow the same trigger, when the provider fails or changes the
 * editing context, or when its output is invalid; the reason is posted as a
 * message. running out of memory while the edits are applied can leave part of
 * the text inserted, as with other completions.
 *
 * @param workspace active workspace in insert mode, must not be null.
 * @param item copy of the selected snippet candidate, must not be null.
 * @param delta cursor movement in bytes since the completion request.
 * @return success, also after a reported rejection, or an allocation or edit error.
 */
[[nodiscard]] ExecStatus snip_accept(Workspace* workspace, const CompItem* item, i64 delta);
