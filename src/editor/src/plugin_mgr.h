/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#pragma once

#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script_port.h"
#include "workspace.h"

/**
 * lifecycle state of a registered Ruby plugin record.
 */
typedef enum : u8 {
    PLUGIN_LOADING = 0,
    PLUGIN_LOADED,
    PLUGIN_ERROR,
} PluginState;

typedef struct PluginManager PluginManager;

/**
 * author of code in a plugin file that is outside any Novus.plugin block.
 */
constexpr u32 PLUGIN_AUTHOR_FILE = UINT32_MAX;

/**
 * read-only snapshot describing a tracked plugin record for status formatting.
 */
typedef struct {
    ByteSlice name;
    ByteSlice version;
    ByteSlice source;
    ByteSlice last_err;
    PluginState state;
    u32 cmd_count;
    u32 hook_count;
    u32 map_count;
} PluginInfo;

/**
 * allocate an empty plugin manager bound to allocator.
 *
 * @param allocator allocator backing plugin records and tracking lists.
 * @param out_mgr non-null output receiving the created manager handle.
 * @return success status STATUS_OK, or an invalid or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_create(Allocator allocator, PluginManager** out_mgr);

/**
 * release all plugin records, scope frames, and tracking storage without running callbacks.
 *
 * safely ignores null pointers.
 *
 * @param mgr plugin manager handle to destroy, or null for a no-op.
 */
void plugin_mgr_destroy(PluginManager* mgr);

/**
 * report whether a plugin was declared by the user's own script, such as
 * init.rb, rather than by a plugin file.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id plugin identifier.
 * @return true when the user's script declared it.
 */
[[nodiscard]] bool plugin_mgr_by_user(const PluginManager* mgr, u32 plugin_id);

/**
 * return the plugin id currently on top of the active load scope stack, or zero.
 *
 * @param mgr plugin manager handle, or null.
 * @return active plugin identifier, or zero when outside a plugin block.
 */
[[nodiscard]] u32 plugin_mgr_active_id(const PluginManager* mgr);

/**
 * return the number of plugin records currently tracked.
 *
 * @param mgr plugin manager handle, or null.
 * @return count of loaded or errored plugins.
 */
[[nodiscard]] u32 plugin_mgr_count(const PluginManager* mgr);

/**
 * record a command name as owned by plugin_id.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param name command primary name slice.
 * @return success status STATUS_OK, or a not-found or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_track_cmd(PluginManager* mgr, u32 plugin_id, ByteSlice name);

/**
 * record a workspace event bus subscription id as owned by plugin_id.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param sub_id nonzero bus subscription identifier.
 * @return success status STATUS_OK, or a not-found, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_track_evt(PluginManager* mgr, u32 plugin_id, u32 sub_id);

/**
 * record a keymap binding id as owned by plugin_id.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param map_id nonzero mapping identifier.
 * @return success status STATUS_OK, or a not-found, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_track_map(PluginManager* mgr, u32 plugin_id, u32 map_id);

/**
 * reserve space for plugin-owned definitions before committing them.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id owning plugin identifier.
 * @param count maximum number of new definitions.
 * @return success, missing plugin, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus plugin_mgr_reserve_snips(PluginManager* mgr, u32 plugin_id, u32 count);

/**
 * track a committed definition using previously reserved space.
 * the plugin must remain linked between reservation and tracking.
 */
void plugin_mgr_track_snip(PluginManager* mgr, u32 plugin_id, u32 snippet_id);

/**
 * begin loading a plugin declared via Novus.plugin and push its active scope.
 *
 * @param context workspace handle.
 * @param meta plugin name, version, and description metadata.
 * @param out_id non-null output receiving the assigned plugin identifier.
 * @return success status STATUS_OK, or an invalid, conflict, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_begin(void* context, const ScriptPluginMeta* meta, u32* out_id);

/**
 * finish loading a plugin, committing it on success or rolling back on failure.
 *
 * @param context workspace handle.
 * @param plugin_id identifier returned by plugin_mgr_begin.
 * @param ok true when the plugin block succeeded, false when it raised.
 * @param error formatted error message stored when ok is false.
 */
void plugin_mgr_end(void* context, u32 plugin_id, bool ok, ByteSlice error);

/**
 * load a Ruby file relative to the active plugin or script root directory.
 *
 * enforces strict containment inside the canonicalized root directory and
 * deduplicates repeated requires within the same plugin load.
 *
 * @param context workspace handle.
 * @param rel_path relative path with optional .rb suffix.
 * @return success status STATUS_OK, or an invalid, not-found, I/O, or script error.
 */
[[nodiscard]] ExecStatus plugin_mgr_req_rel(void* context, ByteSlice rel_path);

/**
 * register a Ruby callback id to run when plugin_id is unloaded.
 *
 * @param context workspace handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param callback_id nonzero VM callback identifier.
 * @return success status STATUS_OK, or a not-found, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_add_unload(void* context, u32 plugin_id, u32 callback_id);

/**
 * store or overwrite a string option on plugin_id.
 *
 * @param context workspace handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param key option name slice.
 * @param value option string value slice.
 * @return success status STATUS_OK, or an invalid, not-found, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_set_opt(
    void* context,
    u32 plugin_id,
    ByteSlice key,
    ByteSlice value
);

/**
 * retrieve a stored string option from plugin_id.
 *
 * @param context workspace handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param key option name slice.
 * @param out_value non-null buffer cleared and populated with option bytes.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND when unset, or an error.
 */
[[nodiscard]] ExecStatus plugin_mgr_get_opt(
    void* context,
    u32 plugin_id,
    ByteSlice key,
    ByteBuffer* out_value
);

/**
 * store or overwrite an option on a plugin looked up by name.
 *
 * @param context workspace handle.
 * @param opt plugin name, option key, and option value descriptor.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND when unknown, or an error.
 */
[[nodiscard]] ExecStatus plugin_mgr_set_named(void* context, const ScriptPluginOpt* opt);

/**
 * push a bare file scope frame onto mgr's active load scope stack.
 *
 * @param mgr non-null plugin manager handle.
 * @param source canonical source file path.
 * @param root_dir canonical parent directory path.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_push_scope(
    PluginManager* mgr,
    u32 plugin_id,
    ByteSlice source,
    ByteSlice root_dir,
    u32 file_author
);

/**
 * pop the top scope frame from mgr's active load scope stack.
 *
 * @param mgr plugin manager handle, or null.
 */
void plugin_mgr_pop_scope(PluginManager* mgr);

/**
 * load a plugin from a .rb file path or a directory containing init.rb.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for path resolution and file reads.
 * @param raw_path file or directory path to load.
 * @param author author of code outside a plugin block: the user or PLUGIN_AUTHOR_FILE.
 * @return success status STATUS_OK, or an I/O, invalid, not-found, or script error.
 */
[[nodiscard]] ExecStatus plugin_mgr_load_path(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice raw_path,
    u32 author
);

/**
 * reload a file using its original lookup root and source author.
 *
 * @param workspace active workspace.
 * @param scratch temporary storage.
 * @param path source file path.
 * @param root original lookup root.
 * @param author source author.
 * @return load status.
 */
[[nodiscard]] ExecStatus plugin_mgr_load_root(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    ByteSlice root,
    u32 author
);

/**
 * unload a plugin by name, invoking on_unload hooks and releasing all resources.
 *
 * @param workspace non-null workspace handle.
 * @param name plugin name slice to unload.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND when absent, or conflict.
 */
[[nodiscard]] ExecStatus plugin_mgr_unload(Workspace* workspace, ByteSlice name);

/**
 * unload and reload a plugin from its recorded source path, preserving options.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for path resolution and file reads.
 * @param name plugin name slice to reload.
 * @return success status STATUS_OK, or a not-found, invalid, conflict, or script error.
 */
[[nodiscard]] ExecStatus plugin_mgr_reload(Workspace* workspace, Arena* scratch, ByteSlice name);

/**
 * format the [plugins] summary section into out.
 *
 * @param workspace non-null workspace handle.
 * @param out destination byte buffer appended with formatted plugin rows.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_format(const Workspace* workspace, ByteBuffer* out);

/**
 * populate out_info with a borrowed snapshot of the plugin at zero-based index.
 *
 * @param mgr plugin manager handle, or null.
 * @param index zero-based index below plugin_mgr_count(mgr).
 * @param out_info non-null output receiving the snapshot.
 * @return true when index is in bounds, false otherwise.
 */
[[nodiscard]] bool plugin_mgr_info_at(const PluginManager* mgr, u32 index, PluginInfo* out_info);

/**
 * register :plugins, :plugin-load, :plugin-unload, and :plugin-reload commands.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the commands.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_cmds_register(CommandRegistry* registry, Workspace* workspace);

/**
 * append an unsigned 32-bit integer formatted in base 10.
 *
 * @param out destination byte buffer.
 * @param value integer value to format.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus plugin_put_u32(ByteBuffer* out, u32 value);
