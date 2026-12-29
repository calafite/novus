/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "mruby_internal.h"

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/array.h>
#include <mruby/hash.h>
#include <mruby/string.h>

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
    if (len_i > static_cast(mrb_int, UINT32_MAX)) {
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
        if (!unpack_pick_item(mrb, RARRAY_PTR(arr)[index], &items[index])) {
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

/**
 * register command, event, keymap, and picker host methods on the Novus module.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_host_api(ScriptVm* vm) {
    mrb_state* mrb = vm->mrb;
    struct RClass* mod = vm->novus_mod;
    mrb_define_module_function(mrb, mod, "command", rb_command, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "on", rb_on, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "map", rb_map, MRB_ARGS_ARG(2, 1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "unmap", rb_unmap, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "pick", rb_pick, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
}
