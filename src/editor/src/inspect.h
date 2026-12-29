/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "cmd_registry.h"
#include "core/types.h"
#include "workspace.h"

/**
 * register the :inspect command in registry with workspace as its bound context.
 *
 * demonstrates late-bound feature registration outside the built-in command table.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the command callback.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus inspect_register(CommandRegistry* registry, Workspace* workspace);
