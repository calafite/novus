/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * buffer inspection and editing callbacks exposed to the scripting runtime.
 */
typedef struct {
    ExecStatus (*text)(void* context, Allocator allocator, ByteBuffer* out_text);
    ExecStatus (*path)(void* context, ByteBuffer* out_path);
    u64 (*line_count)(void* context);
    ExecStatus (*insert)(void* context, u64 offset, ByteSlice text);
    ExecStatus (*remove)(void* context, u64 start, u64 length);
    u64 (*cursor_offset)(void* context);
} ScriptBufferPort;

/**
 * command execution, registration, and event subscription callbacks.
 */
typedef struct {
    ExecStatus (*run_ex)(void* context, ByteSlice command);
    ExecStatus (*register_command)(void* context, ByteSlice name, u32 callback_id);
    ExecStatus (*subscribe_event)(void* context, ByteSlice event_name, u32 callback_id);
} ScriptHostPort;

/**
 * message reporting and scratch buffer presentation callbacks.
 */
typedef struct {
    void (*post_message)(void* context, ByteSlice text);
    void (*post_error)(void* context, ByteSlice text);
    ExecStatus (*open_scratch)(void* context, ByteSlice title, ByteSlice text);
} ScriptUiPort;

/**
 * hexagonal adapter connecting a ScriptVm to its embedding host.
 */
typedef struct {
    void* context;
    ScriptBufferPort buffer;
    ScriptHostPort host;
    ScriptUiPort ui;
} ScriptPort;

/**
 * return true when every callback in the buffer sub-port is populated.
 */
[[nodiscard]] static inline bool script_buffer_valid(ScriptBufferPort port) {
    if (port.text == nullptr || port.path == nullptr) {
        return false;
    }
    if (port.line_count == nullptr || port.insert == nullptr) {
        return false;
    }
    return port.remove != nullptr && port.cursor_offset != nullptr;
}

/**
 * return true when every callback in the host sub-port is populated.
 */
[[nodiscard]] static inline bool script_host_valid(ScriptHostPort port) {
    if (port.run_ex == nullptr || port.register_command == nullptr) {
        return false;
    }
    return port.subscribe_event != nullptr;
}

/**
 * return true when every callback in the ui sub-port is populated.
 */
[[nodiscard]] static inline bool script_ui_valid(ScriptUiPort port) {
    if (port.post_message == nullptr || port.post_error == nullptr) {
        return false;
    }
    return port.open_scratch != nullptr;
}

/**
 * return true when all three scripting sub-ports have every required callback bound.
 */
[[nodiscard]] static inline bool script_port_valid(ScriptPort port) {
    if (!script_buffer_valid(port.buffer)) {
        return false;
    }
    if (!script_host_valid(port.host)) {
        return false;
    }
    return script_ui_valid(port.ui);
}
