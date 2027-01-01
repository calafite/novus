/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
 */
#include "script_bridge.h"
#include "script_internal.h"

#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "ex_internal.h"
#include "insert.h"
#include "plugin_mgr.h"
#include "script_snippets.h"
#include "script/script.h"
#include "script/script_port.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "session.h"
#include "textedit.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <assert.h>

static constexpr u64 EX_SCRATCH_BLOCK = 1ULL << 14;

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
 * map a workspace bus event kind back to its Ruby symbol name.
 *
 * @param kind typed workspace event kind.
 * @return static event name slice, or empty when unrecognized.
 */
static ByteSlice event_kind_name(WsEventKind kind) {
    for (u32 index = 0U; index < EVENT_MAP_COUNT; index += 1U) {
        if (EVENT_MAP[index].kind == kind) {
            return slice_from_cstr(EVENT_MAP[index].name);
        }
    }
    return slice_empty();
}

/**
 * resolve a script buffer id (zero meaning focused) to a live BufferId.
 *
 * @param workspace active workspace handle.
 * @param raw_id requested buffer id, or zero for focused.
 * @param out_id non-null output receiving the live BufferId.
 * @return status STATUS_OK when resolved, or STATUS_ERR_NOT_FOUND when stale.
 */
static ExecStatus resolve_buffer_id(const Workspace* workspace, u32 raw_id, BufferId* out_id) {
    if (raw_id == 0U) {
        *out_id = ws_focused_view_const(workspace)->buffer;
        return STATUS_OK;
    }
    if (!session_buffer_live(workspace->session, raw_id)) {
        return STATUS_ERR_NOT_FOUND;
    }
    *out_id = (BufferId){ .raw = raw_id };
    return STATUS_OK;
}

/**
 * resolve a script view id (zero meaning focused) to a live ViewId.
 *
 * @param workspace active workspace handle.
 * @param raw_id requested view id, or zero for focused.
 * @param out_id non-null output receiving the live ViewId.
 * @return status STATUS_OK when resolved, or STATUS_ERR_NOT_FOUND when stale.
 */
static ExecStatus resolve_view_id(const Workspace* workspace, u32 raw_id, ViewId* out_id) {
    if (raw_id == 0U) {
        *out_id = session_focus(workspace->session);
        return STATUS_OK;
    }
    if (!session_view_live(workspace->session, raw_id)) {
        return STATUS_ERR_NOT_FOUND;
    }
    *out_id = (ViewId){ .raw = raw_id };
    return STATUS_OK;
}

/**
 * emit a cursor-moved event on the workspace bus for view_id.
 *
 * @param workspace active workspace handle.
 * @param view_id view whose selection or cursor changed.
 * @param buffer_id buffer displayed by view_id.
 */
static void emit_cursor_moved(Workspace* workspace, ViewId view_id, BufferId buffer_id) {
    WsEvent cursor_evt = {
        .kind = WS_EVT_CURSOR_MOVED,
        .buffer = buffer_id,
        .view = view_id,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &cursor_evt);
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
 * forward matching workspace lifecycle events into the bound Ruby block. a hook
 * that hits its time limit is removed, since some events fire on every key.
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
    ScriptEvent payload = {
        .kind = event_kind_name(event->kind),
        .buffer_id = event->buffer.raw,
        .view_id = event->view.raw,
        .path = event->path,
    };
    Workspace* workspace = node->workspace;
    const u32 sub_id = node->sub_id;
    const ExecStatus status = script_vm_invoke_event(bridge->vm, node->callback_id, &payload);
    if (status == STATUS_ERR_OVERFLOW) {
        script_event_remove(workspace, sub_id);
        ws_post_error(workspace, SLICE_LIT("removed an event hook that ran for too long"));
    }
}

/**
 * populate a ScriptBufferInfo snapshot for buffer_id (or focused when zero).
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param out_info non-null output receiving buffer metadata.
 * @return status STATUS_OK on success, or STATUS_ERR_NOT_FOUND when invalid.
 */
static ExecStatus bridge_buf_info(void* context, u32 buffer_id, ScriptBufferInfo* out_info) {
    if (out_info == nullptr) {
        return STATUS_ERR_INVALID;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    *out_info = (ScriptBufferInfo){
        .id = id.raw,
        .bytes = buffer_total_bytes(buffer),
        .lines = buffer_line_count(buffer),
        .dirty = ws_buffer_dirty(workspace, id),
    };
    return STATUS_OK;
}

/**
 * append raw u32 identifiers for every live buffer into out_ids.
 *
 * @param context workspace handle.
 * @param out_ids destination byte buffer cleared and populated with u32 ids.
 * @return status STATUS_OK on success, or an allocation error.
 */
static ExecStatus bridge_buf_list(void* context, ByteBuffer* out_ids) {
    Workspace* workspace = static_cast(Workspace*, context);
    byte_buffer_clear(out_ids);
    BufferId id = ws_next_buffer(workspace, BUFFER_NULL);
    while (id.raw != 0U) {
        ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &id.raw), sizeof(id.raw));
        TRY(byte_buffer_append(out_ids, raw));
        id = ws_next_buffer(workspace, id);
    }
    return STATUS_OK;
}

/**
 * copy a buffer's entire byte contents into out_text.
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param allocator unused caller allocator retained for ScriptBufferPort signature.
 * @param out_text destination byte buffer populated with buffer text.
 * @return success status STATUS_OK, or a read or allocation error.
 */
static ExecStatus bridge_buf_text(
    void* context,
    u32 buffer_id,
    Allocator allocator,
    ByteBuffer* out_text
) {
    static_cast(void, allocator);
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    u64 total = buffer_total_bytes(buffer);
    TRY(byte_buffer_resize(out_text, total));
    if (total == 0U) {
        return STATUS_OK;
    }
    return buffer_read(buffer, 0U, total, byte_buffer_mutable_data(out_text));
}

/**
 * copy a buffer's path slice into out_path.
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param out_path destination byte buffer receiving path bytes.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus bridge_buf_path(void* context, u32 buffer_id, ByteBuffer* out_path) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    byte_buffer_clear(out_path);
    return byte_buffer_append(out_path, buffer_file_path(buffer));
}

/**
 * copy a single zero-based line excluding trailing LF into out_text.
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param line_idx zero-based line index.
 * @param out_text destination byte buffer populated with line bytes.
 * @return status STATUS_OK on success, or an invalid-line or allocation error.
 */
static ExecStatus bridge_buf_line(
    void* context,
    u32 buffer_id,
    u64 line_idx,
    ByteBuffer* out_text
) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    u64 start = 0U;
    u64 end_excl_lf = 0U;
    TRY(buffer_line_range(buffer, line_idx, &start, &end_excl_lf));
    u64 length = end_excl_lf - start;
    TRY(byte_buffer_resize(out_text, length));
    if (length == 0U) {
        return STATUS_OK;
    }
    return buffer_read(buffer, start, length, byte_buffer_mutable_data(out_text));
}

/**
 * copy a byte range from a buffer into out_text.
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param range half-open byte range to read.
 * @param out_text destination byte buffer populated with slice bytes.
 * @return status STATUS_OK on success, or a range or allocation error.
 */
static ExecStatus bridge_buf_slice(
    void* context,
    u32 buffer_id,
    ByteRange range,
    ByteBuffer* out_text
) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    const Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    u64 total = buffer_total_bytes(buffer);
    if (range.end.raw < range.start.raw || range.end.raw > total) {
        return STATUS_ERR_INVALID;
    }
    u64 length = range.end.raw - range.start.raw;
    TRY(byte_buffer_resize(out_text, length));
    if (length == 0U) {
        return STATUS_OK;
    }
    return buffer_read(buffer, range.start.raw, length, byte_buffer_mutable_data(out_text));
}

/**
 * commit the undo group of an insert in progress, as running a bound command does.
 *
 * event hooks run between the keys of an insert. an edit, a save, or a buffer switch needs the
 * group closed; the next typed key opens a new one.
 *
 * @param workspace active workspace handle.
 * @return status STATUS_OK when no group is left open, or a commit error.
 */
static ExecStatus commit_typing(Workspace* workspace) {
    EditCtx edit = editor_focus(workspace);
    return ins_commit(&edit);
}

/**
 * apply a batch of edits as a single undo-grouped TextEditList transaction.
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param edits array of pre-edit replacements.
 * @param count number of entries in edits.
 * @return status STATUS_OK on success, or a validation, range, or allocation error.
 */
static ExecStatus bridge_buf_apply(
    void* context,
    u32 buffer_id,
    const ScriptTextEdit* edits,
    u32 count
) {
    if (count == 0U) {
        return STATUS_OK;
    }
    if (edits == nullptr) {
        return STATUS_ERR_INVALID;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(commit_typing(workspace));
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    TextEditList list = { 0 };
    tedit_init(&list, workspace->allocator);
    ExecStatus status = STATUS_OK;
    for (u32 index = 0U; index < count; index += 1U) {
        status = tedit_push(&list, edits[index].start, edits[index].end, edits[index].text, 0U);
        if (status != STATUS_OK) {
            break;
        }
    }
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, id, &list);
    }
    tedit_destroy(&list);
    return status;
}

/**
 * save a buffer in place using a temporary scratch arena.
 *
 * @param context workspace handle.
 * @param buffer_id target buffer id, or zero for focused.
 * @param force true to overwrite despite external disk conflicts.
 * @return status returned by ws_save_buffer, or an arena error.
 */
static ExecStatus bridge_buf_save(void* context, u32 buffer_id, bool force, ByteSlice* out_error) {
    *out_error = slice_empty();
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    TRY(commit_typing(workspace));
    TRY(resolve_buffer_id(workspace, buffer_id, &id));
    Arena* scratch = nullptr;
    TRY(arena_create(EX_SCRATCH_BLOCK, &scratch));
    u64 identity = ws_buffer_const(workspace, id)->identity;
    ExecStatus status = ws_save_buffer(workspace, id, scratch, slice_empty(), force);
    if (!session_buffer_live(workspace->session, id.raw)) {
        arena_destroy(scratch);
        return status;
    }
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    if (slot->identity != identity) {
        arena_destroy(scratch);
        return status;
    }
    const Buffer* buffer = slot->buf;
    if (status != STATUS_OK) {
        if (buffer_file_path(buffer).len == 0) {
            ws_set_error(workspace, "no file name");
        } else {
            ex_report_save_error(workspace, buffer, status);
        }
        *out_error = slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
    } else if (buffer_durability_unknown(buffer)) {
        ws_set_message(workspace, "file replaced; may not survive a power loss");
    }
    arena_destroy(scratch);
    return status;
}

/**
 * open a file into a workspace buffer and display it in the focused view.
 *
 * @param context workspace handle.
 * @param path non-empty file path slice.
 * @param out_buf_id non-null output receiving the opened or reused buffer id.
 * @return status STATUS_OK on success, or an open or allocation error.
 */
static ExecStatus bridge_buf_open(void* context, ByteSlice path, u32* out_buf_id) {
    if (out_buf_id == nullptr || path.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    TRY(commit_typing(workspace));
    Arena* scratch = nullptr;
    TRY(arena_create(EX_SCRATCH_BLOCK, &scratch));
    BufferId id = BUFFER_NULL;
    ExecStatus status = ws_open_file(workspace, scratch, path, &id);
    if (status == STATUS_OK) {
        status = ws_show_opened(workspace, session_focus(workspace->session), id);
    }
    if (status == STATUS_OK) {
        *out_buf_id = id.raw;
    }
    arena_destroy(scratch);
    return status;
}

/**
 * return the focused view identifier.
 *
 * @param context workspace handle.
 * @return raw identifier of the focused view.
 */
static u32 bridge_view_id(void* context) {
    Workspace* workspace = static_cast(Workspace*, context);
    return session_focus(workspace->session).raw;
}

/**
 * return the buffer identifier displayed in view_id (or focused when zero).
 *
 * @param context workspace handle.
 * @param view_id target view id, or zero for focused.
 * @return raw buffer id, or zero when view_id is stale.
 */
static u32 bridge_view_buf(void* context, u32 view_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ViewId id = VIEW_NULL;
    if (resolve_view_id(workspace, view_id, &id) != STATUS_OK) {
        return 0U;
    }
    return ws_view_const(workspace, id)->buffer.raw;
}

/**
 * append raw ScriptSelection structs for every selection in view_id.
 *
 * @param context workspace handle.
 * @param view_id target view id, or zero for focused.
 * @param out_sels destination byte buffer cleared and populated with selections.
 * @return status STATUS_OK on success, or an invalid-view or allocation error.
 */
static ExecStatus bridge_view_sels(void* context, u32 view_id, ByteBuffer* out_sels) {
    Workspace* workspace = static_cast(Workspace*, context);
    ViewId id = VIEW_NULL;
    TRY(resolve_view_id(workspace, view_id, &id));
    const SelectionSet* set = ws_view_const(workspace, id)->sel;
    const Selection* items = sel_set_items(set);
    u64 count = sel_set_count(set);
    byte_buffer_clear(out_sels);
    for (u64 index = 0U; index < count; index += 1U) {
        ScriptSelection sel = {
            .anchor = items[index].anchor,
            .head = items[index].head,
        };
        ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &sel), sizeof(sel));
        TRY(byte_buffer_append(out_sels, raw));
    }
    return STATUS_OK;
}

/**
 * replace all selections in view_id with a clamped, normalized selection set.
 *
 * @param context workspace handle.
 * @param view_id target view id, or zero for focused.
 * @param sels non-empty array of ScriptSelection entries.
 * @param count number of entries in sels.
 * @return status STATUS_OK on success, or an invalid or allocation error.
 */
static ExecStatus bridge_view_set_sels(
    void* context,
    u32 view_id,
    const ScriptSelection* sels,
    u32 count
) {
    if (sels == nullptr || count == 0U) {
        return STATUS_ERR_INVALID;
    }
    Workspace* workspace = static_cast(Workspace*, context);
    ViewId id = VIEW_NULL;
    TRY(resolve_view_id(workspace, view_id, &id));
    View* view = ws_view(workspace, id);
    Scan scan = { 0 };
    scan_init(&scan, ws_buffer_const(workspace, view->buffer)->buf);
    SelectionSet* fresh = nullptr;
    TRY(sel_set_create(workspace->allocator, &fresh));
    ExecStatus status = STATUS_OK;
    for (u32 index = 0U; index < count; index += 1U) {
        const Selection sel = {
            .anchor = scan_snap(&scan, sels[index].anchor),
            .head = scan_snap(&scan, sels[index].head),
        };
        status = sel_set_push(fresh, sel);
        if (status != STATUS_OK) {
            break;
        }
    }
    if (status == STATUS_OK) {
        status = scan.status;
    }
    if (status == STATUS_OK) {
        status = sel_set_normalize(fresh);
    }
    if (status == STATUS_OK) {
        status = goal_cols_reset(&view->goals, sel_set_count(fresh));
    }
    if (status != STATUS_OK) {
        sel_set_destroy(fresh);
        return status;
    }
    sel_set_destroy(view->sel);
    view->sel = fresh;
    emit_cursor_moved(workspace, id, view->buffer);
    return STATUS_OK;
}

/**
 * return the primary selection head byte offset of view_id.
 *
 * @param context workspace handle.
 * @param view_id target view id, or zero for focused.
 * @return primary cursor byte offset, or zero when view_id is stale.
 */
static u64 bridge_cursor_off(void* context, u32 view_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ViewId id = VIEW_NULL;
    if (resolve_view_id(workspace, view_id, &id) != STATUS_OK) {
        return 0U;
    }
    return sel_set_primary(ws_view_const(workspace, id)->sel).head;
}

/**
 * collapse view_id's selection to a single clamped cursor byte offset.
 *
 * @param context workspace handle.
 * @param view_id target view id, or zero for focused.
 * @param offset desired byte offset clamped to the buffer length.
 * @return status STATUS_OK on success, or an invalid-view or allocation error.
 */
static ExecStatus bridge_set_cursor(void* context, u32 view_id, u64 offset) {
    Workspace* workspace = static_cast(Workspace*, context);
    ViewId id = VIEW_NULL;
    TRY(resolve_view_id(workspace, view_id, &id));
    View* view = ws_view(workspace, id);
    Scan scan = { 0 };
    scan_init(&scan, ws_buffer_const(workspace, view->buffer)->buf);
    const u64 start = scan_snap(&scan, offset);
    TRY(scan.status);
    TRY(sel_set_assign_single(view->sel, sel_point(start)));
    TRY(goal_cols_reset(&view->goals, 1U));
    emit_cursor_moved(workspace, id, view->buffer);
    return STATUS_OK;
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
    TRY(commit_typing(workspace));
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
    u32 active_id = plugin_mgr_active_id(bridge->plugins);
    ScriptCmdNode* existing = find_cmd_node(bridge, name);
    if (existing != nullptr && existing->owner_id != active_id) {
        return STATUS_ERR_CONFLICT;
    }
    CmdSpec spec = {
        .name = name,
        .flags = EX_CMD_RAW_TAIL,
        .run = run_script_cmd,
        .context = workspace,
        .is_dynamic = true,
    };
    TRY(cmd_reg_replace(workspace->commands, &spec));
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
    if (status == STATUS_OK && active_id != 0U) {
        status = plugin_mgr_track_cmd(bridge->plugins, active_id, name);
    }
    if (status != STATUS_OK) {
        static_cast(void, cmd_reg_remove(workspace->commands, name));
        byte_buffer_destroy(node->name);
        allocator_delete(bridge->allocator, ScriptCmdNode, node);
        return status;
    }
    node->callback_id = callback_id;
    node->owner_id = active_id;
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
    u32 active_id = plugin_mgr_active_id(bridge->plugins);
    if (status == STATUS_OK && active_id != 0U) {
        status = plugin_mgr_track_evt(bridge->plugins, active_id, node->sub_id);
        if (status != STATUS_OK) {
            ws_bus_unsubscribe(workspace->bus, node->sub_id);
        }
    }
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
 * @param out_buf_id optional output receiving the created buffer identifier.
 * @return success status STATUS_OK, or an allocation or edit error.
 */
static ExecStatus bridge_open_scratch(
    void* context,
    ByteSlice title,
    ByteSlice text,
    u32* out_buf_id
) {
    Workspace* workspace = static_cast(Workspace*, context);
    TRY(commit_typing(workspace));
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
        return status;
    }
    if (out_buf_id != nullptr) {
        *out_buf_id = id.raw;
    }
    return STATUS_OK;
}

/**
 * build the concrete Workspace adapter implementing ScriptPort.
 *
 * @param workspace non-null workspace handle.
 * @return initialized ScriptPort callback table.
 */
static ScriptPort build_script_port(Workspace* workspace) {
    ScriptPort port = {
        .context = workspace,
        .buffer = {
            .info = bridge_buf_info,
            .list_ids = bridge_buf_list,
            .text = bridge_buf_text,
            .path = bridge_buf_path,
            .line_text = bridge_buf_line,
            .slice = bridge_buf_slice,
            .apply_edits = bridge_buf_apply,
            .save = bridge_buf_save,
            .open_file = bridge_buf_open,
        },
        .view = {
            .focused_view_id = bridge_view_id,
            .view_buffer_id = bridge_view_buf,
            .selections = bridge_view_sels,
            .set_selections = bridge_view_set_sels,
            .cursor_offset = bridge_cursor_off,
            .set_cursor = bridge_set_cursor,
        },
        .host = {
            .run_ex = bridge_run_ex,
            .register_command = bridge_reg_cmd,
            .subscribe_event = bridge_sub_event,
            .map_key = script_bridge_map_key,
            .unmap_key = script_bridge_unmap_key,
        },
        .ui = {
            .post_message = bridge_post_msg,
            .post_error = bridge_post_err,
            .open_scratch = bridge_open_scratch,
            .open_picker = script_bridge_open_picker,
        },
        .plugin = {
            .begin = plugin_mgr_begin,
            .end = plugin_mgr_end,
            .require_rel = plugin_mgr_req_rel,
            .add_unload = plugin_mgr_add_unload,
            .set_option = plugin_mgr_set_opt,
            .get_option = plugin_mgr_get_opt,
            .set_named_opt = plugin_mgr_set_named,
        },
    };
    script_snippets_bind(&port);
    return port;
}

/**
 * lazily allocate workspace->script, its PluginManager, and its embedded ScriptVm.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus script_ensure_bridge(Workspace* workspace) {
    if (workspace->script != nullptr) {
        return STATUS_OK;
    }
    ScriptBridge* bridge = nullptr;
    TRY(allocator_new(workspace->allocator, ScriptBridge, &bridge));
    bridge->allocator = workspace->allocator;
    bridge->next_map_id = 1U;
    ExecStatus status = plugin_mgr_create(workspace->allocator, &bridge->plugins);
    if (status != STATUS_OK) {
        allocator_delete(workspace->allocator, ScriptBridge, bridge);
        return status;
    }
    workspace->script = bridge;
    status = script_vm_create(workspace->allocator, build_script_port(workspace), &bridge->vm);
    if (status != STATUS_OK) {
        plugin_mgr_destroy(bridge->plugins);
        allocator_delete(workspace->allocator, ScriptBridge, bridge);
        workspace->script = nullptr;
    }
    return status;
}

/**
 * remove a dynamic script command, unlink its node, and release its VM callback root.
 *
 * @param workspace non-null workspace handle.
 * @param name primary command name slice to remove.
 */
void script_cmd_remove(Workspace* workspace, ByteSlice name) {
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr) {
        return;
    }
    ScriptCmdNode** link = &bridge->cmds;
    while (*link != nullptr && !slice_eq(byte_buffer_slice((*link)->name), name)) {
        link = &(*link)->next;
    }
    ScriptCmdNode* node = *link;
    if (node == nullptr) {
        return;
    }
    *link = node->next;
    static_cast(void, cmd_reg_remove(workspace->commands, name));
    script_vm_release_callback(bridge->vm, node->callback_id);
    byte_buffer_destroy(node->name);
    allocator_delete(bridge->allocator, ScriptCmdNode, node);
}

/**
 * unsubscribe a script event hook, unlink its node, and release its VM callback root.
 *
 * @param workspace non-null workspace handle.
 * @param sub_id workspace bus subscription identifier to remove.
 */
void script_event_remove(Workspace* workspace, u32 sub_id) {
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || sub_id == 0U) {
        return;
    }
    ScriptEvtNode** link = &bridge->events;
    while (*link != nullptr && (*link)->sub_id != sub_id) {
        link = &(*link)->next;
    }
    ScriptEvtNode* node = *link;
    if (node == nullptr) {
        return;
    }
    *link = node->next;
    if (workspace->bus != nullptr) {
        ws_bus_unsubscribe(workspace->bus, node->sub_id);
    }
    script_vm_release_callback(bridge->vm, node->callback_id);
    allocator_delete(bridge->allocator, ScriptEvtNode, node);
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
    TRY(script_ensure_bridge(workspace));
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
    if (workspace->script == nullptr) {
        TRY(script_ensure_bridge(workspace));
    }
    const u32 author = script_vm_author(workspace->script->vm);
    return plugin_mgr_load_path(workspace, context->scratch, context->command->args[0], author);
}

/**
 * register :eval, :ruby-load, and plugin management commands on registry.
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
    TRY(cmd_reg_add(registry, &load_spec));
    return plugin_cmds_register(registry, workspace);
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
    workspace->picker.script_cb = 0U;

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

    plugin_mgr_destroy(bridge->plugins);
    bridge->plugins = nullptr;
    script_maps_destroy(bridge);
    script_vm_destroy(bridge->vm);
    bridge->vm = nullptr;
    allocator_delete(bridge->allocator, ScriptBridge, bridge);
}
