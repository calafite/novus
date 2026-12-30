/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-30
 */
#include "script_snippets.h"

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/clock.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "plugin_mgr.h"
#include "script/script.h"
#include "script/script_port.h"
#include "script_internal.h"
#include "session.h"
#include "snippet.h"
#include "snippet_text.h"
#include "workspace_internal.h"

#include <string.h>

static constexpr u64 SCRATCH_BLOCK = 1ULL << 14;
static constexpr u32 LIST_MAX = 65536U;

typedef ExecStatus (*PathReadFn)(Arena* scratch, ByteSlice path, ByteBuffer* out_data);

/**
 * format the local time for a script.
 *
 * @param context workspace handle.
 * @param format time directives.
 * @param out_text destination for the formatted text.
 * @return the formatting status.
 */
static ExecStatus port_time(void* context, ByteSlice format, ByteBuffer* out_text) {
    static_cast(void, context);
    return clock_format_local(format, out_text);
}

/**
 * turn a script path into a host path, naming the home directory for a tilde.
 *
 * @param path script path.
 * @param out_path destination for the host path.
 * @return success, invalid for an empty path or one with a NUL, or an expansion error.
 */
static ExecStatus host_path(ByteSlice path, ByteBuffer* out_path) {
    if (path.len == 0U || memchr(path.ptr, 0, path.len) != nullptr) {
        return STATUS_ERR_INVALID;
    }
    return fs_expand_home(path, out_path);
}

/**
 * read a whole file, refusing one past the snippet size cap.
 *
 * @param scratch arena for the system calls.
 * @param path host path of a regular file.
 * @param out_text destination, left empty on failure.
 * @return success, or a lookup, type, size, or read error.
 */
static ExecStatus read_capped(Arena* scratch, ByteSlice path, ByteBuffer* out_text) {
    ExecStatus status = fs_read_prefix(scratch, path, SNIP_EXPANSION_MAX + 1U, out_text);
    if (status == STATUS_OK && byte_buffer_length(out_text) > SNIP_EXPANSION_MAX) {
        status = STATUS_ERR_OVERFLOW;
    }
    if (status != STATUS_OK) {
        byte_buffer_clear(out_text);
    }
    return status;
}

/**
 * append one listed entry as a NUL-terminated name, marking directories with a slash.
 *
 * @param names packed names referenced by the entry.
 * @param entries packed directory records.
 * @param index record to append.
 * @param out_names destination.
 * @return success or an allocation error.
 */
static ExecStatus append_entry(
    const ByteBuffer* names,
    const ByteBuffer* entries,
    u64 index,
    ByteBuffer* out_names
) {
    FsDirEntry entry = { 0 };
    memcpy(&entry, byte_buffer_data(entries) + index * sizeof(entry), sizeof(entry));
    TRY(byte_buffer_append(
        out_names, slice_from_parts(byte_buffer_data(names) + entry.name_off, entry.name_len)
    ));
    if (entry.is_dir) {
        return byte_buffer_append(out_names, SLICE_LIT("/\0"));
    }
    return byte_buffer_append(out_names, SLICE_LIT("\0"));
}

/**
 * pack a bounded directory listing as NUL-terminated names.
 *
 * @param scratch arena for the system calls.
 * @param path host path of a directory.
 * @param out_names destination for the packed names.
 * @return success, or a lookup, type, size, or allocation error.
 */
static ExecStatus list_names(Arena* scratch, ByteSlice path, ByteBuffer* out_names) {
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    const Allocator allocator = byte_buffer_allocator(out_names);
    ExecStatus status = byte_buffer_create(allocator, 0U, &names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0U, &entries);
    }
    if (status == STATUS_OK) {
        status = fs_list_bounded(scratch, path, LIST_MAX, names, entries);
    }
    u64 count = 0U;
    if (status == STATUS_OK) {
        count = byte_buffer_length(entries) / sizeof(FsDirEntry);
    }
    for (u64 index = 0U; status == STATUS_OK && index < count; index += 1U) {
        status = append_entry(names, entries, index, out_names);
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    return status;
}

/**
 * run a read-only filesystem operation on a script path.
 *
 * @param path script path.
 * @param operation read or listing to perform.
 * @param out_data destination, cleared first.
 * @return the operation status, or a path or allocation error.
 */
static ExecStatus with_path(ByteSlice path, PathReadFn operation, ByteBuffer* out_data) {
    byte_buffer_clear(out_data);
    ByteBuffer* expanded = nullptr;
    TRY(byte_buffer_create(byte_buffer_allocator(out_data), 0U, &expanded));
    Arena* scratch = nullptr;
    ExecStatus status = host_path(path, expanded);
    if (status == STATUS_OK) {
        status = arena_create(SCRATCH_BLOCK, &scratch);
    }
    if (status == STATUS_OK) {
        status = operation(scratch, byte_buffer_slice(expanded), out_data);
    }
    arena_destroy(scratch);
    byte_buffer_destroy(expanded);
    return status;
}

/**
 * read a file for a script.
 *
 * @param context workspace handle.
 * @param path script path.
 * @param out_text destination for the file bytes.
 * @return the read status.
 */
static ExecStatus port_read(void* context, ByteSlice path, ByteBuffer* out_text) {
    static_cast(void, context);
    return with_path(path, read_capped, out_text);
}

/**
 * list a directory for a script.
 *
 * @param context workspace handle.
 * @param path script path.
 * @param out_names destination for the packed names.
 * @return the listing status.
 */
static ExecStatus port_list(void* context, ByteSlice path, ByteBuffer* out_names) {
    static_cast(void, context);
    return with_path(path, list_names, out_names);
}

/**
 * name the language a path would be highlighted as.
 *
 * @param context workspace handle.
 * @param path file path, which need not exist.
 * @param out_name destination, left empty when unrecognised.
 * @return success or an allocation error.
 */
static ExecStatus port_path_language(void* context, ByteSlice path, ByteBuffer* out_name) {
    byte_buffer_clear(out_name);
    ByteSlice name = slice_empty();
    if (!ws_path_language(static_cast(Workspace*, context), path, &name)) {
        return STATUS_OK;
    }
    return byte_buffer_append(out_name, name);
}

/**
 * report the configuration directory without its trailing slash.
 *
 * @param context workspace handle.
 * @param out_path destination for the directory.
 * @return success, not found when the environment names none, or an allocation error.
 */
static ExecStatus port_config_dir(void* context, ByteBuffer* out_path) {
    static_cast(void, context);
    TRY(fs_config_dir(out_path));
    const u64 length = byte_buffer_length(out_path);
    if (length == 0U) {
        return STATUS_OK;
    }
    return byte_buffer_resize(out_path, length - 1U);
}

/**
 * name the language of a buffer, or of the focused one for id zero.
 *
 * @param context workspace handle.
 * @param buffer_id script buffer id.
 * @param out_name destination, left empty for an unclassified buffer.
 * @return success, not found for a stale id, or an allocation error.
 */
static ExecStatus port_language(void* context, u32 buffer_id, ByteBuffer* out_name) {
    const Workspace* workspace = static_cast(const Workspace*, context);
    byte_buffer_clear(out_name);
    BufferId id = ws_focused_view_const(workspace)->buffer;
    if (buffer_id != 0U) {
        if (!session_buffer_live(workspace->session, buffer_id)) {
            return STATUS_ERR_NOT_FOUND;
        }
        id = (BufferId){ .raw = buffer_id };
    }
    ByteSlice name = slice_empty();
    if (!ws_buffer_language(workspace, ws_buffer_const(workspace, id), &name)) {
        return STATUS_OK;
    }
    return byte_buffer_append(out_name, name);
}

/**
 * run the Ruby block behind a definition. the runtime reports Ruby errors itself.
 *
 * @param context workspace handle.
 * @param token callback id of the block.
 * @param out expansion destination.
 * @return success, or the runtime status.
 */
static ExecStatus provide(void* context, u32 token, SnipExpansion* out) {
    Workspace* workspace = static_cast(Workspace*, context);
    ExecStatus status = STATUS_ERR_NOT_FOUND;
    ScriptExpansion expansion = { .text = out->text };
    if (workspace->script != nullptr) {
        status = script_vm_expand(workspace->script->vm, token, &expansion);
    }
    if (status == STATUS_ERR_NOT_FOUND) {
        ws_post_error(workspace, SLICE_LIT("snippet: the definition is no longer available"));
    }
    out->cursor = expansion.cursor;
    return status;
}

/**
 * tell where a definition being registered comes from.
 *
 * @param bridge active script bridge.
 * @param author author of the code registering it.
 * @return origin that decides which definitions it hides.
 */
static SnipOrigin origin_of(const ScriptBridge* bridge, u32 author) {
    if (bridge->loading_folder) {
        return SNIP_FROM_FOLDER;
    }
    if (author == SCRIPT_AUTHOR_USER || plugin_mgr_by_user(bridge->plugins, author)) {
        return SNIP_FROM_USER;
    }
    return SNIP_FROM_PLUGIN;
}

/**
 * register a script definition under the plugin whose code asked for it, if any.
 *
 * @param context workspace handle.
 * @param spec definition naming the callback that expands it.
 * @param out_id destination for the definition id.
 * @return success, invalid name, overflow, or allocation failure.
 */
static ExecStatus port_add(void* context, const ScriptSnippetSpec* spec, u32* out_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    const u32 author = script_vm_author(bridge->vm);
    const SnipSpec entry = {
        .name = spec->name,
        .lang = spec->lang,
        .detail = spec->detail,
        .owner = author,
        .token = spec->callback_id,
        .expand = provide,
        .context = workspace,
        .origin = origin_of(bridge, author),
    };
    bool is_plugin = author != SCRIPT_AUTHOR_USER && author != PLUGIN_AUTHOR_FILE;
    if (is_plugin) {
        TRY(plugin_mgr_reserve_snips(bridge->plugins, author, 1U));
    }
    u32 replaced = 0U;
    TRY(snip_reg_put(workspace->snippets, &entry, out_id, &replaced));
    if (is_plugin && replaced == 0U) {
        plugin_mgr_track_snip(bridge->plugins, author, *out_id);
    }
    script_vm_release_callback(bridge->vm, replaced);
    return STATUS_OK;
}

/**
 * register a language group before releasing any replaced callback roots.
 *
 * @param context workspace handle.
 * @param specs definitions naming their callback ids.
 * @param count number of definitions.
 * @param out_ids destination array for definition ids.
 * @param out_old_callbacks destination array for replaced callback ids.
 * @return success or the first validation, overflow, or allocation error.
 */
static ExecStatus port_add_many(
    void* context,
    const ScriptSnippetSpec* specs,
    u32 count,
    u32* out_ids,
    u32* out_old_callbacks
) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    SnipSpec entries[64] = { 0 };
    for (u32 index = 0U; index < count; index += 1U) {
        const u32 author = script_vm_author(bridge->vm);
        entries[index] = (SnipSpec){
            .name = specs[index].name,
            .lang = specs[index].lang,
            .detail = specs[index].detail,
            .owner = author,
            .token = specs[index].callback_id,
            .expand = provide,
            .context = workspace,
            .origin = origin_of(bridge, author),
        };
    }
    const u32 author = script_vm_author(bridge->vm);
    bool is_plugin = author != SCRIPT_AUTHOR_USER && author != PLUGIN_AUTHOR_FILE;
    if (is_plugin) {
        TRY(plugin_mgr_reserve_snips(bridge->plugins, author, count));
    }
    TRY(snip_reg_put_batch(workspace->snippets, entries, count, out_ids, out_old_callbacks));
    for (u32 index = 0U; index < count; index += 1U) {
        if (is_plugin && out_old_callbacks[index] == 0U) {
            plugin_mgr_track_snip(bridge->plugins, author, out_ids[index]);
        }
        script_vm_release_callback(bridge->vm, out_old_callbacks[index]);
    }
    return STATUS_OK;
}

/**
 * remove a definition and release its block.
 *
 * @param context workspace handle.
 * @param snippet_id definition id; unknown ids are ignored.
 */
void script_snippets_remove(void* context, u32 snippet_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    u32 token = 0U;
    if (snip_reg_remove(workspace->snippets, snippet_id, &token) && workspace->script != nullptr) {
        script_vm_release_callback(workspace->script->vm, token);
    }
}

/**
 * fill the port members that snippet scripting relies on.
 *
 * @param port port being assembled.
 */
void script_snippets_bind(ScriptPort* port) {
    port->buffer.language = port_language;
    port->snippet.add = port_add;
    port->snippet.add_many = port_add_many;
    port->snippet.remove = script_snippets_remove;
    port->host.local_time = port_time;
    port->host.read_file = port_read;
    port->host.list_dir = port_list;
    port->host.path_language = port_path_language;
    port->host.config_dir = port_config_dir;
}
