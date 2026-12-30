/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * metadata snapshot describing a live buffer exposed to scripting.
 */
typedef struct {
    u32 id;
    u64 bytes;
    u64 lines;
    bool dirty;
} ScriptBufferInfo;

/**
 * directed byte selection range exchanged with the scripting runtime.
 */
typedef struct {
    u64 anchor;
    u64 head;
} ScriptSelection;

/**
 * workspace lifecycle event payload delivered to Ruby event callbacks.
 */
typedef struct {
    ByteSlice kind;
    u32 buffer_id;
    u32 view_id;
    ByteSlice path;
} ScriptEvent;

/**
 * single pre-edit byte replacement submitted inside a script transaction.
 */
typedef struct {
    u64 start;
    u64 end;
    ByteSlice text;
} ScriptTextEdit;

/**
 * specification for binding a mode and key chord to an ex command or Ruby callback.
 */
typedef struct {
    ByteSlice mode;
    ByteSlice key;
    ByteSlice command;
    u32 callback_id;
} ScriptKeySpec;

/**
 * metadata identifying a Ruby plugin declared with Novus.plugin.
 */
typedef struct {
    ByteSlice name;
    ByteSlice version;
    ByteSlice description;
} ScriptPluginMeta;

/**
 * single candidate item passed from Ruby into the host fuzzy picker.
 */
typedef struct {
    ByteSlice label;
    ByteSlice value;
    ByteSlice path;
    u32 line;
} ScriptPickItem;

/**
 * buffer inspection and editing callbacks exposed to the scripting runtime.
 *
 * passing buffer_id zero targets the currently focused buffer.
 */
typedef struct {
    ExecStatus (*info)(void* context, u32 buffer_id, ScriptBufferInfo* out_info);
    ExecStatus (*list_ids)(void* context, ByteBuffer* out_ids);
    ExecStatus (*text)(void* context, u32 buffer_id, Allocator allocator, ByteBuffer* out_text);
    ExecStatus (*path)(void* context, u32 buffer_id, ByteBuffer* out_path);
    ExecStatus (*line_text)(void* context, u32 buffer_id, u64 line_idx, ByteBuffer* out_text);
    ExecStatus (*slice)(void* context, u32 buffer_id, ByteRange range, ByteBuffer* out_text);
    ExecStatus (*apply_edits)(void* context, u32 buffer_id, const ScriptTextEdit* edits, u32 count);
    ExecStatus (*save)(void* context, u32 buffer_id, bool force, ByteSlice* out_error);
    ExecStatus (*open_file)(void* context, ByteSlice path, u32* out_buf_id);
    ExecStatus (*language)(void* context, u32 buffer_id, ByteBuffer* out_name);
} ScriptBufferPort;

/**
 * view focus, cursor, and selection callbacks exposed to the scripting runtime.
 *
 * passing view_id zero targets the currently focused view.
 */
typedef struct {
    u32 (*focused_view_id)(void* context);
    u32 (*view_buffer_id)(void* context, u32 view_id);
    ExecStatus (*selections)(void* context, u32 view_id, ByteBuffer* out_sels);
    ExecStatus (*set_selections)(
        void* context,
        u32 view_id,
        const ScriptSelection* sels,
        u32 count
    );
    u64 (*cursor_offset)(void* context, u32 view_id);
    ExecStatus (*set_cursor)(void* context, u32 view_id, u64 offset);
} ScriptViewPort;

/**
 * command execution, registration, and event subscription callbacks.
 */
typedef struct {
    ExecStatus (*run_ex)(void* context, ByteSlice command);
    ExecStatus (*register_command)(void* context, ByteSlice name, u32 callback_id);
    ExecStatus (*subscribe_event)(void* context, ByteSlice event_name, u32 callback_id);
    ExecStatus (*map_key)(void* context, const ScriptKeySpec* spec, u32* out_map_id);
    void (*unmap_key)(void* context, u32 map_id);
    ExecStatus (*local_time)(void* context, ByteSlice format, ByteBuffer* out_text);
    ExecStatus (*read_file)(void* context, ByteSlice path, ByteBuffer* out_text);
    ExecStatus (*list_dir)(void* context, ByteSlice path, ByteBuffer* out_names);
    ExecStatus (*path_language)(void* context, ByteSlice path, ByteBuffer* out_name);
    ExecStatus (*config_dir)(void* context, ByteBuffer* out_path);
} ScriptHostPort;

/**
 * message reporting, scratch buffer, and picker presentation callbacks.
 */
typedef struct {
    void (*post_message)(void* context, ByteSlice text);
    void (*post_error)(void* context, ByteSlice text);
    ExecStatus (*open_scratch)(void* context, ByteSlice title, ByteSlice text, u32* out_buf_id);
    ExecStatus (*open_picker)(
        void* context,
        const ScriptPickItem* items,
        u32 count,
        u32 callback_id
    );
} ScriptUiPort;

/**
 * named plugin option assignment passed from Ruby into the host.
 */
typedef struct {
    ByteSlice name;
    ByteSlice key;
    ByteSlice value;
} ScriptPluginOpt;

/**
 * plugin lifecycle, sandboxed loading, and option callbacks exposed to scripting.
 */
typedef struct {
    ExecStatus (*begin)(void* context, const ScriptPluginMeta* meta, u32* out_plugin_id);
    void (*end)(void* context, u32 plugin_id, bool ok, ByteSlice error);
    ExecStatus (*require_rel)(void* context, ByteSlice rel_path);
    ExecStatus (*add_unload)(void* context, u32 plugin_id, u32 callback_id);
    ExecStatus (*set_option)(void* context, u32 plugin_id, ByteSlice key, ByteSlice value);
    ExecStatus (*get_option)(void* context, u32 plugin_id, ByteSlice key, ByteBuffer* out_value);
    ExecStatus (*set_named_opt)(void* context, const ScriptPluginOpt* opt);
} ScriptPluginPort;

/**
 * one snippet definition offered by a script.
 */
typedef struct {
    ByteSlice name;
    ByteSlice lang;
    ByteSlice detail;
    u32 callback_id;
} ScriptSnippetSpec;

/**
 * snippet registration callbacks. a successful add transfers the callback to the
 * host, which releases it when the definition is replaced or removed.
 */
typedef struct {
    ExecStatus (*add)(void* context, const ScriptSnippetSpec* spec, u32* out_id);
    ExecStatus (*add_many)(
        void* context,
        const ScriptSnippetSpec* specs,
        u32 count,
        u32* out_ids,
        u32* out_old_callbacks
    );
    void (*remove)(void* context, u32 snippet_id);
} ScriptSnippetPort;

/**
 * hexagonal adapter connecting a ScriptVm to its embedding host.
 */
typedef struct {
    void* context;
    ScriptBufferPort buffer;
    ScriptViewPort view;
    ScriptHostPort host;
    ScriptUiPort ui;
    ScriptPluginPort plugin;
    ScriptSnippetPort snippet;
} ScriptPort;

/**
 * return true when every callback in the buffer sub-port is populated.
 */
[[nodiscard]] static inline bool script_buffer_valid(ScriptBufferPort port) {
    if (port.info == nullptr || port.list_ids == nullptr) {
        return false;
    }
    if (port.text == nullptr || port.path == nullptr) {
        return false;
    }
    if (port.line_text == nullptr || port.slice == nullptr) {
        return false;
    }
    if (port.apply_edits == nullptr || port.save == nullptr) {
        return false;
    }
    return port.open_file != nullptr && port.language != nullptr;
}

/**
 * return true when every callback in the view sub-port is populated.
 */
[[nodiscard]] static inline bool script_view_valid(ScriptViewPort port) {
    if (port.focused_view_id == nullptr || port.view_buffer_id == nullptr) {
        return false;
    }
    if (port.selections == nullptr || port.set_selections == nullptr) {
        return false;
    }
    return port.cursor_offset != nullptr && port.set_cursor != nullptr;
}

/**
 * return true when every callback in the host sub-port is populated.
 */
[[nodiscard]] static inline bool script_host_valid(ScriptHostPort port) {
    if (port.run_ex == nullptr || port.register_command == nullptr) {
        return false;
    }
    if (port.subscribe_event == nullptr || port.map_key == nullptr) {
        return false;
    }
    if (port.unmap_key == nullptr || port.local_time == nullptr) {
        return false;
    }
    if (port.read_file == nullptr || port.list_dir == nullptr) {
        return false;
    }
    return port.path_language != nullptr && port.config_dir != nullptr;
}

/**
 * return true when every callback in the ui sub-port is populated.
 */
[[nodiscard]] static inline bool script_ui_valid(ScriptUiPort port) {
    if (port.post_message == nullptr || port.post_error == nullptr) {
        return false;
    }
    return port.open_scratch != nullptr && port.open_picker != nullptr;
}

/**
 * return true when every callback in the plugin sub-port is populated.
 */
[[nodiscard]] static inline bool script_plugin_valid(ScriptPluginPort port) {
    if (port.begin == nullptr || port.end == nullptr) {
        return false;
    }
    if (port.require_rel == nullptr || port.add_unload == nullptr) {
        return false;
    }
    if (port.set_option == nullptr || port.get_option == nullptr) {
        return false;
    }
    return port.set_named_opt != nullptr;
}

/**
 * return true when all six scripting sub-ports have every required callback bound.
 */
[[nodiscard]] static inline bool script_port_valid(ScriptPort port) {
    if (!script_buffer_valid(port.buffer) || !script_view_valid(port.view)) {
        return false;
    }
    bool no_snippet_add = port.snippet.add == nullptr;
    bool no_snippet_batch = port.snippet.add_many == nullptr;
    bool no_snippet_remove = port.snippet.remove == nullptr;
    if (no_snippet_add || no_snippet_batch) {
        return false;
    }
    if (no_snippet_remove) {
        return false;
    }
    if (!script_host_valid(port.host) || !script_ui_valid(port.ui)) {
        return false;
    }
    return script_plugin_valid(port.plugin);
}
