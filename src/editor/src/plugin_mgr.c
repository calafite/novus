/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#include "plugin_mgr.h"
#include "script_internal.h"
#include "script_snippets.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script.h"
#include "script/script_port.h"
#include "workspace_internal.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static constexpr u64 PLUGIN_SCRATCH_BLOCK = 1ULL << 14;
static constexpr u32 VEC_INITIAL_CAP = 4U;

typedef struct StrNode {
    struct StrNode* next;
    ByteBuffer* text;
} StrNode;

typedef struct {
    u32* items;
    u32 count;
    u32 cap;
} U32Vec;

typedef struct OptNode {
    struct OptNode* next;
    ByteBuffer* key;
    ByteBuffer* value;
} OptNode;

typedef struct PluginRec {
    struct PluginRec* next;
    u32 id;
    PluginState state;
    ByteBuffer* name;
    ByteBuffer* version;
    ByteBuffer* desc;
    ByteBuffer* source;
    ByteBuffer* root_dir;
    ByteBuffer* last_err;
    StrNode* cmds;
    U32Vec subs;
    U32Vec maps;
    U32Vec unloads;
    U32Vec snips;
    StrNode* files;
    OptNode* opts;
    u32 declared_by;
    u32 file_author;
    bool by_user;
    bool unloading;
} PluginRec;

typedef struct ScopeFrame {
    struct ScopeFrame* prev;
    u32 plugin_id;
    u32 file_author;
    ByteBuffer* source;
    ByteBuffer* root_dir;
} ScopeFrame;

typedef struct {
    u32 plugin_id;
    u32 file_author;
    ByteSlice source;
    ByteSlice root_dir;
} ScopeSpec;

struct PluginManager {
    Allocator allocator;
    PluginRec* plugins;
    ScopeFrame* scope;
    StrNode* unloading;
    ByteBuffer* pending_name;
    ByteBuffer* pending_source;
    OptNode* pending_opts;
    bool pending_user;
    u32 next_id;
};

/**
 * allocate a ByteBuffer populated with an exact copy of source.
 *
 * @param allocator owning allocator.
 * @param source bytes to duplicate.
 * @param out_buf non-null output receiving the created buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus copy_slice(
    Allocator allocator,
    ByteSlice source,
    ByteBuffer** out_buf
) {
    ByteBuffer* buf = nullptr;
    TRY(byte_buffer_create(allocator, source.len, &buf));
    ExecStatus status = STATUS_OK;
    if (source.len > 0U) {
        status = byte_buffer_append(buf, source);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(buf);
        return status;
    }
    *out_buf = buf;
    return STATUS_OK;
}

/**
 * replace the contents of target with source bytes.
 *
 * @param target non-null destination byte buffer.
 * @param source source byte slice.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus assign_slice(ByteBuffer* target, ByteSlice source) {
    byte_buffer_clear(target);
    if (source.len == 0U) {
        return STATUS_OK;
    }
    return byte_buffer_append(target, source);
}

/**
 * release every node in a StrNode linked list.
 *
 * @param allocator owning allocator.
 * @param head head of the string list, or null.
 */
static void free_strs(Allocator allocator, StrNode* head) {
    while (head != nullptr) {
        StrNode* next = head->next;
        byte_buffer_destroy(head->text);
        allocator_delete(allocator, StrNode, head);
        head = next;
    }
}

/**
 * release every node in an OptNode linked list.
 *
 * @param allocator owning allocator.
 * @param head head of the option list, or null.
 */
static void free_opts(Allocator allocator, OptNode* head) {
    while (head != nullptr) {
        OptNode* next = head->next;
        byte_buffer_destroy(head->key);
        byte_buffer_destroy(head->value);
        allocator_delete(allocator, OptNode, head);
        head = next;
    }
}

/**
 * release the backing array of a U32Vec and zero its fields.
 *
 * @param allocator owning allocator.
 * @param vec vector to release.
 */
static void free_u32vec(Allocator allocator, U32Vec* vec) {
    if (vec->items != nullptr) {
        u64 bytes = static_cast(u64, vec->cap) * static_cast(u64, sizeof(u32));
        allocator_free(allocator, vec->items, bytes);
    }
    *vec = (U32Vec){ 0 };
}

/**
 * reserve vector capacity before committing owned resources.
 *
 * @param allocator owning allocator.
 * @param vec vector to grow.
 * @param extra number of additional entries.
 * @return success, overflow, or allocation failure.
 */
[[nodiscard]] static ExecStatus reserve_u32(Allocator allocator, U32Vec* vec, u32 extra) {
    if (extra > UINT32_MAX - vec->count) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 needed = vec->count + extra;
    if (needed <= vec->cap) {
        return STATUS_OK;
    }
    u32 cap = vec->cap;
    if (cap == 0U) {
        cap = VEC_INITIAL_CAP;
    }
    while (cap < needed) {
        if (cap > UINT32_MAX / 2U) {
            cap = needed;
            break;
        }
        cap *= 2U;
    }
    u64 size = static_cast(u64, sizeof(u32));
    ReallocSpec spec = {
        .memory = vec->items,
        .old_size = static_cast(u64, vec->cap) * size,
        .new_size = static_cast(u64, cap) * size,
        .alignment = static_cast(u64, alignof(u32)),
    };
    void* resized = nullptr;
    TRY(allocator_realloc(allocator, spec, &resized));
    vec->items = reinterpret_cast(u32*, resized);
    vec->cap = cap;
    return STATUS_OK;
}

/**
 * append an identifier, growing the vector when needed.
 *
 * @param allocator owning allocator.
 * @param vec destination vector.
 * @param value identifier to append.
 * @return success, overflow, or allocation failure.
 */
[[nodiscard]] static ExecStatus push_u32(Allocator allocator, U32Vec* vec, u32 value) {
    TRY(reserve_u32(allocator, vec, 1U));
    vec->items[vec->count] = value;
    vec->count += 1U;
    return STATUS_OK;
}

/**
 * return the StrNode matching text, or null when absent.
 *
 * @param head head of the string list.
 * @param text byte slice to search for.
 * @return matching node, or null.
 */
static StrNode* find_str(StrNode* head, ByteSlice text) {
    for (StrNode* node = head; node != nullptr; node = node->next) {
        if (slice_eq(byte_buffer_slice(node->text), text)) {
            return node;
        }
    }
    return nullptr;
}

/**
 * prepend a copy of text onto head if not already present.
 *
 * @param allocator owning allocator.
 * @param head pointer to list head pointer.
 * @param text byte slice to record.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus push_str(Allocator allocator, StrNode** head, ByteSlice text) {
    if (find_str(*head, text) != nullptr) {
        return STATUS_OK;
    }
    StrNode* node = nullptr;
    TRY(allocator_new(allocator, StrNode, &node));
    ExecStatus status = copy_slice(allocator, text, &node->text);
    if (status != STATUS_OK) {
        allocator_delete(allocator, StrNode, node);
        return status;
    }
    node->next = *head;
    *head = node;
    return STATUS_OK;
}

/**
 * unlink and free the first StrNode matching target.
 *
 * @param allocator owning allocator.
 * @param head pointer to list head pointer.
 * @param target byte slice to remove.
 */
static void remove_str(Allocator allocator, StrNode** head, ByteSlice target) {
    StrNode** link = head;
    while (*link != nullptr) {
        if (slice_eq(byte_buffer_slice((*link)->text), target)) {
            StrNode* doomed = *link;
            *link = doomed->next;
            byte_buffer_destroy(doomed->text);
            allocator_delete(allocator, StrNode, doomed);
            return;
        }
        link = &(*link)->next;
    }
}

/**
 * return true when a plugin with name is currently running its unload sequence.
 *
 * @param mgr plugin manager handle.
 * @param name plugin name slice to check.
 * @return true when name is recorded in mgr->unloading.
 */
static bool is_unloading(const PluginManager* mgr, ByteSlice name) {
    return find_str(mgr->unloading, name) != nullptr;
}

/**
 * look up an option entry matching key inside head.
 *
 * @param head option list head.
 * @param key option key slice.
 * @return matching OptNode, or null when absent.
 */
static OptNode* find_opt(OptNode* head, ByteSlice key) {
    for (OptNode* node = head; node != nullptr; node = node->next) {
        if (slice_eq(byte_buffer_slice(node->key), key)) {
            return node;
        }
    }
    return nullptr;
}

/**
 * insert or update key/value in an option list.
 *
 * @param allocator owning allocator.
 * @param head pointer to list head pointer.
 * @param key option name slice.
 * @param value option value slice.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus set_opt_node(
    Allocator allocator,
    OptNode** head,
    ByteSlice key,
    ByteSlice value
) {
    OptNode* existing = find_opt(*head, key);
    if (existing != nullptr) {
        return assign_slice(existing->value, value);
    }
    OptNode* node = nullptr;
    TRY(allocator_new(allocator, OptNode, &node));
    ExecStatus status = copy_slice(allocator, key, &node->key);
    if (status == STATUS_OK) {
        status = copy_slice(allocator, value, &node->value);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(node->key);
        byte_buffer_destroy(node->value);
        allocator_delete(allocator, OptNode, node);
        return status;
    }
    node->next = *head;
    *head = node;
    return STATUS_OK;
}

/**
 * free all heap resources owned by rec and delete rec itself.
 *
 * @param allocator owning allocator.
 * @param rec plugin record to free.
 */
static void free_plugin(Allocator allocator, PluginRec* rec) {
    byte_buffer_destroy(rec->name);
    byte_buffer_destroy(rec->version);
    byte_buffer_destroy(rec->desc);
    byte_buffer_destroy(rec->source);
    byte_buffer_destroy(rec->root_dir);
    byte_buffer_destroy(rec->last_err);
    free_strs(allocator, rec->cmds);
    free_strs(allocator, rec->files);
    free_u32vec(allocator, &rec->subs);
    free_u32vec(allocator, &rec->maps);
    free_u32vec(allocator, &rec->unloads);
    free_u32vec(allocator, &rec->snips);
    free_opts(allocator, rec->opts);
    allocator_delete(allocator, PluginRec, rec);
}

/**
 * locate a plugin record by exact name.
 *
 * @param mgr plugin manager handle.
 * @param name plugin name slice.
 * @return matching record, or null when absent.
 */
static PluginRec* find_plugin(PluginManager* mgr, ByteSlice name) {
    if (mgr == nullptr) {
        return nullptr;
    }
    for (PluginRec* rec = mgr->plugins; rec != nullptr; rec = rec->next) {
        if (slice_eq(byte_buffer_slice(rec->name), name)) {
            return rec;
        }
    }
    return nullptr;
}

/**
 * locate a plugin record by numeric identifier.
 *
 * @param mgr plugin manager handle.
 * @param plugin_id nonzero plugin identifier.
 * @return matching record, or null when absent.
 */
static PluginRec* find_by_id(PluginManager* mgr, u32 plugin_id) {
    if (mgr == nullptr || plugin_id == 0U) {
        return nullptr;
    }
    for (PluginRec* rec = mgr->plugins; rec != nullptr; rec = rec->next) {
        if (rec->id == plugin_id) {
            return rec;
        }
    }
    return nullptr;
}

/**
 * allocate a ScopeFrame without linking it onto mgr->scope.
 *
 * @param allocator owning allocator.
 * @param spec scope identity and borrowed source paths.
 * @param out_frame non-null output receiving the created frame.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus alloc_scope(
    Allocator allocator,
    ScopeSpec spec,
    ScopeFrame** out_frame
) {
    ScopeFrame* frame = nullptr;
    TRY(allocator_new(allocator, ScopeFrame, &frame));
    ExecStatus status = copy_slice(allocator, spec.source, &frame->source);
    if (status == STATUS_OK) {
        status = copy_slice(allocator, spec.root_dir, &frame->root_dir);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(frame->source);
        byte_buffer_destroy(frame->root_dir);
        allocator_delete(allocator, ScopeFrame, frame);
        return status;
    }
    frame->plugin_id = spec.plugin_id;
    frame->file_author = spec.file_author;
    *out_frame = frame;
    return STATUS_OK;
}

/**
 * release a ScopeFrame and its owned path buffers.
 *
 * @param allocator owning allocator.
 * @param frame scope frame to free, or null for a no-op.
 */
static void free_scope(Allocator allocator, ScopeFrame* frame) {
    if (frame == nullptr) {
        return;
    }
    byte_buffer_destroy(frame->source);
    byte_buffer_destroy(frame->root_dir);
    allocator_delete(allocator, ScopeFrame, frame);
}

/**
 * push a file or plugin scope frame onto mgr->scope.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id owning plugin id, or zero for a bare file scope.
 * @param source canonical source file path, or empty.
 * @param root_dir canonical parent directory path, or empty.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus push_scope(
    PluginManager* mgr,
    u32 plugin_id,
    u32 file_author,
    ByteSlice source,
    ByteSlice root_dir
) {
    ScopeFrame* frame = nullptr;
    ScopeSpec spec = {
        .plugin_id = plugin_id,
        .file_author = file_author,
        .source = source,
        .root_dir = root_dir,
    };
    TRY(alloc_scope(mgr->allocator, spec, &frame));
    frame->prev = mgr->scope;
    mgr->scope = frame;
    return STATUS_OK;
}

/**
 * pop and free the top scope frame on mgr->scope if non-empty.
 *
 * @param mgr non-null plugin manager handle.
 */
static void pop_scope(PluginManager* mgr) {
    ScopeFrame* frame = mgr->scope;
    if (frame == nullptr) {
        return;
    }
    mgr->scope = frame->prev;
    free_scope(mgr->allocator, frame);
}

/**
 * remove all commands, event hooks, keymaps, and snippets recorded on rec.
 *
 * @param workspace non-null workspace handle.
 * @param rec plugin record whose registered resources should be removed.
 */
static void remove_resources(Workspace* workspace, PluginRec* rec) {
    Allocator alloc = workspace->script->plugins->allocator;
    for (u32 idx = rec->maps.count; idx > 0U; idx -= 1U) {
        script_bridge_unmap_key(workspace, rec->maps.items[idx - 1U]);
    }
    rec->maps.count = 0U;
    for (u32 idx = rec->subs.count; idx > 0U; idx -= 1U) {
        script_event_remove(workspace, rec->subs.items[idx - 1U]);
    }
    rec->subs.count = 0U;
    for (u32 idx = rec->snips.count; idx > 0U; idx -= 1U) {
        script_snippets_remove(workspace, rec->snips.items[idx - 1U]);
    }
    rec->snips.count = 0U;
    for (StrNode* node = rec->cmds; node != nullptr; node = node->next) {
        script_cmd_remove(workspace, byte_buffer_slice(node->text));
    }
    free_strs(alloc, rec->cmds);
    rec->cmds = nullptr;
    free_strs(alloc, rec->files);
    rec->files = nullptr;
}

/**
 * release all unload callback GC roots recorded on rec, optionally invoking them first.
 *
 * @param workspace non-null workspace handle.
 * @param rec plugin record owning the unload callbacks.
 * @param invoke true to run each callback before releasing its root.
 */
static void release_unloads(Workspace* workspace, PluginRec* rec, bool invoke) {
    ScriptVm* vm = workspace->script->vm;
    rec->unloading = true;
    const u32 original_count = rec->unloads.count;
    for (u32 idx = original_count; idx > 0U; idx -= 1U) {
        u32 cb_id = rec->unloads.items[idx - 1U];
        if (invoke && vm != nullptr) {
            static_cast(void, script_vm_invoke(vm, cb_id, slice_empty()));
        }
        script_vm_release_callback(vm, cb_id);
    }
    for (u32 idx = rec->unloads.count; idx > original_count; idx -= 1U) {
        script_vm_release_callback(vm, rec->unloads.items[idx - 1U]);
    }
    rec->unloads.count = 0U;
    rec->unloading = false;
}

/**
 * unlink rec from mgr->plugins without freeing it.
 *
 * @param mgr non-null plugin manager handle.
 * @param target record pointer to unlink.
 */
static void unlink_plugin(PluginManager* mgr, PluginRec* target) {
    PluginRec** link = &mgr->plugins;
    while (*link != nullptr && *link != target) {
        link = &(*link)->next;
    }
    if (*link == target) {
        *link = target->next;
        target->next = nullptr;
    }
}

/**
 * unload and free an already-unlinked plugin record.
 *
 * @param workspace non-null workspace handle.
 * @param rec unlinked plugin record to tear down.
 */
static void unload_detached(Workspace* workspace, PluginRec* rec) {
    bool was_loaded = rec->state == PLUGIN_LOADED;
    release_unloads(workspace, rec, was_loaded);
    remove_resources(workspace, rec);
    free_plugin(workspace->script->plugins->allocator, rec);
}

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
 * return true when resolved lies strictly beneath canonical root_dir.
 *
 * @param root_dir canonical directory path without trailing slash (except "/").
 * @param resolved canonical candidate file path.
 * @return true when resolved is contained strictly inside root_dir.
 */
static bool is_under_root(ByteSlice root_dir, ByteSlice resolved) {
    if (root_dir.len == 0U || resolved.len == 0U) {
        return false;
    }
    if (root_dir.len == 1U && root_dir.ptr[0] == '/') {
        return resolved.len > 1U && resolved.ptr[0] == '/';
    }
    if (resolved.len <= root_dir.len) {
        return false;
    }
    if (memcmp(resolved.ptr, root_dir.ptr, root_dir.len) != 0) {
        return false;
    }
    return resolved.ptr[root_dir.len] == '/';
}

/**
 * allocate an empty plugin manager bound to allocator.
 *
 * @param allocator allocator backing plugin records and tracking lists.
 * @param out_mgr non-null output receiving the created manager handle.
 * @return success status STATUS_OK, or an invalid or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_create(Allocator allocator, PluginManager** out_mgr) {
    if (out_mgr == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    PluginManager* mgr = nullptr;
    TRY(allocator_new(allocator, PluginManager, &mgr));
    mgr->allocator = allocator;
    mgr->next_id = 1U;
    *out_mgr = mgr;
    return STATUS_OK;
}

/**
 * release all plugin records, scope frames, and tracking storage without running callbacks.
 *
 * @param mgr plugin manager handle to destroy, or null for a no-op.
 */
void plugin_mgr_destroy(PluginManager* mgr) {
    if (mgr == nullptr) {
        return;
    }
    while (mgr->scope != nullptr) {
        pop_scope(mgr);
    }
    PluginRec* rec = mgr->plugins;
    while (rec != nullptr) {
        PluginRec* next = rec->next;
        free_plugin(mgr->allocator, rec);
        rec = next;
    }
    mgr->plugins = nullptr;
    free_strs(mgr->allocator, mgr->unloading);
    mgr->unloading = nullptr;
    free_opts(mgr->allocator, mgr->pending_opts);
    mgr->pending_opts = nullptr;
    byte_buffer_destroy(mgr->pending_name);
    mgr->pending_name = nullptr;
    allocator_delete(mgr->allocator, PluginManager, mgr);
}

/**
 * report whether a plugin was declared by the user's own script.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id plugin identifier.
 * @return true when the user's script declared it.
 */
[[nodiscard]] bool plugin_mgr_by_user(const PluginManager* mgr, u32 plugin_id) {
    for (const PluginRec* rec = mgr->plugins; rec != nullptr; rec = rec->next) {
        if (rec->id == plugin_id) {
            return rec->by_user;
        }
    }
    return false;
}

/**
 * return the plugin id currently on top of the active load scope stack, or zero.
 *
 * @param mgr plugin manager handle, or null.
 * @return active plugin identifier, or zero when outside a plugin block.
 */
[[nodiscard]] u32 plugin_mgr_active_id(const PluginManager* mgr) {
    if (mgr == nullptr || mgr->scope == nullptr) {
        return 0U;
    }
    return mgr->scope->plugin_id;
}

/**
 * return the number of plugin records currently tracked.
 *
 * @param mgr plugin manager handle, or null.
 * @return count of loaded or errored plugins.
 */
[[nodiscard]] u32 plugin_mgr_count(const PluginManager* mgr) {
    if (mgr == nullptr) {
        return 0U;
    }
    u32 count = 0U;
    for (const PluginRec* rec = mgr->plugins; rec != nullptr; rec = rec->next) {
        count += 1U;
    }
    return count;
}

/**
 * record a command name as owned by plugin_id.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param name command primary name slice.
 * @return success status STATUS_OK, or a not-found or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_track_cmd(PluginManager* mgr, u32 plugin_id, ByteSlice name) {
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return push_str(mgr->allocator, &rec->cmds, name);
}

/**
 * record a workspace event bus subscription id as owned by plugin_id.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param sub_id nonzero bus subscription identifier.
 * @return success status STATUS_OK, or a not-found, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_track_evt(PluginManager* mgr, u32 plugin_id, u32 sub_id) {
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return push_u32(mgr->allocator, &rec->subs, sub_id);
}

/**
 * reserve snippet tracking before definitions are committed.
 *
 * @param mgr owning manager.
 * @param plugin_id owning plugin.
 * @param count maximum number of new definitions.
 * @return success, missing plugin, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus plugin_mgr_reserve_snips(PluginManager* mgr, u32 plugin_id, u32 count) {
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return reserve_u32(mgr->allocator, &rec->snips, count);
}

/**
 * record an id using previously reserved capacity.
 *
 * @param mgr owning manager.
 * @param plugin_id owning plugin, which must remain linked.
 * @param snippet_id newly committed definition.
 */
void plugin_mgr_track_snip(PluginManager* mgr, u32 plugin_id, u32 snippet_id) {
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr || rec->snips.count >= rec->snips.cap) {
        abort();
    }
    rec->snips.items[rec->snips.count] = snippet_id;
    rec->snips.count += 1U;
}

/**
 * record a keymap binding id as owned by plugin_id.
 *
 * @param mgr non-null plugin manager handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param map_id nonzero mapping identifier.
 * @return success status STATUS_OK, or a not-found, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_track_map(PluginManager* mgr, u32 plugin_id, u32 map_id) {
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return push_u32(mgr->allocator, &rec->maps, map_id);
}

/**
 * allocate and populate a new PluginRec from meta and current scope paths.
 *
 * @param mgr non-null plugin manager handle.
 * @param meta plugin metadata slices.
 * @param source canonical source file path, or empty.
 * @param root_dir canonical root directory path, or empty.
 * @param out_rec non-null output receiving the created record.
 * @return success status STATUS_OK, or an overflow or allocation error.
 */
[[nodiscard]] static ExecStatus alloc_plugin(
    PluginManager* mgr,
    const ScriptPluginMeta* meta,
    ByteSlice source,
    ByteSlice root_dir,
    PluginRec** out_rec
) {
    if (mgr->next_id == 0U) {
        return STATUS_ERR_OVERFLOW;
    }
    PluginRec* rec = nullptr;
    TRY(allocator_new(mgr->allocator, PluginRec, &rec));
    ExecStatus status = copy_slice(mgr->allocator, meta->name, &rec->name);
    if (status == STATUS_OK) {
        status = copy_slice(mgr->allocator, meta->version, &rec->version);
    }
    if (status == STATUS_OK) {
        status = copy_slice(mgr->allocator, meta->description, &rec->desc);
    }
    if (status == STATUS_OK) {
        status = copy_slice(mgr->allocator, source, &rec->source);
    }
    if (status == STATUS_OK) {
        status = copy_slice(mgr->allocator, root_dir, &rec->root_dir);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(mgr->allocator, 0U, &rec->last_err);
    }
    if (status != STATUS_OK) {
        free_plugin(mgr->allocator, rec);
        return status;
    }
    rec->id = mgr->next_id;
    mgr->next_id += 1U;
    rec->state = PLUGIN_LOADING;
    *out_rec = rec;
    return STATUS_OK;
}

/**
 * return the PluginManager owned by workspace, or null when uninitialized.
 *
 * @param workspace workspace handle.
 * @return plugin manager pointer, or null.
 */
static PluginManager* mgr_of(Workspace* workspace) {
    if (workspace == nullptr || workspace->script == nullptr) {
        return nullptr;
    }
    return workspace->script->plugins;
}

/**
 * steal pending reload options if they belong to name.
 *
 * @param mgr non-null plugin manager handle.
 * @param name plugin name slice being begun.
 * @return stolen option list, or null when absent or mismatched.
 */
static OptNode* take_pending_opts(PluginManager* mgr, ByteSlice name) {
    if (mgr->pending_opts == nullptr || mgr->pending_name == nullptr) {
        return nullptr;
    }
    if (!slice_eq(byte_buffer_slice(mgr->pending_name), name)) {
        return nullptr;
    }
    OptNode* taken = mgr->pending_opts;
    mgr->pending_opts = nullptr;
    return taken;
}

/**
 * switch the runtime to the plugin while preserving its caller.
 *
 * @param vm active scripting runtime.
 * @param rec plugin record being entered.
 */
static void enter_plugin_author(ScriptVm* vm, PluginRec* rec) {
    rec->declared_by = script_vm_set_author(vm, rec->id);
}

/**
 * remove a previous plugin after its unload hooks run while it remains linked.
 *
 * @param workspace workspace owning the plugin manager.
 * @param mgr active plugin manager.
 * @param old previous plugin record.
 * @param fresh new record whose name is used for the unloading guard.
 * @param out_opts destination receiving the old options.
 * @return success or allocation failure before changing the old record.
 */
[[nodiscard]] static ExecStatus replace_plugin(
    Workspace* workspace,
    PluginManager* mgr,
    PluginRec* old,
    PluginRec* fresh,
    OptNode** out_opts
) {
    ByteSlice name = byte_buffer_slice(fresh->name);
    TRY(push_str(mgr->allocator, &mgr->unloading, name));
    release_unloads(workspace, old, old->state == PLUGIN_LOADED);
    *out_opts = old->opts;
    old->opts = nullptr;
    unlink_plugin(mgr, old);
    remove_resources(workspace, old);
    free_plugin(mgr->allocator, old);
    remove_str(mgr->allocator, &mgr->unloading, name);
    return STATUS_OK;
}

/**
 * record user precedence and the source kind before a plugin is linked.
 *
 * @param mgr owning manager and current scope.
 * @param vm active runtime.
 * @param rec newly allocated plugin.
 */
static void set_authorship(const PluginManager* mgr, const ScriptVm* vm, PluginRec* rec) {
    u32 author = script_vm_author(vm);
    rec->by_user = author == SCRIPT_AUTHOR_USER || plugin_mgr_by_user(mgr, author);
    bool pending = mgr->pending_source != nullptr && mgr->scope != nullptr;
    if (author == PLUGIN_AUTHOR_FILE && pending) {
        if (slice_eq(
                byte_buffer_slice(mgr->pending_source), byte_buffer_slice(mgr->scope->source)
            )) {
            rec->by_user = mgr->pending_user;
        }
    }
    rec->file_author = SCRIPT_AUTHOR_USER;
    if (mgr->scope != nullptr) {
        rec->file_author = mgr->scope->file_author;
    }
}

/**
 * begin loading a plugin declared via Novus.plugin and push its active scope.
 *
 * @param context workspace handle.
 * @param meta plugin name, version, and description metadata.
 * @param out_id non-null output receiving the assigned plugin identifier.
 * @return success status STATUS_OK, or an invalid, conflict, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_begin(
    void* context,
    const ScriptPluginMeta* meta,
    u32* out_id
) {
    Workspace* workspace = static_cast(Workspace*, context);
    PluginManager* mgr = mgr_of(workspace);
    if (mgr == nullptr || meta == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (out_id == nullptr || meta->name.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    if (is_unloading(mgr, meta->name)) {
        return STATUS_ERR_CONFLICT;
    }
    ByteSlice source = slice_empty();
    ByteSlice root_dir = slice_empty();
    if (mgr->scope != nullptr) {
        source = byte_buffer_slice(mgr->scope->source);
        root_dir = byte_buffer_slice(mgr->scope->root_dir);
    }
    PluginRec* existing = find_plugin(mgr, meta->name);
    if (existing != nullptr) {
        if (existing->state == PLUGIN_LOADING) {
            return STATUS_ERR_CONFLICT;
        }
        if (!slice_eq(byte_buffer_slice(existing->source), source)) {
            return STATUS_ERR_CONFLICT;
        }
    }
    PluginRec* rec = nullptr;
    ScopeFrame* frame = nullptr;
    ExecStatus status = alloc_plugin(mgr, meta, source, root_dir, &rec);
    if (status == STATUS_OK) {
        set_authorship(mgr, workspace->script->vm, rec);
        ScopeSpec spec = {
            .plugin_id = rec->id,
            .file_author = rec->file_author,
            .source = source,
            .root_dir = root_dir,
        };
        status = alloc_scope(mgr->allocator, spec, &frame);
    }
    if (status != STATUS_OK) {
        if (rec != nullptr) {
            free_plugin(mgr->allocator, rec);
        }
        free_scope(mgr->allocator, frame);
        return status;
    }
    OptNode* saved_opts = nullptr;
    if (existing != nullptr) {
        status = replace_plugin(workspace, mgr, existing, rec, &saved_opts);
        if (status != STATUS_OK) {
            free_scope(mgr->allocator, frame);
            free_plugin(mgr->allocator, rec);
            return status;
        }
    } else {
        saved_opts = take_pending_opts(mgr, meta->name);
    }
    rec->opts = saved_opts;
    rec->next = mgr->plugins;
    mgr->plugins = rec;
    frame->prev = mgr->scope;
    mgr->scope = frame;
    enter_plugin_author(workspace->script->vm, rec);
    *out_id = rec->id;
    return STATUS_OK;
}

/**
 * finish loading a plugin, committing it on success or rolling back on failure.
 *
 * @param context workspace handle.
 * @param plugin_id identifier returned by plugin_mgr_begin.
 * @param ok true when the plugin block succeeded, false when it raised.
 * @param error formatted error message stored when ok is false.
 */
void plugin_mgr_end(void* context, u32 plugin_id, bool ok, ByteSlice error) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->plugins == nullptr) {
        return;
    }
    PluginManager* mgr = bridge->plugins;
    if (mgr->scope != nullptr && mgr->scope->plugin_id == plugin_id) {
        pop_scope(mgr);
    }
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return;
    }
    static_cast(void, script_vm_set_author(bridge->vm, rec->declared_by));
    if (ok) {
        rec->state = PLUGIN_LOADED;
        byte_buffer_clear(rec->last_err);
        return;
    }
    release_unloads(workspace, rec, false);
    remove_resources(workspace, rec);
    rec->state = PLUGIN_ERROR;
    static_cast(void, assign_slice(rec->last_err, error));
}

/**
 * resolve rel_path beneath root_dir, enforcing containment and regular file kind.
 *
 * @param allocator owning allocator for the temporary candidate path buffer.
 * @param scratch temporary arena for filesystem calls.
 * @param root_dir canonical plugin root directory.
 * @param rel_path relative path with optional .rb suffix.
 * @param resolved destination buffer receiving the canonicalized file path.
 * @return success status STATUS_OK, or an invalid, not-found, or allocation error.
 */
[[nodiscard]] static ExecStatus resolve_req_rel(
    Allocator allocator,
    Arena* scratch,
    ByteSlice root_dir,
    ByteSlice rel_path,
    ByteBuffer* resolved
) {
    ByteBuffer* candidate = nullptr;
    TRY(byte_buffer_create(allocator, 0U, &candidate));
    ExecStatus status = byte_buffer_append(candidate, root_dir);
    if (status == STATUS_OK) {
        status = byte_buffer_append(candidate, SLICE_LIT("/"));
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(candidate, rel_path);
    }
    if (status == STATUS_OK && !has_rb_suffix(rel_path)) {
        status = byte_buffer_append(candidate, SLICE_LIT(".rb"));
    }
    if (status == STATUS_OK) {
        status = fs_resolve_path(scratch, byte_buffer_slice(candidate), resolved);
    }
    byte_buffer_destroy(candidate);
    if (status != STATUS_OK) {
        return status;
    }
    ByteSlice res_slice = byte_buffer_slice(resolved);
    if (!is_under_root(root_dir, res_slice)) {
        return STATUS_ERR_INVALID;
    }
    FsKind kind = FS_KIND_NONE;
    TRY(fs_path_kind(scratch, res_slice, &kind));
    if (kind != FS_KIND_FILE) {
        return STATUS_ERR_NOT_FOUND;
    }
    return STATUS_OK;
}

/**
 * load a Ruby file relative to the active plugin or script root directory.
 *
 * @param context workspace handle.
 * @param rel_path relative path with optional .rb suffix.
 * @return success status STATUS_OK, or an invalid, not-found, I/O, or script error.
 */
[[nodiscard]] ExecStatus plugin_mgr_req_rel(void* context, ByteSlice rel_path) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->plugins == nullptr) {
        return STATUS_ERR_INVALID;
    }
    PluginManager* mgr = bridge->plugins;
    if (mgr->scope == nullptr || byte_buffer_length(mgr->scope->root_dir) == 0U) {
        return STATUS_ERR_INVALID;
    }
    if (rel_path.len == 0U || rel_path.ptr[0] == '/') {
        return STATUS_ERR_INVALID;
    }
    ByteSlice root_dir = byte_buffer_slice(mgr->scope->root_dir);
    ByteBuffer* resolved = nullptr;
    Arena* scratch = nullptr;
    TRY(byte_buffer_create(mgr->allocator, 0U, &resolved));
    ExecStatus status = arena_create(PLUGIN_SCRATCH_BLOCK, &scratch);
    if (status == STATUS_OK) {
        status = resolve_req_rel(mgr->allocator, scratch, root_dir, rel_path, resolved);
    }
    ByteSlice res_slice = byte_buffer_slice(resolved);
    bool already_loaded = false;
    bool pushed_file = false;
    u32 owner_id = mgr->scope->plugin_id;
    if (status == STATUS_OK && owner_id != 0U) {
        PluginRec* rec = find_by_id(mgr, owner_id);
        if (rec != nullptr && find_str(rec->files, res_slice) != nullptr) {
            already_loaded = true;
        } else if (rec != nullptr) {
            status = push_str(mgr->allocator, &rec->files, res_slice);
            if (status == STATUS_OK) {
                pushed_file = true;
            }
        }
    }
    if (status == STATUS_OK && !already_loaded) {
        status = plugin_mgr_push_scope(mgr, owner_id, res_slice, root_dir, mgr->scope->file_author);
        if (status == STATUS_OK) {
            status = script_vm_load_file(bridge->vm, scratch, res_slice);
            plugin_mgr_pop_scope(mgr);
        }
        if (status != STATUS_OK && pushed_file) {
            PluginRec* rec = find_by_id(mgr, owner_id);
            if (rec != nullptr) {
                remove_str(mgr->allocator, &rec->files, res_slice);
            }
        }
    }
    arena_destroy(scratch);
    byte_buffer_destroy(resolved);
    return status;
}

/**
 * register a Ruby callback id to run when plugin_id is unloaded.
 *
 * @param context workspace handle.
 * @param plugin_id nonzero owning plugin identifier.
 * @param callback_id nonzero VM callback identifier.
 * @return success status STATUS_OK, or a not-found, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus plugin_mgr_add_unload(void* context, u32 plugin_id, u32 callback_id) {
    Workspace* workspace = static_cast(Workspace*, context);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->plugins == nullptr) {
        return STATUS_ERR_INVALID;
    }
    PluginRec* rec = find_by_id(bridge->plugins, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    if (rec->unloading) {
        return STATUS_ERR_CONFLICT;
    }
    return push_u32(bridge->plugins->allocator, &rec->unloads, callback_id);
}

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
) {
    PluginManager* mgr = mgr_of(static_cast(Workspace*, context));
    if (mgr == nullptr || key.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return set_opt_node(mgr->allocator, &rec->opts, key, value);
}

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
) {
    PluginManager* mgr = mgr_of(static_cast(Workspace*, context));
    if (mgr == nullptr || out_value == nullptr) {
        return STATUS_ERR_INVALID;
    }
    PluginRec* rec = find_by_id(mgr, plugin_id);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    OptNode* opt = find_opt(rec->opts, key);
    if (opt == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return assign_slice(out_value, byte_buffer_slice(opt->value));
}

/**
 * store or overwrite an option on a plugin looked up by name.
 *
 * @param context workspace handle.
 * @param opt plugin name, option key, and option value descriptor.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND when unknown, or an error.
 */
[[nodiscard]] ExecStatus plugin_mgr_set_named(void* context, const ScriptPluginOpt* opt) {
    PluginManager* mgr = mgr_of(static_cast(Workspace*, context));
    if (mgr == nullptr || opt == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (opt->key.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    PluginRec* rec = find_plugin(mgr, opt->name);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    return set_opt_node(mgr->allocator, &rec->opts, opt->key, opt->value);
}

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
) {
    if (mgr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 source_author = PLUGIN_AUTHOR_FILE;
    if (file_author == SCRIPT_AUTHOR_USER) {
        source_author = SCRIPT_AUTHOR_USER;
    }
    return push_scope(mgr, plugin_id, source_author, source, root_dir);
}

/**
 * pop the top scope frame from mgr's active load scope stack.
 *
 * @param mgr plugin manager handle, or null.
 */
void plugin_mgr_pop_scope(PluginManager* mgr) {
    if (mgr != nullptr) {
        pop_scope(mgr);
    }
}

/**
 * unload a plugin by name, invoking on_unload hooks and releasing all resources.
 *
 * @param workspace non-null workspace handle.
 * @param name plugin name slice to unload.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND when absent, or conflict.
 */
[[nodiscard]] ExecStatus plugin_mgr_unload(Workspace* workspace, ByteSlice name) {
    assert(workspace != nullptr);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->plugins == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    PluginManager* mgr = bridge->plugins;
    if (is_unloading(mgr, name)) {
        return STATUS_ERR_CONFLICT;
    }
    PluginRec* rec = find_plugin(mgr, name);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    if (rec->state == PLUGIN_LOADING) {
        return STATUS_ERR_CONFLICT;
    }
    TRY(push_str(mgr->allocator, &mgr->unloading, name));
    release_unloads(workspace, rec, rec->state == PLUGIN_LOADED);
    unlink_plugin(mgr, rec);
    unload_detached(workspace, rec);
    remove_str(mgr->allocator, &mgr->unloading, name);
    return STATUS_OK;
}

/**
 * unload and reload a plugin from its recorded source path, preserving options.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for path resolution and file reads.
 * @param name plugin name slice to reload.
 * @return success status STATUS_OK, or a not-found, invalid, conflict, or script error.
 */
[[nodiscard]] ExecStatus plugin_mgr_reload(Workspace* workspace, Arena* scratch, ByteSlice name) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    ScriptBridge* bridge = workspace->script;
    if (bridge == nullptr || bridge->plugins == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    PluginManager* mgr = bridge->plugins;
    if (is_unloading(mgr, name)) {
        return STATUS_ERR_CONFLICT;
    }
    PluginRec* rec = find_plugin(mgr, name);
    if (rec == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    if (rec->state == PLUGIN_LOADING) {
        return STATUS_ERR_CONFLICT;
    }
    if (byte_buffer_length(rec->source) == 0U) {
        return STATUS_ERR_INVALID;
    }
    const u32 author = rec->file_author;
    const bool by_user = rec->by_user;
    ByteBuffer* source_copy = nullptr;
    TRY(copy_slice(mgr->allocator, byte_buffer_slice(rec->source), &source_copy));
    ByteBuffer* root_copy = nullptr;
    ExecStatus status = copy_slice(mgr->allocator, byte_buffer_slice(rec->root_dir), &root_copy);
    ByteBuffer* name_copy = nullptr;
    if (status == STATUS_OK) {
        status = copy_slice(mgr->allocator, name, &name_copy);
    }
    if (status == STATUS_OK) {
        status = push_str(mgr->allocator, &mgr->unloading, byte_buffer_slice(name_copy));
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(name_copy);
        byte_buffer_destroy(root_copy);
        byte_buffer_destroy(source_copy);
        return status;
    }
    release_unloads(workspace, rec, rec->state == PLUGIN_LOADED);
    OptNode* saved_opts = rec->opts;
    rec->opts = nullptr;
    unlink_plugin(mgr, rec);
    unload_detached(workspace, rec);
    remove_str(mgr->allocator, &mgr->unloading, byte_buffer_slice(name_copy));
    OptNode* prev_opts = mgr->pending_opts;
    ByteBuffer* prev_name = mgr->pending_name;
    ByteBuffer* prev_source = mgr->pending_source;
    bool prev_user = mgr->pending_user;
    mgr->pending_user = by_user;
    mgr->pending_opts = saved_opts;
    mgr->pending_name = name_copy;
    mgr->pending_source = source_copy;
    status = plugin_mgr_load_root(
        workspace, scratch, byte_buffer_slice(source_copy), byte_buffer_slice(root_copy), author
    );
    free_opts(mgr->allocator, mgr->pending_opts);
    byte_buffer_destroy(mgr->pending_name);
    mgr->pending_opts = prev_opts;
    mgr->pending_name = prev_name;
    mgr->pending_source = prev_source;
    mgr->pending_user = prev_user;
    byte_buffer_destroy(root_copy);
    byte_buffer_destroy(source_copy);
    return status;
}

/**
 * count nodes inside a StrNode linked list.
 *
 * @param head list head pointer, or null.
 * @return number of nodes in the list.
 */
static u32 count_strs(const StrNode* head) {
    u32 count = 0U;
    for (const StrNode* node = head; node != nullptr; node = node->next) {
        count += 1U;
    }
    return count;
}

/**
 * populate out_info with a borrowed snapshot of the plugin at zero-based index.
 *
 * @param mgr plugin manager handle, or null.
 * @param index zero-based index below plugin_mgr_count(mgr).
 * @param out_info non-null output receiving the snapshot.
 * @return true when index is in bounds, false otherwise.
 */
[[nodiscard]] bool plugin_mgr_info_at(const PluginManager* mgr, u32 index, PluginInfo* out_info) {
    if (mgr == nullptr || out_info == nullptr) {
        return false;
    }
    u32 cur = 0U;
    for (const PluginRec* rec = mgr->plugins; rec != nullptr; rec = rec->next) {
        if (cur == index) {
            *out_info = (PluginInfo){
                .name = byte_buffer_slice(rec->name),
                .version = byte_buffer_slice(rec->version),
                .source = byte_buffer_slice(rec->source),
                .last_err = byte_buffer_slice(rec->last_err),
                .state = rec->state,
                .cmd_count = count_strs(rec->cmds),
                .hook_count = rec->subs.count,
                .map_count = rec->maps.count,
            };
            return true;
        }
        cur += 1U;
    }
    return false;
}
