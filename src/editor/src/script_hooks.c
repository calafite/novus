/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "script_bridge.h"
#include "script_internal.h"

#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex_internal.h"
#include "keymap.h"
#include "picker.h"
#include "plugin_mgr.h"
#include "script/script.h"
#include "script/script_port.h"
#include "workspace_internal.h"

#include <stdio.h>

/**
 * find a saved script keymap node by its internal dynamic command name.
 *
 * @param bridge active script bridge state.
 * @param name internal dynamic command name slice.
 * @return matching node, or null when absent.
 */
static ScriptMapNode* find_map_by_cmd(ScriptBridge* bridge, ByteSlice name) {
    for (ScriptMapNode* node = bridge->maps; node != nullptr; node = node->next) {
        if (node->cmd_name == nullptr) {
            continue;
        }
        if (slice_eq(byte_buffer_slice(node->cmd_name), name)) {
            return node;
        }
    }
    return nullptr;
}

/**
 * dispatch a keymap-bound Ruby callback through the internal dynamic command.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return status returned by script_vm_invoke, or STATUS_ERR_NOT_FOUND when missing.
 */
static ExecStatus run_script_map(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->vm == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    ScriptMapNode* node = find_map_by_cmd(bridge, context->command->name);
    if (node == nullptr || node->callback_id == 0U) {
        return STATUS_ERR_NOT_FOUND;
    }
    return script_vm_invoke(bridge->vm, node->callback_id, slice_empty());
}

/**
 * free all heap buffers attached to a ScriptMapNode and delete the node.
 *
 * @param allocator owning allocator for node and its buffers.
 * @param node map node to destroy.
 */
static void free_map_node(Allocator allocator, ScriptMapNode* node) {
    byte_buffer_destroy(node->prev_cmd);
    byte_buffer_destroy(node->cmd_name);
    allocator_delete(allocator, ScriptMapNode, node);
}

/**
 * capture the current binding for (map, chord) into node before overwriting it.
 *
 * @param workspace active workspace owning the keymap.
 * @param allocator allocator backing any saved command text copy.
 * @param map resolved target keymap table.
 * @param chord resolved target key chord.
 * @param node destination node receiving the saved binding snapshot.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus save_prev_binding(
    const Workspace* workspace,
    Allocator allocator,
    KeymapId map,
    KeyChord chord,
    ScriptMapNode* node
) {
    KeyLookupResult prev = keymap_lookup_binding(&workspace->keymap, map, chord);
    node->map = map;
    node->chord = chord;
    node->had_prev = prev.action != ACT_NONE;
    node->prev_action = prev.action;
    if (prev.action != ACT_EX_COMMAND || prev.command.len == 0U) {
        return STATUS_OK;
    }
    TRY(byte_buffer_create(allocator, prev.command.len, &node->prev_cmd));
    return byte_buffer_append(node->prev_cmd, prev.command);
}

/**
 * register an internal dynamic command for a Ruby keymap callback and bind chord to it.
 *
 * removes the internal command if keymap binding fails.
 *
 * @param workspace active workspace owning command registry and keymap.
 * @param allocator allocator backing the saved internal command name.
 * @param map_id unique mapping identifier formatted into the command name.
 * @param node map node holding target map, chord, and callback id.
 * @return success status STATUS_OK, or a conflict, overflow, or allocation error.
 */
[[nodiscard]] static ExecStatus bind_map_callback(
    Workspace* workspace,
    Allocator allocator,
    u32 map_id,
    ScriptMapNode* node
) {
    char cmd_buf[32];
    int len = snprintf(cmd_buf, sizeof(cmd_buf), ":__rb_map_%u", map_id);
    if (len <= 1 || static_cast(u64, len) >= sizeof(cmd_buf)) {
        return STATUS_ERR_OVERFLOW;
    }
    ByteSlice bind_text =
        slice_from_parts(reinterpret_cast(const u8*, cmd_buf), static_cast(u64, len));
    ByteSlice cmd_name = slice_drop(bind_text, 1U);
    TRY(byte_buffer_create(allocator, cmd_name.len, &node->cmd_name));
    TRY(byte_buffer_append(node->cmd_name, cmd_name));
    CmdSpec spec = {
        .name = byte_buffer_slice(node->cmd_name),
        .flags = EX_CMD_RAW_TAIL,
        .run = run_script_map,
        .context = workspace,
        .is_dynamic = true,
    };
    TRY(cmd_reg_replace(workspace->commands, &spec));
    ExecStatus status = keymap_bind_command(&workspace->keymap, node->map, node->chord, bind_text);
    if (status != STATUS_OK) {
        static_cast(void, cmd_reg_remove(workspace->commands, byte_buffer_slice(node->cmd_name)));
    }
    return status;
}

/**
 * bind a mode and key chord to an ex command or Ruby callback, saving prior state.
 *
 * @param context workspace handle.
 * @param spec validated mode, key, and command or callback descriptor.
 * @param out_map_id non-null output receiving the assigned mapping id.
 * @return success status STATUS_OK, or an invalid, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus script_bridge_map_key(
    void* context,
    const ScriptKeySpec* spec,
    u32* out_map_id
) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || spec == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (out_map_id == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (spec->mode.len == 0U || spec->key.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    if (spec->callback_id == 0U && spec->command.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    if (bridge->next_map_id == 0U) {
        return STATUS_ERR_OVERFLOW;
    }
    KeymapId base_map = KEYMAP_NORMAL;
    if (!keymap_id_from_name(spec->mode, &base_map)) {
        return STATUS_ERR_INVALID;
    }
    KeymapId target_map = KEYMAP_NORMAL;
    KeyChord chord = { 0 };
    if (!keymap_parse_lhs(base_map, spec->key, &target_map, &chord)) {
        return STATUS_ERR_INVALID;
    }
    ScriptMapNode* node = nullptr;
    TRY(allocator_new(bridge->allocator, ScriptMapNode, &node));
    node->id = bridge->next_map_id;
    node->callback_id = spec->callback_id;
    ExecStatus status = save_prev_binding(workspace, bridge->allocator, target_map, chord, node);
    if (status == STATUS_OK && spec->callback_id != 0U) {
        status = bind_map_callback(workspace, bridge->allocator, node->id, node);
    } else if (status == STATUS_OK) {
        status = keymap_bind_command(&workspace->keymap, target_map, chord, spec->command);
    }
    if (status != STATUS_OK) {
        free_map_node(bridge->allocator, node);
        return status;
    }
    bridge->next_map_id += 1U;
    node->next = bridge->maps;
    bridge->maps = node;
    u32 active_id = plugin_mgr_active_id(bridge->plugins);
    if (active_id != 0U) {
        ExecStatus track_st = plugin_mgr_track_map(bridge->plugins, active_id, node->id);
        if (track_st != STATUS_OK) {
            node->callback_id = 0U;
            script_bridge_unmap_key(context, node->id);
            return track_st;
        }
    }
    *out_map_id = node->id;
    return STATUS_OK;
}

/**
 * restore the prior key binding and release any internal command or callback root.
 *
 * @param context workspace handle.
 * @param map_id mapping identifier returned by script_bridge_map_key.
 */
void script_bridge_unmap_key(void* context, u32 map_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || map_id == 0U) {
        return;
    }
    ScriptMapNode** link = &bridge->maps;
    while (*link != nullptr && (*link)->id != map_id) {
        link = &(*link)->next;
    }
    ScriptMapNode* node = *link;
    if (node == nullptr) {
        return;
    }
    *link = node->next;
    if (!node->had_prev) {
        static_cast(void, keymap_unbind(&workspace->keymap, node->map, node->chord));
    } else if (node->prev_action == ACT_EX_COMMAND) {
        static_cast(
            void, keymap_bind_command(
                      &workspace->keymap, node->map, node->chord, byte_buffer_slice(node->prev_cmd)
                  )
        );
    } else {
        static_cast(
            void, keymap_bind(&workspace->keymap, node->map, node->chord, node->prev_action)
        );
    }
    if (node->cmd_name != nullptr) {
        static_cast(void, cmd_reg_remove(workspace->commands, byte_buffer_slice(node->cmd_name)));
    }
    if (node->callback_id != 0U) {
        script_vm_release_callback(bridge->vm, node->callback_id);
    }
    free_map_node(bridge->allocator, node);
}

/**
 * populate and open a script-backed fuzzy picker from host item descriptors.
 *
 * @param context workspace handle.
 * @param items optional array of item descriptors when count is nonzero.
 * @param count number of entries in items.
 * @param callback_id nonzero VM callback id transferred to picker on success.
 * @return success status STATUS_OK, or an overflow or allocation error.
 */
[[nodiscard]] ExecStatus script_bridge_open_picker(
    void* context,
    const ScriptPickItem* items,
    u32 count,
    u32 callback_id
) {
    Workspace* workspace = static_cast(Workspace*, context);
    if (count > 0U && items == nullptr) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* strings = nullptr;
    ByteBuffer* entries = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &strings));
    ExecStatus status = byte_buffer_create(workspace->allocator, 0U, &entries);
    for (u32 index = 0U; status == STATUS_OK && index < count; index += 1U) {
        PickerItemSpec spec = {
            .label = items[index].label,
            .path = items[index].path,
            .value = items[index].value,
            .line = items[index].line,
        };
        status = picker_push_spec(strings, entries, &spec);
    }
    if (status == STATUS_OK) {
        status = picker_open_script(workspace, &strings, &entries, callback_id);
    }
    byte_buffer_destroy(strings);
    byte_buffer_destroy(entries);
    return status;
}

/**
 * invoke the Ruby callback for an accepted script picker item and release its GC root.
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
) {
    if (workspace == nullptr || callback_id == 0U) {
        return STATUS_OK;
    }
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->vm == nullptr) {
        return STATUS_OK;
    }
    ExecStatus status = script_vm_invoke(bridge->vm, callback_id, value);
    script_vm_release_callback(bridge->vm, callback_id);
    return status;
}

/**
 * release the GC root for a cancelled or closed script picker callback.
 *
 * @param workspace workspace handle, or null for a no-op.
 * @param callback_id callback identifier assigned when opening the script picker.
 */
void script_bridge_pick_cancel(Workspace* workspace, u32 callback_id) {
    if (workspace == nullptr || callback_id == 0U) {
        return;
    }
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->vm == nullptr) {
        return;
    }
    script_vm_release_callback(bridge->vm, callback_id);
}

/**
 * release all saved keymap restore nodes attached to bridge.
 *
 * @param bridge active script bridge state being destroyed.
 */
void script_maps_destroy(ScriptBridge* bridge) {
    ScriptMapNode* map_node = bridge->maps;
    while (map_node != nullptr) {
        ScriptMapNode* next = map_node->next;
        free_map_node(bridge->allocator, map_node);
        map_node = next;
    }
    bridge->maps = nullptr;
}
