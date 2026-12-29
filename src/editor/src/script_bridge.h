/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "cmd_registry.h"
#include "core/arena.h"
#include "core/types.h"
#include "workspace.h"

/**
 * register :eval and :ruby-load commands on registry bound to workspace.
 *
 * the underlying ScriptVm stays unallocated until first script execution or
 * when a startup init.rb file is loaded.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the script commands.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus script_bridge_register(CommandRegistry* registry, Workspace* workspace);

/**
 * unsubscribe script observers and destroy any lazily created ScriptVm on workspace.
 *
 * must run before workspace command registry and event bus teardown. safely
 * ignores null workspace or workspaces that never initialized scripting.
 *
 * @param workspace workspace handle to tear down, or null for a no-op.
 */
void script_bridge_destroy(Workspace* workspace);

/**
 * load $XDG_CONFIG_HOME/novus/init.rb or ~/.config/novus/init.rb when present.
 *
 * silently returns STATUS_OK when the file does not exist, when neither config
 * environment variable is set, or when mruby support is disabled in this build.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena used for path resolution and file reads.
 * @return success status STATUS_OK, or an allocation or script error.
 */
[[nodiscard]] ExecStatus script_bridge_load_init(Workspace* workspace, Arena* scratch);
