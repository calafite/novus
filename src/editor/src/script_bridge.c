/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "script_bridge.h"

#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "ex_internal.h"
#include "script/script.h"
#include "script/script_port.h"
#include "selection/selection.h"
#include "textedit.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <assert.h>

static constexpr u64 EX_SCRATCH_BLOCK = 1ULL << 14;

typedef struct ScriptCmdNode {
    struct ScriptCmdNode* next;
    ByteBuffer* name;
    u32 callback_id;
} ScriptCmdNode;

typedef struct ScriptEvtNode {
    struct ScriptEvtNode* next;
    Workspace* workspace;
    WsEventKind kind;
    u32 sub_id;
    u32 callback_id;
} ScriptEvtNode;

typedef struct ScriptBridge {
    Allocator allocator;
    ScriptVm* vm;
    ScriptCmdNode* cmds;
    ScriptEvtNode* events;
} ScriptBridge;

typedef struct {
    const char* name;
    WsEventKind kind;
} EventMapEntry;

static const EventMapEntry EVENT_MAP[] = {
    { "buf_opened", WS_EVT_BUF_OPENED },
    { "buf_reloaded", WS_EVT_BUF_RELOADED },
    { "buf_saved", WS_EVT_BUF_SAVED },
    { "buf_closed", WS_EVT_BUF_CLOSED },
    { "focus_changed", WS_EVT_FOCUS_CHANGED },
    { "theme_changed", WS_EVT_THEME_CHANGED },
    { "options_changed", WS_EVT_OPTIONS_CHANGED },
    { "dirty_changed", WS_EVT_DIRTY_CHANGED },
    { "cursor_moved", WS_EVT_CURSOR_MOVED },
};

static constexpr u32 EVENT_MAP_COUNT = static_cast(u32, sizeof(EVENT_MAP) / sizeof(EVENT_MAP[0]));

/**
 * map a Ruby event name slice onto a typed workspace bus event kind.
 *
 * @param name event symbol or string name.
 * @param out_kind non-null output receiving the matching WsEventKind.
 * @return true when name matches a known workspace lifecycle event.
 */
static bool lookup_event_kind(ByteSlice name, WsEventKind* out_kind) {
    for (u32 index = 0U; index < EVENT_MAP_COUNT; index += 1U) {
        if (slice_eq(name, slice_from_cstr(EVENT_MAP[index].name))) {
            *out_kind = EVENT_MAP[index].kind;
            return true;
        }
    }
    return false;
}

/**
 * find an existing script command binding by primary name.
 *
 * @param bridge active script bridge state.
 * @param name command name to search for.
 * @return matching node, or null when absent.
 */
static ScriptCmdNode* find_cmd_node(ScriptBridge* bridge, ByteSlice name) {
    for (ScriptCmdNode* node = bridge->cmds; node != nullptr; node = node->next) {
        if (slice_eq(byte_buffer_slice(node->name), name)) {
            return node;
        }
    }
    return nullptr;
}

/**
 * dispatch a dynamically registered Ruby command through the workspace script VM.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return status returned by script_vm_invoke, or STATUS_ERR_NOT_FOUND when missing.
 */
static ExecStatus run_script_cmd(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->vm == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    ScriptCmdNode* node = find_cmd_node(bridge, context->command->name);
    if (node == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    ByteSlice payload = slice_empty();
    if (context->command->arg_count > 0U) {
        payload = context->command->args[0];
    }
    return script_vm_invoke(bridge->vm, node->callback_id, payload);
}

/**
 * forward matching workspace lifecycle events into the bound Ruby block.
 *
 * @param user_data pointer to the owning ScriptEvtNode.
 * @param event emitted workspace event payload.
 */
static void script_on_event(void* user_data, const WsEvent* event) {
    ScriptEvtNode* node = static_cast(ScriptEvtNode*, user_data);
    if (event->kind != node->kind) {
        return;
    }
    ScriptBridge* bridge = node->workspace->script;
    if (bridge == nullptr || bridge->vm == nullptr) {
        return;
    }
    static_cast(void, script_vm_invoke(bridge->vm, node->callback_id, event->path));
}

/**
 * copy the focused buffer's entire byte contents into out_text.
 *
 * @param context workspace handle.
 * @param allocator unused caller allocator retained for ScriptBufferPort signature.
 * @param out_text destination byte buffer populated with buffer text.
 * @return success status STATUS_OK, or a read or allocation error.
 */
static ExecStatus bridge_buf_text(void* context, Allocator allocator, ByteBuffer* out_text) {
    static_cast(void, allocator);
    Workspace* workspace = static_cast(Workspace*, context);
    const Buffer* buffer = ws_focused_buffer_const(workspace)->buf;
    u64 total = buffer_total_bytes(buffer);
    TRY(byte_buffer_resize(out_text, total));
    if (total == 0U) {
        return STATUS_OK;
    }
    return buffer_read(buffer, 0U, total, byte_buffer_mutable_data(out_text));
}

/**
 * copy the focused buffer's path slice into out_path.
 *
 * @param context workspace handle.
 * @param out_path destination byte buffer receiving path bytes.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus bridge_buf_path(void* context, ByteBuffer* out_path) {
    Workspace* workspace = static_cast(Workspace*, context);
    const Buffer* buffer = ws_focused_buffer_const(workspace)->buf;
    byte_buffer_clear(out_path);
    return byte_buffer_append(out_path, buffer_file_path(buffer));
}

/**
 * return the focused buffer's line count.
 *
 * @param context workspace handle.
 * @return total line count reported by the buffer.
 */
static u64 bridge_line_count(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    return buffer_line_count(ws_focused_buffer_const(workspace)->buf);
}

/**
 * insert UTF-8 bytes into the focused buffer as a single undo-grouped edit.
 *
 * @param context workspace handle.
 * @param offset inclusive byte offset for insertion.
 * @param text UTF-8 bytes to insert.
 * @return success status STATUS_OK, or a range or allocation error.
 */
static ExecStatus bridge_buf_insert(void* context, u64 offset, ByteSlice text) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId buffer_id = ws_focused_view_const(workspace)->buffer;
    TextEditList list = { 0 };
    tedit_init(&list, workspace->allocator);
    ExecStatus status = tedit_push(&list, offset, offset, text, 0U);
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, buffer_id, &list);
    }
    tedit_destroy(&list);
    return status;
}

/**
 * delete a byte range from the focused buffer as a single undo-grouped edit.
 *
 * @param context workspace handle.
 * @param start inclusive starting byte offset.
 * @param length number of bytes to remove.
 * @return success status STATUS_OK, or an overflow, range, or allocation error.
 */
static ExecStatus bridge_buf_remove(void* context, u64 start, u64 length) {
    if (start > UINT64_MAX - length) {
        return STATUS_ERR_OVERFLOW;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId buffer_id = ws_focused_view_const(workspace)->buffer;
    TextEditList list = { 0 };
    tedit_init(&list, workspace->allocator);
    ExecStatus status = tedit_push(&list, start, start + length, slice_empty(), 0U);
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, buffer_id, &list);
    }
    tedit_destroy(&list);
    return status;
}

/**
 * return the focused view's primary selection head byte offset.
 *
 * @param context workspace handle.
 * @return primary cursor byte offset.
 */
static u64 bridge_cursor_off(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    return sel_set_primary(ws_focused_view_const(workspace)->sel).head;
}

/**
 * execute an ex command line using a temporary scratch arena.
 *
 * @param context workspace handle.
 * @param command ex command text without requiring a leading colon.
 * @return status returned by ex_exec_line, or an arena creation error.
 */
static ExecStatus bridge_run_ex(void* context, ByteSlice command) {
    Workspace* workspace = static_cast(Workspace*, context);
    Arena* scratch = nullptr;
    TRY(arena_create(EX_SCRATCH_BLOCK, &scratch));
    ExecStatus status = ex_exec_line(workspace, scratch, command);
    arena_destroy(scratch);
    return status;
}

/**
 * register or replace a dynamic ex command backed by a Ruby callback id.
 *
 * @param context workspace handle.
 * @param name command primary name.
 * @param callback_id nonzero VM callback identifier.
 * @return success status STATUS_OK, or a conflict or allocation error.
 */
static ExecStatus bridge_reg_cmd(void* context, ByteSlice name, u32 callback_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || name.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    CmdSpec spec = {
        .name = name,
        .flags = EX_CMD_RAW_TAIL,
        .run = run_script_cmd,
        .context = workspace,
        .is_dynamic = true,
    };
    TRY(cmd_reg_replace(workspace->commands, &spec));
    ScriptCmdNode* existing = find_cmd_node(bridge, name);
    if (existing != nullptr) {
        u32 old_id = existing->callback_id;
        existing->callback_id = callback_id;
        script_vm_release_callback(bridge->vm, old_id);
        return STATUS_OK;
    }
    ScriptCmdNode* node = nullptr;
    TRY(allocator_new(bridge->allocator, ScriptCmdNode, &node));
    ExecStatus status = byte_buffer_create(bridge->allocator, name.len, &node->name);
    if (status == STATUS_OK) {
        status = byte_buffer_append(node->name, name);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(node->name);
        allocator_delete(bridge->allocator, ScriptCmdNode, node);
        return status;
    }
    node->callback_id = callback_id;
    node->next = bridge->cmds;
    bridge->cmds = node;
    return STATUS_OK;
}

/**
 * subscribe a Ruby callback id to a named workspace lifecycle event.
 *
 * @param context workspace handle.
 * @param event_name event symbol or string name.
 * @param callback_id nonzero VM callback identifier.
 * @return success status STATUS_OK, or an invalid-event or allocation error.
 */
static ExecStatus bridge_sub_event(void* context, ByteSlice event_name, u32 callback_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr) {
        return STATUS_ERR_INVALID;
    }
    WsEventKind kind = WS_EVT_BUF_OPENED;
    if (!lookup_event_kind(event_name, &kind)) {
        ws_set_error(workspace, "unknown script event");
        return STATUS_ERR_INVALID;
    }
    ScriptEvtNode* node = nullptr;
    TRY(allocator_new(bridge->allocator, ScriptEvtNode, &node));
    node->workspace = workspace;
    node->kind = kind;
    node->callback_id = callback_id;
    WsObserver observer = {
        .context = node,
        .on_event = script_on_event,
        .name = "script",
    };
    ExecStatus status = ws_bus_subscribe(workspace->bus, observer, &node->sub_id);
    if (status != STATUS_OK) {
        allocator_delete(bridge->allocator, ScriptEvtNode, node);
        return status;
    }
    node->next = bridge->events;
    bridge->events = node;
    return STATUS_OK;
}

/**
 * post a status message to the workspace message line.
 *
 * @param context workspace handle.
 * @param text message bytes.
 */
static void bridge_post_msg(void* context, ByteSlice text) {
    Workspace* workspace = static_cast(Workspace*, context);
    ws_post_message(workspace, text);
}

/**
 * post an error message to the workspace message line.
 *
 * @param context workspace handle.
 * @param text error message bytes.
 */
static void bridge_post_err(void* context, ByteSlice text) {
    Workspace* workspace = static_cast(Workspace*, context);
    ws_post_error(workspace, text);
}

/**
 * open a new scratch buffer populated with text and optional title path.
 *
 * @param context workspace handle.
 * @param title display title assigned to the scratch buffer path.
 * @param text initial UTF-8 content written into the scratch buffer.
 * @return success status STATUS_OK, or an allocation or edit error.
 */
static ExecStatus bridge_open_scratch(void* context, ByteSlice title, ByteSlice text) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(ws_new_scratch(workspace, &id));
    BufferSlot* slot = ws_buffer(workspace, id);
    ExecStatus status = STATUS_OK;
    if (title.len > 0U) {
        status = buffer_set_path(slot->buf, title);
    }
    if (status == STATUS_OK && text.len > 0U) {
        BufferApplySpec spec = { .text = text };
        status = buffer_apply_edit(slot->buf, spec, nullptr);
    }
    if (status == STATUS_OK) {
        buffer_mark_saved(slot->buf);
        status = ws_show_opened(workspace, session_focus(workspace->session), id);
    }
    if (status != STATUS_OK) {
        static_cast(void, ws_close_buffer(workspace, id, true));
    }
    return status;
}

/**
 * build the concrete Workspace adapter implementing ScriptPort.
 *
 * @param workspace non-null workspace handle.
 * @return initialized ScriptPort callback table.
 */
static ScriptPort build_script_port(Workspace* workspace) {
    return (ScriptPort){
        .context = workspace,
        .buffer = {
            .text = bridge_buf_text,
            .path = bridge_buf_path,
            .line_count = bridge_line_count,
            .insert = bridge_buf_insert,
            .remove = bridge_buf_remove,
            .cursor_offset = bridge_cursor_off,
        },
        .host = {
            .run_ex = bridge_run_ex,
            .register_command = bridge_reg_cmd,
            .subscribe_event = bridge_sub_event,
        },
        .ui = {
            .post_message = bridge_post_msg,
            .post_error = bridge_post_err,
            .open_scratch = bridge_open_scratch,
        },
    };
}

/**
 * lazily allocate workspace->script and its embedded ScriptVm on first use.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus ensure_bridge(Workspace* workspace) {
    if (workspace->script != nullptr) {
        return STATUS_OK;
    }
    ScriptBridge* bridge = nullptr;
    TRY(allocator_new(workspace->allocator, ScriptBridge, &bridge));
    bridge->allocator = workspace->allocator;
    workspace->script = bridge;
    ExecStatus status =
        script_vm_create(workspace->allocator, build_script_port(workspace), &bridge->vm);
    if (status != STATUS_OK) {
        allocator_delete(workspace->allocator, ScriptBridge, bridge);
        workspace->script = nullptr;
    }
    return status;
}

/**
 * execute :eval by passing the raw command tail directly to the scripting VM.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return status returned by script_vm_eval, or an invalid or allocation error.
 */
static ExecStatus cmd_eval(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    if (context->command->arg_count == 0U || context->command->args[0].len == 0U) {
        ws_set_error(workspace, "usage: :eval <ruby>");
        return STATUS_ERR_INVALID;
    }
    TRY(ensure_bridge(workspace));
    return script_vm_eval(workspace->script->vm, context->command->args[0]);
}

/**
 * execute :ruby-load by reading and evaluating the requested Ruby file path.
 *
 * @param user_data workspace handle bound at registration time.
 * @param context active ex command execution context.
 * @return status returned by script_vm_load_file, or an allocation error.
 */
static ExecStatus cmd_ruby_load(void* user_data, const ExCmdCtx* context) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    TRY(ensure_bridge(workspace));
    return script_vm_load_file(workspace->script->vm, context->scratch, context->command->args[0]);
}

/**
 * register :eval and :ruby-load commands on registry bound to workspace.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the script commands.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus script_bridge_register(CommandRegistry* registry, Workspace* workspace) {
    assert(registry != nullptr);
    assert(workspace != nullptr);
    CmdSpec eval_spec = {
        .name = SLICE_LIT("eval"),
        .flags = EX_CMD_RAW_TAIL,
        .usage = SLICE_LIT("usage: :eval <ruby>"),
        .complete_kind = EX_ARG_NONE,
        .run = cmd_eval,
        .context = workspace,
        .is_dynamic = false,
    };
    TRY(cmd_reg_add(registry, &eval_spec));
    CmdSpec load_spec = {
        .name = SLICE_LIT("ruby-load"),
        .min_args = 1U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = SLICE_LIT("usage: :ruby-load <path>"),
        .complete_kind = EX_ARG_PATH,
        .run = cmd_ruby_load,
        .context = workspace,
        .is_dynamic = false,
    };
    return cmd_reg_add(registry, &load_spec);
}

/**
 * unsubscribe script observers and destroy any lazily created ScriptVm on workspace.
 *
 * @param workspace workspace handle to tear down, or null for a no-op.
 */
void script_bridge_destroy(Workspace* workspace) {
    if (workspace == nullptr || workspace->script == nullptr) {
        return;
    }
    ScriptBridge* bridge = workspace->script;
    workspace->script = nullptr;

    ScriptEvtNode* event_node = bridge->events;
    while (event_node != nullptr) {
        ScriptEvtNode* next = event_node->next;
        if (workspace->bus != nullptr) {
            ws_bus_unsubscribe(workspace->bus, event_node->sub_id);
        }
        allocator_delete(bridge->allocator, ScriptEvtNode, event_node);
        event_node = next;
    }

    ScriptCmdNode* cmd_node = bridge->cmds;
    while (cmd_node != nullptr) {
        ScriptCmdNode* next = cmd_node->next;
        byte_buffer_destroy(cmd_node->name);
        allocator_delete(bridge->allocator, ScriptCmdNode, cmd_node);
        cmd_node = next;
    }

    script_vm_destroy(bridge->vm);
    bridge->vm = nullptr;
    allocator_delete(bridge->allocator, ScriptBridge, bridge);
}

/**
 * load $XDG_CONFIG_HOME/novus/init.rb or ~/.config/novus/init.rb when present.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena used for path resolution and file reads.
 * @return success status STATUS_OK, or an allocation or script error.
 */
[[nodiscard]] ExecStatus script_bridge_load_init(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    if (!script_supported()) {
        return STATUS_OK;
    }
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &path));
    ExecStatus status = fs_config_dir(path);
    if (status == STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(path);
        return STATUS_OK;
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(path, SLICE_LIT("init.rb"));
    }
    FsKind kind = FS_KIND_NONE;
    if (status == STATUS_OK) {
        status = fs_path_kind(scratch, byte_buffer_slice(path), &kind);
    }
    if (status == STATUS_OK && kind == FS_KIND_FILE) {
        status = ensure_bridge(workspace);
        if (status == STATUS_OK) {
            status = script_vm_load_file(workspace->script->vm, scratch, byte_buffer_slice(path));
        }
    }
    byte_buffer_destroy(path);
    return status;
}
