/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "mruby_internal.h"

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/array.h>
#include <mruby/error.h>
#include <mruby/hash.h>
#include <mruby/string.h>
#include <mruby/variable.h>

static constexpr u32 SCRIPT_MAX_PICK_ITEMS = 65536U;

/**
 * extract a byte slice from a Ruby Symbol or String value.
 *
 * @param mrb active mruby interpreter state.
 * @param value symbol or string object.
 * @param out_slice non-null output receiving the borrowed bytes.
 * @return true when value is a Symbol or String.
 */
static bool sym_or_str_slice(mrb_state* mrb, mrb_value value, ByteSlice* out_slice) {
    if (mrb_symbol_p(value)) {
        mrb_int length = 0;
        const char* raw = mrb_sym_name_len(mrb, mrb_symbol(value), &length);
        *out_slice = slice_from_mrb(raw, length);
        return true;
    }
    if (mrb_string_p(value)) {
        *out_slice = slice_from_mrb(RSTRING_PTR(value), RSTRING_LEN(value));
        return true;
    }
    return false;
}

/**
 * look up a Ruby Hash field by symbol key first, then string key.
 *
 * @param mrb active mruby interpreter state.
 * @param hash hash object to query.
 * @param key null-terminated ASCII field name.
 * @param out_val non-null output receiving the found value.
 * @return true when either key exists in hash.
 */
static bool hash_find_field(mrb_state* mrb, mrb_value hash, const char* key, mrb_value* out_val) {
    mrb_value sym_key = mrb_symbol_value(mrb_intern_cstr(mrb, key));
    if (mrb_hash_key_p(mrb, hash, sym_key)) {
        *out_val = mrb_hash_get(mrb, hash, sym_key);
        return true;
    }
    mrb_value str_key = mrb_str_new_cstr(mrb, key);
    if (mrb_hash_key_p(mrb, hash, str_key)) {
        *out_val = mrb_hash_get(mrb, hash, str_key);
        return true;
    }
    return false;
}

/**
 * read an optional string field from a picker item Hash into out_slice.
 *
 * @param mrb active mruby interpreter state.
 * @param hash picker item Hash.
 * @param key field name to look up.
 * @param required true when missing or nil values must be rejected.
 * @param out_slice non-null output receiving the borrowed slice.
 * @return true when valid, false otherwise.
 */
static bool hash_read_str(
    mrb_state* mrb,
    mrb_value hash,
    const char* key,
    bool required,
    ByteSlice* out_slice
) {
    mrb_value val = mrb_nil_value();
    if (!hash_find_field(mrb, hash, key, &val) || mrb_nil_p(val)) {
        *out_slice = slice_empty();
        return !required;
    }
    if (!mrb_string_p(val)) {
        return false;
    }
    *out_slice = slice_from_mrb(RSTRING_PTR(val), RSTRING_LEN(val));
    return true;
}

/**
 * read an optional non-negative 1-based line number from a picker item Hash.
 *
 * @param mrb active mruby interpreter state.
 * @param hash picker item Hash.
 * @param out_line non-null output receiving the parsed line or zero.
 * @return true when absent, nil, or a valid u32 integer.
 */
static bool hash_read_line(mrb_state* mrb, mrb_value hash, u32* out_line) {
    *out_line = 0U;
    mrb_value val = mrb_nil_value();
    if (!hash_find_field(mrb, hash, "line", &val) || mrb_nil_p(val)) {
        return true;
    }
    if (!mrb_integer_p(val)) {
        return false;
    }
    mrb_int raw = mrb_integer(val);
    if (raw < 0 || raw > static_cast(mrb_int, UINT32_MAX)) {
        return false;
    }
    *out_line = static_cast(u32, raw);
    return true;
}

/**
 * decode one Ruby String or Hash element into a ScriptPickItem record.
 *
 * @param mrb active mruby interpreter state.
 * @param entry array element to decode.
 * @param out_item non-null output receiving the decoded item.
 * @return true when entry conforms to the picker item schema.
 */
static bool unpack_pick_item(mrb_state* mrb, mrb_value entry, ScriptPickItem* out_item) {
    *out_item = (ScriptPickItem){ 0 };
    if (mrb_string_p(entry)) {
        out_item->label = slice_from_mrb(RSTRING_PTR(entry), RSTRING_LEN(entry));
        return true;
    }
    if (!mrb_hash_p(entry)) {
        return false;
    }
    if (!hash_read_str(mrb, entry, "label", true, &out_item->label)) {
        return false;
    }
    if (!hash_read_str(mrb, entry, "value", false, &out_item->value)) {
        return false;
    }
    if (!hash_read_str(mrb, entry, "path", false, &out_item->path)) {
        return false;
    }
    return hash_read_line(mrb, entry, &out_item->line);
}

/**
 * allocate and populate a ScriptPickItem array from a Ruby Array.
 *
 * @param mrb active mruby interpreter state.
 * @param vm active scripting runtime supplying the allocator.
 * @param arr array of Strings or Hashes.
 * @param out_items output receiving allocated array (null when count is zero).
 * @param out_count output receiving element count.
 * @return null on success, or a static error message describing the failure.
 */
static const char* unpack_pick_list(
    mrb_state* mrb,
    ScriptVm* vm,
    mrb_value arr,
    ScriptPickItem** out_items,
    u32* out_count
) {
    *out_items = nullptr;
    *out_count = 0U;
    mrb_int len_i = RARRAY_LEN(arr);
    if (len_i == 0) {
        return nullptr;
    }
    if (len_i > static_cast(mrb_int, SCRIPT_MAX_PICK_ITEMS)) {
        return "too many picker items";
    }
    u32 count = static_cast(u32, len_i);
    u64 bytes = static_cast(u64, count) * static_cast(u64, sizeof(ScriptPickItem));
    void* raw = nullptr;
    if (allocator_alloc(vm->allocator, bytes, alignof(ScriptPickItem), &raw) != STATUS_OK) {
        return "out of memory";
    }
    ScriptPickItem* items = reinterpret_cast(ScriptPickItem*, raw);
    for (u32 index = 0U; index < count; index += 1U) {
        int ai = mrb_gc_arena_save(mrb);
        bool ok = unpack_pick_item(mrb, RARRAY_PTR(arr)[index], &items[index]);
        mrb_gc_arena_restore(mrb, ai);
        if (!ok) {
            allocator_free(vm->allocator, raw, bytes);
            return "invalid picker item";
        }
    }
    *out_items = items;
    *out_count = count;
    return nullptr;
}

/**
 * implement Novus.command(name, &block) registering a custom ex command.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_command(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "s&", &raw, &length, &block);
    if (mrb_nil_p(block)) {
        return raise_host_error(mrb, "Novus.command requires a block");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 callback_id = 0U;
    if (script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        return raise_host_error(mrb, "failed to store command callback");
    }
    ExecStatus status =
        vm->port.host.register_command(vm->port.context, slice_from_mrb(raw, length), callback_id);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        return raise_host_error(mrb, "failed to register command");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.on(event_sym, &block) subscribing to a workspace lifecycle event.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_on(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    mrb_value event_value = mrb_nil_value();
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "o&", &event_value, &block);
    ByteSlice event_name = slice_empty();
    if (!sym_or_str_slice(mrb, event_value, &event_name)) {
        return raise_host_error(mrb, "Novus.on expects a symbol or string event name");
    }
    if (mrb_nil_p(block)) {
        return raise_host_error(mrb, "Novus.on requires a block");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 callback_id = 0U;
    if (script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        return raise_host_error(mrb, "failed to store event callback");
    }
    ExecStatus status = vm->port.host.subscribe_event(vm->port.context, event_name, callback_id);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        return raise_host_error(mrb, "failed to subscribe to event");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.map(mode, key, cmd = nil, &block) binding a key chord.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return integer map_id suitable for Novus.unmap.
 */
static mrb_value rb_map(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    mrb_value mode_val = mrb_nil_value();
    const char* key_raw = nullptr;
    mrb_int key_len = 0;
    mrb_value cmd_val = mrb_nil_value();
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "os|o&", &mode_val, &key_raw, &key_len, &cmd_val, &block);

    ByteSlice mode = slice_empty();
    if (!sym_or_str_slice(mrb, mode_val, &mode)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "Novus.map expects a symbol or string mode");
        return mrb_nil_value();
    }
    bool has_cmd = !mrb_nil_p(cmd_val);
    bool has_block = !mrb_nil_p(block);
    if (!has_cmd && !has_block) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "Novus.map requires a command or block");
        return mrb_nil_value();
    }
    if (has_cmd && has_block) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "Novus.map accepts either a command or a block");
        return mrb_nil_value();
    }
    ByteSlice command = slice_empty();
    if (has_cmd) {
        if (!mrb_string_p(cmd_val)) {
            mrb_raise(mrb, E_ARGUMENT_ERROR, "Novus.map command must be a string");
            return mrb_nil_value();
        }
        command = slice_from_mrb(RSTRING_PTR(cmd_val), RSTRING_LEN(cmd_val));
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 callback_id = 0U;
    if (has_block && script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        return raise_host_error(mrb, "failed to store keymap callback");
    }
    ScriptKeySpec spec = {
        .mode = mode,
        .key = slice_from_mrb(key_raw, key_len),
        .command = command,
        .callback_id = callback_id,
    };
    u32 map_id = 0U;
    ExecStatus status = vm->port.host.map_key(vm->port.context, &spec, &map_id);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        return raise_host_error(mrb, "failed to bind key");
    }
    return mrb_int_value(mrb, static_cast(mrb_int, map_id));
}

/**
 * implement Novus.unmap(map_id) restoring the prior binding for map_id.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_unmap(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    mrb_int map_id = 0;
    mrb_get_args(mrb, "i", &map_id);
    if (map_id <= 0 || map_id > static_cast(mrb_int, UINT32_MAX)) {
        return mrb_nil_value();
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    vm->port.host.unmap_key(vm->port.context, static_cast(u32, map_id));
    return mrb_nil_value();
}

/**
 * implement Novus.pick(items, &block) opening the host fuzzy picker.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_pick(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    mrb_value arr = mrb_nil_value();
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "A&", &arr, &block);
    if (mrb_nil_p(block)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "Novus.pick requires a block");
        return mrb_nil_value();
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptPickItem* items = nullptr;
    u32 count = 0U;
    const char* err = unpack_pick_list(mrb, vm, arr, &items, &count);
    if (err != nullptr) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, err);
        return mrb_nil_value();
    }
    u32 callback_id = 0U;
    u64 bytes = static_cast(u64, count) * static_cast(u64, sizeof(ScriptPickItem));
    if (script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        allocator_free(vm->allocator, items, bytes);
        return raise_host_error(mrb, "failed to store picker callback");
    }
    ExecStatus status = vm->port.ui.open_picker(vm->port.context, items, count, callback_id);
    allocator_free(vm->allocator, items, bytes);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        return raise_host_error(mrb, "failed to open picker");
    }
    return mrb_nil_value();
}

typedef struct {
    ScriptVm* vm;
    u32 plugin_id;
    const ScriptPluginMeta* meta;
    mrb_value block;
    mrb_value plugin_obj;
} PluginBodyCtx;

typedef struct {
    mrb_value exc_val;
} FormatExcCtx;

/**
 * read the non-negative @id integer instance variable from a plugin wrapper.
 *
 * @param mrb active mruby interpreter state.
 * @param self plugin wrapper object owning @id.
 * @return extracted u32 plugin identifier, or zero when invalid.
 */
static u32 plugin_id_of(mrb_state* mrb, mrb_value self) {
    mrb_value id_val = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@id"));
    if (!mrb_integer_p(id_val)) {
        return 0U;
    }
    mrb_int raw = mrb_integer(id_val);
    if (raw <= 0 || raw > static_cast(mrb_int, UINT32_MAX)) {
        return 0U;
    }
    return static_cast(u32, raw);
}

/**
 * encode a Ruby option value into a borrowed byte slice, pinning any new String.
 *
 * @param mrb active mruby interpreter state.
 * @param value boolean, string, or stringifiable Ruby value.
 * @param out_slice non-null output receiving the encoded bytes.
 * @return value holding the backing storage for out_slice.
 */
static mrb_value encode_opt_val(mrb_state* mrb, mrb_value value, ByteSlice* out_slice) {
    if (mrb_true_p(value)) {
        *out_slice = SLICE_LIT("true");
        return value;
    }
    if (mrb_false_p(value)) {
        *out_slice = SLICE_LIT("false");
        return value;
    }
    mrb_value str_val = mrb_obj_as_string(mrb, value);
    *out_slice = slice_from_mrb(RSTRING_PTR(str_val), RSTRING_LEN(str_val));
    return str_val;
}

/**
 * format an exception object into a Ruby String without leaving mrb->exc set.
 *
 * @param mrb active mruby interpreter state.
 * @param exc_val exception object to render.
 * @return formatted string value describing the exception.
 */
static mrb_value format_exc_str(mrb_state* mrb, mrb_value exc_val) {
    mrb_value text = mrb_funcall(mrb, exc_val, "to_s", 0);
    if (mrb->exc != nullptr) {
        mrb->exc = nullptr;
        text = mrb_inspect(mrb, exc_val);
    }
    if (mrb->exc != nullptr || !mrb_string_p(text)) {
        mrb->exc = nullptr;
        return mrb_str_new_cstr(mrb, "ruby error");
    }
    return text;
}

/**
 * format an exception object under mrb_protect_error.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to FormatExcCtx carrying the exception value.
 * @return formatted string value describing the exception.
 */
static mrb_value format_exc_body(mrb_state* mrb, void* user_data) {
    FormatExcCtx* ctx = reinterpret_cast(FormatExcCtx*, user_data);
    return format_exc_str(mrb, ctx->exc_val);
}

/**
 * allocate a Novus::Plugin object and invoke its definition block under mrb_protect_error.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to PluginBodyCtx carrying metadata, block, and output object.
 * @return block return value.
 */
static mrb_value plugin_call_body(mrb_state* mrb, void* user_data) {
    PluginBodyCtx* ctx = reinterpret_cast(PluginBodyCtx*, user_data);
    mrb_value args[4] = {
        mrb_int_value(mrb, static_cast(mrb_int, ctx->plugin_id)),
        str_from_slice(mrb, ctx->meta->name),
        str_from_slice(mrb, ctx->meta->version),
        str_from_slice(mrb, ctx->meta->description),
    };
    ctx->plugin_obj = mrb_obj_new(mrb, ctx->vm->plugin_cls, 4, args);
    return mrb_yield_argv(mrb, ctx->block, 1, &ctx->plugin_obj);
}

/**
 * finish plugin registration and re-raise a failed definition block.
 *
 * the plugin transaction is rolled back on failure and committed on success.
 * exception formatting is protected so a broken exception string conversion
 * cannot prevent the rollback.
 *
 * @param mrb active mruby interpreter state.
 * @param vm runtime owning the plugin transaction.
 * @param body_ctx plugin identity and wrapper captured for the definition block.
 * @param failed true when the definition block raised or exceeded its budget.
 * @param outcome protected block result or raised exception.
 * @return plugin object on success; raises the original exception on failure.
 */
static mrb_value finish_plugin_body(
    mrb_state* mrb,
    ScriptVm* vm,
    const PluginBodyCtx* body_ctx,
    bool failed,
    mrb_value outcome
) {
    if (!failed) {
        vm->port.plugin.end(vm->port.context, body_ctx->plugin_id, true, slice_empty());
        return body_ctx->plugin_obj;
    }
    FormatExcCtx fmt_ctx = { .exc_val = outcome };
    mrb_bool fmt_failed = false;
    mrb_value err_str = mrb_protect_error(mrb, format_exc_body, &fmt_ctx, &fmt_failed);
    ByteSlice err_slice = SLICE_LIT("plugin error");
    bool fmt_ok = !fmt_failed && mrb->exc == nullptr;
    if (fmt_ok && mrb_string_p(err_str)) {
        err_slice = slice_from_mrb(RSTRING_PTR(err_str), RSTRING_LEN(err_str));
    } else {
        mrb->exc = nullptr;
    }
    vm->port.plugin.end(vm->port.context, body_ctx->plugin_id, false, err_slice);
    mrb_exc_raise(mrb, outcome);
    return mrb_nil_value();
}

/**
 * parse optional version and description from positional args or a metadata hash.
 *
 * @param mrb active mruby interpreter state.
 * @param arg1 optional version String or Hash containing version/description.
 * @param arg2 optional description String.
 * @param out_ver non-null output receiving the borrowed version slice.
 * @param out_desc non-null output receiving the borrowed description slice.
 * @return true when arguments conform to a supported Novus.plugin signature.
 */
static bool parse_plugin_meta(
    mrb_state* mrb,
    mrb_value arg1,
    mrb_value arg2,
    ByteSlice* out_ver,
    ByteSlice* out_desc
) {
    *out_ver = SLICE_LIT("0.0.0");
    *out_desc = slice_empty();
    if (mrb_hash_p(arg1)) {
        if (!hash_read_str(mrb, arg1, "version", false, out_ver)) {
            return false;
        }
        if (out_ver->len == 0U) {
            *out_ver = SLICE_LIT("0.0.0");
        }
        return hash_read_str(mrb, arg1, "description", false, out_desc);
    }
    if (!mrb_nil_p(arg1)) {
        if (!mrb_string_p(arg1)) {
            return false;
        }
        *out_ver = slice_from_mrb(RSTRING_PTR(arg1), RSTRING_LEN(arg1));
    }
    if (!mrb_nil_p(arg2)) {
        if (!mrb_string_p(arg2)) {
            return false;
        }
        *out_desc = slice_from_mrb(RSTRING_PTR(arg2), RSTRING_LEN(arg2));
    }
    return true;
}

/**
 * implement Novus.plugin(name, version = '0.0.0', description = '') { |p| ... }.
 *
 * rolls back every command, event hook, and keymap registered inside the block
 * if the block raises any Ruby exception.
 * a spent processor budget also fails registration if the block rescues timeout.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return initialized Novus::Plugin object on success.
 */
static mrb_value rb_plugin(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    const char* name_raw = nullptr;
    mrb_int name_len = 0;
    mrb_value arg1 = mrb_nil_value();
    mrb_value arg2 = mrb_nil_value();
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "s|oo&", &name_raw, &name_len, &arg1, &arg2, &block);
    if (mrb_nil_p(block)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "Novus.plugin requires a block");
        return mrb_nil_value();
    }
    ByteSlice ver = slice_empty();
    ByteSlice desc = slice_empty();
    if (!parse_plugin_meta(mrb, arg1, arg2, &ver, &desc)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "invalid plugin metadata");
        return mrb_nil_value();
    }
    ScriptPluginMeta meta = {
        .name = slice_from_mrb(name_raw, name_len),
        .version = ver,
        .description = desc,
    };
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 plugin_id = 0U;
    ExecStatus status = vm->port.plugin.begin(vm->port.context, &meta, &plugin_id);
    if (status == STATUS_ERR_CONFLICT) {
        return raise_host_error(mrb, "plugin name conflict");
    }
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to begin plugin");
    }
    PluginBodyCtx body_ctx = {
        .vm = vm,
        .plugin_id = plugin_id,
        .meta = &meta,
        .block = block,
        .plugin_obj = mrb_nil_value(),
    };
    mrb_bool failed = false;
    mrb_value outcome = mrb_protect_error(mrb, plugin_call_body, &body_ctx, &failed);
    if (!failed && mrb->exc != nullptr) {
        outcome = mrb_obj_value(mrb->exc);
        mrb->exc = nullptr;
        failed = true;
    }
    const bool raise_timeout = !failed && mrb->exc == nullptr && vm->budget.spent;
    if (raise_timeout) {
        outcome = mrb_protect_error(mrb, script_raise_timeout, nullptr, &failed);
    }
    return finish_plugin_body(mrb, vm, &body_ctx, failed, outcome);
}

/**
 * implement Novus.plugin_option(plugin_name, key, value) for post-load configuration.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return assigned value.
 */
static mrb_value rb_plugin_option(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    mrb_value name_val = mrb_nil_value();
    mrb_value key_val = mrb_nil_value();
    mrb_value val_obj = mrb_nil_value();
    mrb_get_args(mrb, "ooo", &name_val, &key_val, &val_obj);
    ByteSlice name = slice_empty();
    ByteSlice key = slice_empty();
    if (!sym_or_str_slice(mrb, name_val, &name) || !sym_or_str_slice(mrb, key_val, &key)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "plugin name and option key must be strings or symbols");
        return mrb_nil_value();
    }
    ByteSlice val_slice = slice_empty();
    mrb_value pinned = encode_opt_val(mrb, val_obj, &val_slice);
    static_cast(void, pinned);
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptPluginOpt opt = {
        .name = name,
        .key = key,
        .value = val_slice,
    };
    ExecStatus status = vm->port.plugin.set_named_opt(vm->port.context, &opt);
    if (status == STATUS_ERR_NOT_FOUND) {
        return raise_host_error(mrb, "unknown plugin");
    }
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to set plugin option");
    }
    return val_obj;
}

/**
 * implement require_relative(rel_path) for both Novus and Novus::Plugin.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver object.
 * @return true on success.
 */
static mrb_value rb_require_rel(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.plugin.require_rel(vm->port.context, slice_from_mrb(raw, length));
    if (status == STATUS_ERR_INVALID) {
        return raise_host_error(mrb, "require_relative path invalid or escapes plugin root");
    }
    if (status == STATUS_ERR_NOT_FOUND) {
        return raise_host_error(mrb, "require_relative file not found");
    }
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "require_relative failed");
    }
    return mrb_true_value();
}

/**
 * implement Novus::Plugin#on_unload(&block).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Plugin object.
 * @return nil.
 */
static mrb_value rb_plug_unload(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "&", &block);
    if (mrb_nil_p(block)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "on_unload requires a block");
        return mrb_nil_value();
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 plugin_id = plugin_id_of(mrb, self);
    u32 callback_id = 0U;
    if (script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        return raise_host_error(mrb, "failed to store unload callback");
    }
    ExecStatus status = vm->port.plugin.add_unload(vm->port.context, plugin_id, callback_id);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        if (status == STATUS_ERR_CONFLICT) {
            return raise_host_error(mrb, "plugin is unloading");
        }
        return raise_host_error(mrb, "failed to register unload callback");
    }
    return mrb_nil_value();
}

/**
 * implement Novus::Plugin#option(key, default_value).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Plugin object.
 * @return existing option value or the newly stored default.
 */
static mrb_value rb_plug_opt(mrb_state* mrb, mrb_value self) {
    mrb_value key_val = mrb_nil_value();
    mrb_value def_val = mrb_nil_value();
    mrb_get_args(mrb, "oo", &key_val, &def_val);
    ByteSlice key = slice_empty();
    if (!sym_or_str_slice(mrb, key_val, &key)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "option key must be a string or symbol");
        return mrb_nil_value();
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 plugin_id = plugin_id_of(mrb, self);
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.plugin.get_option(vm->port.context, plugin_id, key, temp);
    if (status == STATUS_OK) {
        ByteSlice found = byte_buffer_slice(temp);
        if (mrb_true_p(def_val) || mrb_false_p(def_val)) {
            if (slice_eq(found, SLICE_LIT("true"))) {
                byte_buffer_destroy(temp);
                return mrb_true_value();
            }
            if (slice_eq(found, SLICE_LIT("false"))) {
                byte_buffer_destroy(temp);
                return mrb_false_value();
            }
        }
        return script_str_from_buf(mrb, temp);
    }
    byte_buffer_destroy(temp);
    if (status != STATUS_ERR_NOT_FOUND) {
        return raise_host_error(mrb, "failed to read plugin option");
    }
    script_deny_expanding(mrb);
    ByteSlice val_slice = slice_empty();
    mrb_value pinned = encode_opt_val(mrb, def_val, &val_slice);
    static_cast(void, pinned);
    if (vm->port.plugin.set_option(vm->port.context, plugin_id, key, val_slice) != STATUS_OK) {
        return raise_host_error(mrb, "failed to set plugin option");
    }
    return def_val;
}

/**
 * implement Novus::Plugin#config(key).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Plugin object.
 * @return stored string option value, or nil when unset.
 */
static mrb_value rb_plug_cfg(mrb_state* mrb, mrb_value self) {
    mrb_value key_val = mrb_nil_value();
    mrb_get_args(mrb, "o", &key_val);
    ByteSlice key = slice_empty();
    if (!sym_or_str_slice(mrb, key_val, &key)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "option key must be a string or symbol");
        return mrb_nil_value();
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 plugin_id = plugin_id_of(mrb, self);
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.plugin.get_option(vm->port.context, plugin_id, key, temp);
    if (status == STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(temp);
        return mrb_nil_value();
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(temp);
        return raise_host_error(mrb, "failed to read plugin option");
    }
    return script_str_from_buf(mrb, temp);
}

/**
 * implement Novus::Plugin#set_option(key, value).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Plugin object.
 * @return assigned value.
 */
static mrb_value rb_plug_set_opt(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    mrb_value key_val = mrb_nil_value();
    mrb_value val_obj = mrb_nil_value();
    mrb_get_args(mrb, "oo", &key_val, &val_obj);
    ByteSlice key = slice_empty();
    if (!sym_or_str_slice(mrb, key_val, &key)) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "option key must be a string or symbol");
        return mrb_nil_value();
    }
    ByteSlice val_slice = slice_empty();
    mrb_value pinned = encode_opt_val(mrb, val_obj, &val_slice);
    static_cast(void, pinned);
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 plugin_id = plugin_id_of(mrb, self);
    if (vm->port.plugin.set_option(vm->port.context, plugin_id, key, val_slice) != STATUS_OK) {
        return raise_host_error(mrb, "failed to set plugin option");
    }
    return val_obj;
}

/**
 * register command, event, keymap, picker, and plugin methods on Novus.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_host_api(ScriptVm* vm) {
    mrb_state* mrb = vm->mrb;
    struct RClass* mod = vm->novus_mod;
    struct RClass* pcls = vm->plugin_cls;
    mrb_define_module_function(mrb, mod, "command", rb_command, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "on", rb_on, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "map", rb_map, MRB_ARGS_ARG(2, 1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "unmap", rb_unmap, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "pick", rb_pick, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(
        mrb, mod, "plugin", rb_plugin, MRB_ARGS_ARG(1, 2) | MRB_ARGS_BLOCK()
    );
    mrb_define_module_function(mrb, mod, "plugin_option", rb_plugin_option, MRB_ARGS_REQ(3));
    mrb_define_module_function(mrb, mod, "require_relative", rb_require_rel, MRB_ARGS_REQ(1));
    mrb_define_method(mrb, pcls, "on_unload", rb_plug_unload, MRB_ARGS_BLOCK());
    mrb_define_method(mrb, pcls, "option", rb_plug_opt, MRB_ARGS_REQ(2));
    mrb_define_method(mrb, pcls, "config", rb_plug_cfg, MRB_ARGS_REQ(1));
    mrb_define_method(mrb, pcls, "set_option", rb_plug_set_opt, MRB_ARGS_REQ(2));
    mrb_define_method(mrb, pcls, "require_relative", rb_require_rel, MRB_ARGS_REQ(1));
}
