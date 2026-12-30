/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"
#include "keymap.h"
#include "plugin_mgr.h"
#include "script/script.h"
#include "script/script_port.h"
#include "workspace.h"
#include "ws_bus.h"

typedef struct ScriptCmdNode {
    struct ScriptCmdNode* next;
    ByteBuffer* name;
    u32 callback_id;
    u32 owner_id;
} ScriptCmdNode;

typedef struct ScriptEvtNode {
    struct ScriptEvtNode* next;
    Workspace* workspace;
    WsEventKind kind;
    u32 sub_id;
    u32 callback_id;
} ScriptEvtNode;

typedef struct ScriptMapNode {
    struct ScriptMapNode* next;
    u32 id;
    KeymapId map;
    KeyChord chord;
    bool had_prev;
    Action prev_action;
    ByteBuffer* prev_cmd;
    ByteBuffer* cmd_name;
    u32 callback_id;
} ScriptMapNode;

typedef struct ScriptBridge {
    Allocator allocator;
    ScriptVm* vm;
    PluginManager* plugins;
    ScriptCmdNode* cmds;
    ScriptEvtNode* events;
    ScriptMapNode* maps;
    u32 next_map_id;
    bool loading_folder;
} ScriptBridge;

/**
 * lazily allocate workspace->script, its PluginManager, and its embedded ScriptVm.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus script_ensure_bridge(Workspace* workspace);

/**
 * remove a dynamic script command, unlink its node, and release its VM callback root.
 *
 * @param workspace non-null workspace handle.
 * @param name primary command name slice to remove.
 */
void script_cmd_remove(Workspace* workspace, ByteSlice name);

/**
 * unsubscribe a script event hook, unlink its node, and release its VM callback root.
 *
 * @param workspace non-null workspace handle.
 * @param sub_id workspace bus subscription identifier to remove.
 */
void script_event_remove(Workspace* workspace, u32 sub_id);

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
);

/**
 * restore the prior key binding and release any internal command or callback root.
 *
 * @param context workspace handle.
 * @param map_id mapping identifier returned by script_bridge_map_key.
 */
void script_bridge_unmap_key(void* context, u32 map_id);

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
);

/**
 * release all saved keymap restore nodes attached to bridge.
 *
 * @param bridge active script bridge state being destroyed.
 */
void script_maps_destroy(ScriptBridge* bridge);
