/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#include "plugin_mgr.h"
#include "script_bridge.h"
#include "script_internal.h"

#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex_internal.h"
#include "script/script.h"
#include "session.h"
#include "workspace_internal.h"

#include <assert.h>
#include <string.h>

static constexpr u32 U32_MAX_DIGITS = 10U;
static const char PLUGINS_TITLE[] = "*plugins*";

/**
 * return true when path ends with the ASCII ".rb" suffix.
 *
 * @param path filename or relative path slice.
 * @return true when path ends with ".rb".
 */
static bool has_rb_suffix(ByteSlice path) {
    if (path.len < 3U) {
        return false;
    }
    return slice_eq(slice_drop(path, path.len - 3U), SLICE_LIT(".rb"));
}

/**
 * return the directory portion of a canonical absolute path without trailing slash.
 *
 * @param abs_path canonical absolute file path.
 * @return parent directory slice (or "/" when directly under root).
 */
static ByteSlice parent_dir(ByteSlice abs_path) {
    for (u64 idx = abs_path.len; idx > 0U; idx -= 1U) {
        if (abs_path.ptr[idx - 1U] == '/') {
            if (idx == 1U) {
                return SLICE_LIT("/");
            }
            return slice_take(abs_path, idx - 1U);
        }
    }
    return slice_empty();
}

/**
 * resolve a file or directory target into a canonical .rb file path.
 *
 * @param scratch temporary arena for filesystem calls.
 * @param raw_path user-supplied file or directory path.
 * @param out_resolved non-null buffer receiving the canonical .rb file path.
 * @return success status STATUS_OK, or a not-found, invalid, or I/O error.
 */
[[nodiscard]] static ExecStatus resolve_load_target(
    Arena* scratch,
    ByteSlice raw_path,
    ByteBuffer* out_resolved
) {
    if (raw_path.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    TRY(fs_resolve_path(scratch, raw_path, out_resolved));
    FsKind kind = FS_KIND_NONE;
    TRY(fs_path_kind(scratch, byte_buffer_slice(out_resolved), &kind));
    if (kind == FS_KIND_DIR) {
        TRY(byte_buffer_append(out_resolved, SLICE_LIT("/init.rb")));
        TRY(fs_path_kind(scratch, byte_buffer_slice(out_resolved), &kind));
    }
    if (kind != FS_KIND_FILE) {
        return STATUS_ERR_NOT_FOUND;
    }
    return STATUS_OK;
}

/**
 * load a plugin from a .rb file path or a directory containing init.rb.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for path resolution and file reads.
 * @param raw_path file or directory path to load.
 * @param root lookup root, or empty to use the source file's parent.
 * @param author author of code outside a plugin block: the user or PLUGIN_AUTHOR_FILE.
 * @return success status STATUS_OK, or an I/O, invalid, not-found, or script error.
 */
[[nodiscard]] ExecStatus plugin_mgr_load_root(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice raw_path,
    ByteSlice root,
    u32 author
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    if (!script_supported()) {
        ws_set_error(workspace, "mruby support is disabled");
        return STATUS_ERR_NOT_FOUND;
    }
    ByteBuffer* resolved = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &resolved));
    ExecStatus status = resolve_load_target(scratch, raw_path, resolved);
    if (status == STATUS_OK) {
        status = script_ensure_bridge(workspace);
    }
    if (status == STATUS_OK) {
        ByteSlice src = byte_buffer_slice(resolved);
        ByteSlice root_dir = root;
        if (root_dir.len == 0U) {
            root_dir = parent_dir(src);
        }
        PluginManager* mgr = workspace->script->plugins;
        status = plugin_mgr_push_scope(mgr, 0U, src, root_dir, author);
        if (status == STATUS_OK) {
            ScriptVm* vm = workspace->script->vm;
            const u32 previous = script_vm_set_author(vm, author);
            status = script_vm_load_file(vm, scratch, src);
            static_cast(void, script_vm_set_author(vm, previous));
            plugin_mgr_pop_scope(mgr);
        }
    }
    byte_buffer_destroy(resolved);
    return status;
}

/**
 * load a source file with its parent as the lookup root.
 *
 * @param workspace active workspace.
 * @param scratch temporary storage.
 * @param raw_path file or directory to load.
 * @param author current execution author.
 * @return load status.
 */
[[nodiscard]] ExecStatus plugin_mgr_load_path(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice raw_path,
    u32 author
) {
    return plugin_mgr_load_root(workspace, scratch, raw_path, slice_empty(), author);
}

/**
 * locate an existing *plugins* scratch buffer without colliding with disk files.
 *
 * @param workspace active editor workspace.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
static BufferId find_plugins_buf(const Workspace* workspace) {
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        if (byte_buffer_length(slot->real_path) != 0U) {
            continue;
        }
        if (slice_eq(buffer_file_path(slot->buf), slice_from_cstr(PLUGINS_TITLE))) {
            return id;
        }
    }
    return BUFFER_NULL;
}

/**
 * create or reuse *plugins*, replace its contents, mark it saved, and show it.
 *
 * @param workspace active editor workspace.
 * @param content formatted plugin report text.
 * @return success status STATUS_OK, or an allocation or switch error.
 */
[[nodiscard]] static ExecStatus show_plugins_buf(Workspace* workspace, ByteSlice content) {
    BufferId id = find_plugins_buf(workspace);
    bool created = false;
    if (buffer_id_is_null(id)) {
        TRY(ws_new_scratch(workspace, &id));
        created = true;
        ExecStatus path_st =
            buffer_set_path(ws_buffer(workspace, id)->buf, slice_from_cstr(PLUGINS_TITLE));
        if (path_st != STATUS_OK) {
            static_cast(void, ws_close_buffer(workspace, id, true));
            return path_st;
        }
    }
    BufferSlot* slot = ws_buffer(workspace, id);
    BufferApplySpec spec = {
        .delete_length = buffer_total_bytes(slot->buf),
        .text = content,
    };
    ExecStatus status = buffer_apply_edit(slot->buf, spec, nullptr);
    if (status != STATUS_OK) {
        if (created) {
            static_cast(void, ws_close_buffer(workspace, id, true));
        }
        return status;
    }
    buffer_mark_saved(slot->buf);
    return ws_show_opened(workspace, session_focus(workspace->session), id);
}

/**
 * execute :plugins by opening or updating the *plugins* status buffer.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return success status STATUS_OK, or an allocation or buffer error.
 */
static ExecStatus cmd_plugins(void* user_data, const ExCmdCtx* context) {
    static_cast(void, context);
    Workspace* workspace = static_cast(Workspace*, user_data);
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &text));
    ExecStatus status = plugin_mgr_format(workspace, text);
    if (status == STATUS_OK) {
        status = show_plugins_buf(workspace, byte_buffer_slice(text));
    }
    byte_buffer_destroy(text);
    return status;
}

/**
 * execute :plugin-load <path> loading a .rb file or plugin directory.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return success status STATUS_OK, or an I/O, invalid, not-found, or script error.
 */
static ExecStatus cmd_plugin_load(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    return plugin_mgr_load_path(
        workspace, context->scratch, context->command->args[0], PLUGIN_AUTHOR_FILE
    );
}

/**
 * execute :plugin-unload <name> removing a loaded or errored plugin.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return success status STATUS_OK, or a not-found or conflict error.
 */
static ExecStatus cmd_plugin_unload(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    ExecStatus status = plugin_mgr_unload(workspace, context->command->args[0]);
    if (status == STATUS_ERR_NOT_FOUND) {
        ws_set_error(workspace, "unknown plugin");
    }
    return status;
}

/**
 * execute :plugin-reload <name> unloading and reloading a plugin from disk.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return success status STATUS_OK, or a not-found, invalid, conflict, or script error.
 */
static ExecStatus cmd_plugin_reload(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    ExecStatus status = plugin_mgr_reload(workspace, context->scratch, context->command->args[0]);
    if (status == STATUS_ERR_NOT_FOUND) {
        ws_set_error(workspace, "unknown plugin");
    }
    return status;
}

/**
 * register :plugins, :plugin-load, :plugin-unload, and :plugin-reload commands.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the commands.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_cmds_register(CommandRegistry* registry, Workspace* workspace) {
    assert(registry != nullptr);
    assert(workspace != nullptr);
    CmdSpec list_spec = {
        .name = SLICE_LIT("plugins"),
        .min_args = 0U,
        .max_args = 0U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = SLICE_LIT("usage: :plugins"),
        .complete_kind = EX_ARG_NONE,
        .run = cmd_plugins,
        .context = workspace,
        .is_dynamic = false,
    };
    TRY(cmd_reg_add(registry, &list_spec));
    CmdSpec load_spec = {
        .name = SLICE_LIT("plugin-load"),
        .min_args = 1U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = SLICE_LIT("usage: :plugin-load <path>"),
        .complete_kind = EX_ARG_PATH,
        .run = cmd_plugin_load,
        .context = workspace,
        .is_dynamic = false,
    };
    TRY(cmd_reg_add(registry, &load_spec));
    CmdSpec unload_spec = {
        .name = SLICE_LIT("plugin-unload"),
        .min_args = 1U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = SLICE_LIT("usage: :plugin-unload <name>"),
        .complete_kind = EX_ARG_NONE,
        .run = cmd_plugin_unload,
        .context = workspace,
        .is_dynamic = false,
    };
    TRY(cmd_reg_add(registry, &unload_spec));
    CmdSpec reload_spec = {
        .name = SLICE_LIT("plugin-reload"),
        .min_args = 1U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = SLICE_LIT("usage: :plugin-reload <name>"),
        .complete_kind = EX_ARG_NONE,
        .run = cmd_plugin_reload,
        .context = workspace,
        .is_dynamic = false,
    };
    return cmd_reg_add(registry, &reload_spec);
}

/**
 * load a single discovered plugin entry if it matches *.rb or <dir>/init.rb.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for filesystem calls.
 * @param plugins_dir directory being scanned.
 * @param name entry basename inside plugins_dir.
 * @param is_dir true when entry is a directory.
 * @return success status STATUS_OK when skipped or loaded, or the load error status.
 */
[[nodiscard]] static ExecStatus load_entry(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice plugins_dir,
    ByteSlice name,
    bool is_dir
) {
    if (!is_dir && !has_rb_suffix(name)) {
        return STATUS_OK;
    }
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &path));
    ExecStatus status = byte_buffer_append(path, plugins_dir);
    if (status == STATUS_OK) {
        status = byte_buffer_append(path, SLICE_LIT("/"));
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(path, name);
    }
    if (status == STATUS_OK && is_dir) {
        status = byte_buffer_append(path, SLICE_LIT("/init.rb"));
        FsKind kind = FS_KIND_NONE;
        if (status == STATUS_OK) {
            status = fs_path_kind(scratch, byte_buffer_slice(path), &kind);
        }
        if (status == STATUS_ERR_NOT_FOUND) {
            byte_buffer_destroy(path);
            return STATUS_OK;
        }
        if (status == STATUS_OK && kind != FS_KIND_FILE) {
            byte_buffer_destroy(path);
            return STATUS_OK;
        }
    }
    if (status == STATUS_OK) {
        status =
            plugin_mgr_load_path(workspace, scratch, byte_buffer_slice(path), PLUGIN_AUTHOR_FILE);
    }
    byte_buffer_destroy(path);
    return status;
}

/**
 * discover and load sorted *.rb files and <subdir>/init.rb plugins inside plugins_dir.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for directory listing and file reads.
 * @param plugins_dir directory path containing plugin files or subdirectories.
 * @return success status STATUS_OK on success or absent directory, STATUS_ERR_OOM on OOM, or
 * first error.
 */
[[nodiscard]] ExecStatus script_bridge_discover_dir(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice plugins_dir
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    if (!script_supported() || plugins_dir.len == 0U) {
        return STATUS_OK;
    }
    FsKind kind = FS_KIND_NONE;
    ExecStatus status = fs_path_kind(scratch, plugins_dir, &kind);
    if (status != STATUS_OK || kind != FS_KIND_DIR) {
        return STATUS_OK;
    }
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &names));
    status = byte_buffer_create(workspace->allocator, 0U, &entries);
    if (status == STATUS_OK) {
        status = fs_list_dir(scratch, plugins_dir, names, entries);
    }
    ExecStatus first_err = STATUS_OK;
    if (status == STATUS_OK) {
        ByteSlice raw_names = byte_buffer_slice(names);
        ByteSlice raw_entries = byte_buffer_slice(entries);
        u64 count = raw_entries.len / sizeof(FsDirEntry);
        for (u64 idx = 0U; idx < count; idx += 1U) {
            FsDirEntry entry = { 0 };
            memcpy(&entry, raw_entries.ptr + idx * sizeof(FsDirEntry), sizeof(FsDirEntry));
            ByteSlice entry_name = slice_from_parts(raw_names.ptr + entry.name_off, entry.name_len);
            ExecStatus load_st =
                load_entry(workspace, scratch, plugins_dir, entry_name, entry.is_dir);
            if (load_st == STATUS_ERR_OOM) {
                first_err = STATUS_ERR_OOM;
                break;
            }
            if (load_st != STATUS_OK && first_err == STATUS_OK) {
                first_err = load_st;
            }
        }
    } else if (status == STATUS_ERR_OOM) {
        first_err = STATUS_ERR_OOM;
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    return first_err;
}

/**
 * replace path with a name inside the configuration directory.
 *
 * @param path destination, cleared first.
 * @param cfg_dir configuration directory ending in a slash.
 * @param leaf entry name.
 * @return success or an allocation error.
 */
[[nodiscard]] static ExecStatus config_entry(ByteBuffer* path, ByteSlice cfg_dir, ByteSlice leaf) {
    byte_buffer_clear(path);
    TRY(byte_buffer_append(path, cfg_dir));
    return byte_buffer_append(path, leaf);
}

/**
 * report whether a path is a directory, following a symlink.
 *
 * @param scratch temporary arena for filesystem calls.
 * @param path candidate path.
 * @param out_is_dir destination for the result, false for anything unreadable.
 * @return success or an allocation error.
 */
[[nodiscard]] static ExecStatus is_folder(Arena* scratch, ByteBuffer* path, bool* out_is_dir) {
    *out_is_dir = false;
    FsKind kind = FS_KIND_NONE;
    ExecStatus status = fs_path_kind(scratch, byte_buffer_slice(path), &kind);
    if (status == STATUS_OK && kind == FS_KIND_SYMLINK) {
        ByteBuffer* real = nullptr;
        TRY(byte_buffer_create(byte_buffer_allocator(path), 0U, &real));
        status = fs_resolve_path(scratch, byte_buffer_slice(path), real);
        if (status == STATUS_OK) {
            status = fs_path_kind(scratch, byte_buffer_slice(real), &kind);
        }
        byte_buffer_destroy(real);
    }
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    *out_is_dir = status == STATUS_OK && kind == FS_KIND_DIR;
    return STATUS_OK;
}

/**
 * define a snippet per file in the snippets folder, if there is one. an absent
 * folder does not start the runtime, and Ruby reads the location itself so no
 * path is spliced into source.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for filesystem calls.
 * @param folder path of the snippets folder.
 * @return success, or a runtime, script, or allocation error.
 */
[[nodiscard]] static ExecStatus load_snippets(
    Workspace* workspace,
    Arena* scratch,
    ByteBuffer* folder
) {
    bool present = false;
    TRY(is_folder(scratch, folder, &present));
    if (!present) {
        return STATUS_OK;
    }
    TRY(script_ensure_bridge(workspace));
    workspace->script->loading_folder = true;
    const ExecStatus status = script_vm_eval(
        workspace->script->vm, SLICE_LIT("Novus.snippet_dir(\"#{Novus.config_dir}/snippets\")")
    );
    workspace->script->loading_folder = false;
    return status;
}

/**
 * load init.rb from the configuration directory, if it is a regular file.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for filesystem calls.
 * @param path path of init.rb.
 * @return success when absent or loaded, or the load error.
 */
[[nodiscard]] static ExecStatus load_init(
    Workspace* workspace,
    Arena* scratch,
    const ByteBuffer* path
) {
    FsKind kind = FS_KIND_NONE;
    TRY(fs_path_kind(scratch, byte_buffer_slice(path), &kind));
    if (kind != FS_KIND_FILE) {
        return STATUS_OK;
    }
    return plugin_mgr_load_path(workspace, scratch, byte_buffer_slice(path), SCRIPT_AUTHOR_USER);
}

/**
 * run the three startup stages so that later definitions override earlier ones.
 * a failing stage does not stop the next one, except when memory runs out.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for filesystem calls.
 * @param cfg_dir configuration directory ending in a slash.
 * @param path working buffer for the stage paths.
 * @return success status STATUS_OK, STATUS_ERR_OOM on OOM, or the first stage error.
 */
[[nodiscard]] static ExecStatus load_stages(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice cfg_dir,
    ByteBuffer* path
) {
    TRY(config_entry(path, cfg_dir, SLICE_LIT("snippets")));
    const ExecStatus snippet_st = load_snippets(workspace, scratch, path);
    if (snippet_st == STATUS_ERR_OOM) {
        return snippet_st;
    }
    TRY(config_entry(path, cfg_dir, SLICE_LIT("plugins")));
    const ExecStatus plugin_st =
        script_bridge_discover_dir(workspace, scratch, byte_buffer_slice(path));
    if (plugin_st == STATUS_ERR_OOM) {
        return plugin_st;
    }
    TRY(config_entry(path, cfg_dir, SLICE_LIT("init.rb")));
    const ExecStatus init_st = load_init(workspace, scratch, path);
    if (init_st == STATUS_ERR_OOM) {
        return init_st;
    }
    if (snippet_st != STATUS_OK) {
        return snippet_st;
    }
    if (plugin_st != STATUS_OK) {
        return plugin_st;
    }
    return init_st;
}

/**
 * load the snippets folder, the startup plugins, and then init.rb from the user
 * config directory.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena used for path resolution and file reads.
 * @return success status STATUS_OK, STATUS_ERR_OOM on OOM, or the first stage error.
 */
[[nodiscard]] ExecStatus script_bridge_load_startup(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    if (!script_supported()) {
        return STATUS_OK;
    }
    ByteBuffer* cfg_dir = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &cfg_dir));
    ByteBuffer* path = nullptr;
    ExecStatus status = fs_config_dir(cfg_dir);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0U, &path);
    }
    if (status == STATUS_OK) {
        status = load_stages(workspace, scratch, byte_buffer_slice(cfg_dir), path);
    } else if (status == STATUS_ERR_NOT_FOUND) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(path);
    byte_buffer_destroy(cfg_dir);
    return status;
}

/**
 * return the display label for a PluginState value.
 *
 * @param state plugin lifecycle state.
 * @return uppercase static status label.
 */
static ByteSlice state_label(PluginState state) {
    switch (state) {
    case PLUGIN_LOADING:
        return SLICE_LIT("LOADING");
    case PLUGIN_LOADED:
        return SLICE_LIT("LOADED");
    case PLUGIN_ERROR:
        return SLICE_LIT("ERROR");
    }
    return SLICE_LIT("UNKNOWN");
}

/**
 * format one plugin snapshot line and optional error detail line into out.
 *
 * @param out destination byte buffer.
 * @param info plugin snapshot to format.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_row(ByteBuffer* out, const PluginInfo* info) {
    TRY(byte_buffer_append(out, SLICE_LIT("  ")));
    TRY(byte_buffer_append(out, info->name));
    TRY(byte_buffer_append(out, SLICE_LIT(" v")));
    TRY(byte_buffer_append(out, info->version));
    TRY(byte_buffer_append(out, SLICE_LIT(" [")));
    TRY(byte_buffer_append(out, state_label(info->state)));
    TRY(byte_buffer_append(out, SLICE_LIT("] cmds=")));
    TRY(plugin_put_u32(out, info->cmd_count));
    TRY(byte_buffer_append(out, SLICE_LIT(" hooks=")));
    TRY(plugin_put_u32(out, info->hook_count));
    TRY(byte_buffer_append(out, SLICE_LIT(" maps=")));
    TRY(plugin_put_u32(out, info->map_count));
    if (info->source.len > 0U) {
        TRY(byte_buffer_append(out, SLICE_LIT(" ")));
        TRY(byte_buffer_append(out, info->source));
    }
    TRY(byte_buffer_append(out, SLICE_LIT("\n")));
    if (info->state == PLUGIN_ERROR && info->last_err.len > 0U) {
        TRY(byte_buffer_append(out, SLICE_LIT("    error: ")));
        TRY(byte_buffer_append(out, info->last_err));
        TRY(byte_buffer_append(out, SLICE_LIT("\n")));
    }
    return STATUS_OK;
}

/**
 * format the [plugins] summary section into out.
 *
 * @param workspace non-null workspace handle.
 * @param out destination byte buffer appended with formatted plugin rows.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_format(const Workspace* workspace, ByteBuffer* out) {
    assert(workspace != nullptr);
    assert(out != nullptr);
    const PluginManager* mgr = nullptr;
    if (workspace->script != nullptr) {
        mgr = workspace->script->plugins;
    }
    u32 count = plugin_mgr_count(mgr);
    TRY(byte_buffer_append(out, SLICE_LIT("[plugins]\n")));
    TRY(byte_buffer_append(out, SLICE_LIT("count: ")));
    TRY(plugin_put_u32(out, count));
    TRY(byte_buffer_append(out, SLICE_LIT("\n")));
    for (u32 idx = 0U; idx < count; idx += 1U) {
        PluginInfo info = { 0 };
        if (plugin_mgr_info_at(mgr, idx, &info)) {
            TRY(format_row(out, &info));
        }
    }
    return STATUS_OK;
}

/**
 * format the [plugins] summary section for :inspect.
 *
 * @param workspace non-null workspace handle.
 * @param out destination byte buffer appended with formatted plugin rows.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus script_bridge_format_plugins(const Workspace* workspace, ByteBuffer* out) {
    return plugin_mgr_format(workspace, out);
}

/**
 * append an unsigned 32-bit integer formatted in base 10.
 *
 * @param out destination byte buffer.
 * @param value integer value to format.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus plugin_put_u32(ByteBuffer* out, u32 value) {
    u8 rev[U32_MAX_DIGITS];
    u32 count = 0U;
    do {
        rev[count] = u8_from_u64(static_cast(u64, '0') + static_cast(u64, value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    u8 ordered[U32_MAX_DIGITS];
    for (u32 idx = 0U; idx < count; idx += 1U) {
        ordered[idx] = rev[count - 1U - idx];
    }
    return byte_buffer_append(out, slice_from_parts(ordered, count));
}
