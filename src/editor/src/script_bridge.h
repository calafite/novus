/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#pragma once

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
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
 * discover and load sorted *.rb files and <subdir>/init.rb plugins inside plugins_dir.
 *
 * lazily initializes ScriptVm only when at least one plugin file exists.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena used for directory listing and file reads.
 * @param plugins_dir directory path containing plugin files or subdirectories.
 * @return STATUS_OK on success or absent directory, STATUS_ERR_OOM on OOM, or first error.
 */
[[nodiscard]] ExecStatus script_bridge_discover_dir(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice plugins_dir
);

/**
 * load the snippets folder, the startup plugins, and then init.rb from the user
 * config directory, so that later definitions override earlier ones.
 *
 * silently returns STATUS_OK when none of the three exist, when config
 * environment variables are unset, or when mruby support is disabled.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena used for path resolution and file reads.
 * @return success status STATUS_OK, STATUS_ERR_OOM on OOM, or the first stage error.
 */
[[nodiscard]] ExecStatus script_bridge_load_startup(Workspace* workspace, Arena* scratch);

/**
 * format the [plugins] summary section into out for :inspect plugins.
 *
 * @param workspace non-null workspace handle.
 * @param out destination byte buffer appended with formatted plugin rows.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus script_bridge_format_plugins(const Workspace* workspace, ByteBuffer* out);

/**
 * invoke the Ruby callback for an accepted script picker item and release its GC root.
 *
 * safely ignores zero callback_id or uninitialized script state.
 *
 * @param workspace non-null workspace handle.
 * @param callback_id callback identifier assigned when opening the script picker.
 * @param value accepted item value slice (or label fallback).
 * @return status returned by script_vm_invoke, or STATUS_OK when skipped.
 */
[[nodiscard]] ExecStatus script_bridge_pick_accept(
    Workspace* workspace,
    u32 callback_id,
    ByteSlice value
);

/**
 * release the GC root for a cancelled or closed script picker callback.
 *
 * safely ignores null workspace, zero callback_id, or uninitialized script state.
 *
 * @param workspace workspace handle, or null for a no-op.
 * @param callback_id callback identifier assigned when opening the script picker.
 */
void script_bridge_pick_cancel(Workspace* workspace, u32 callback_id);
