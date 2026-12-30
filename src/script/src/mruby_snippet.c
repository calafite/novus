/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#include "mruby_internal.h"

#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/array.h>
#include <mruby/string.h>

#include <string.h>

static constexpr mrb_int LANG_MAX = 64;

/**
 * create an empty buffer for one port call, raising when memory runs out.
 *
 * @param mrb active mruby interpreter state.
 * @return buffer owned by the caller.
 */
static ByteBuffer* new_buffer(mrb_state* mrb) {
    ByteBuffer* buffer = nullptr;
    if (byte_buffer_create(vm_from_mrb(mrb)->allocator, 0U, &buffer) != STATUS_OK) {
        static_cast(void, raise_host_error(mrb, "out of memory"));
    }
    return buffer;
}

/**
 * turn a port result into a string, or nil when there is nothing to report.
 *
 * @param mrb active mruby interpreter state.
 * @param buffer result buffer, consumed here.
 * @return copied string, or nil for an empty buffer.
 */
static mrb_value take_optional(mrb_state* mrb, ByteBuffer* buffer) {
    if (byte_buffer_length(buffer) == 0U) {
        byte_buffer_destroy(buffer);
        return mrb_nil_value();
    }
    return script_str_from_buf(mrb, buffer);
}

/**
 * view a Ruby string as a path, rejecting the NUL that would truncate it.
 *
 * @param mrb active mruby interpreter state.
 * @param path string value from Ruby.
 * @return slice borrowed from the string.
 */
static ByteSlice path_slice(mrb_state* mrb, mrb_value path) {
    ByteSlice bytes = slice_from_mrb(RSTRING_PTR(path), RSTRING_LEN(path));
    if (bytes.len > 0U && memchr(bytes.ptr, 0, bytes.len) != nullptr) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "path contains NUL");
    }
    return bytes;
}

/**
 * implement Novus.time(format).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return formatted local time.
 */
static mrb_value rb_time(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* text = new_buffer(mrb);
    ByteSlice format = slice_from_mrb(raw, length);
    if (vm->port.host.local_time(vm->port.context, format, text) != STATUS_OK) {
        byte_buffer_destroy(text);
        return raise_host_error(mrb, "cannot format the time");
    }
    return script_str_from_buf(mrb, text);
}

/**
 * describe why a file could not be read.
 *
 * @param status failure reported by the host.
 * @return static reason text.
 */
static const char* read_reason(ExecStatus status) {
    if (status == STATUS_ERR_NOT_FOUND) {
        return "not found";
    }
    if (status == STATUS_ERR_INVALID) {
        return "not a regular file";
    }
    if (status == STATUS_ERR_OVERFLOW) {
        return "larger than 1 MiB";
    }
    return "read failed";
}

/**
 * implement Novus.read(path).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return file bytes as a string.
 */
static mrb_value rb_read(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_value path = mrb_nil_value();
    mrb_get_args(mrb, "S", &path);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteSlice bytes = path_slice(mrb, path);
    ByteBuffer* text = new_buffer(mrb);
    ExecStatus status = vm->port.host.read_file(vm->port.context, bytes, text);
    if (status != STATUS_OK) {
        byte_buffer_destroy(text);
        mrb_raisef(mrb, E_RUNTIME_ERROR, "cannot read %v: %s", path, read_reason(status));
    }
    return script_str_from_buf(mrb, text);
}

/**
 * describe why a directory could not be listed.
 *
 * @param status failure reported by the host.
 * @return static reason text.
 */
static const char* list_reason(ExecStatus status) {
    if (status == STATUS_ERR_NOT_FOUND) {
        return "not found";
    }
    if (status == STATUS_ERR_INVALID) {
        return "not a directory";
    }
    if (status == STATUS_ERR_OVERFLOW) {
        return "too many entries";
    }
    return "read failed";
}

/**
 * implement the NUL-separated listing behind Novus.list_dir(path).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return entry names, each followed by a NUL.
 */
static mrb_value rb_list_dir(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_value path = mrb_nil_value();
    mrb_get_args(mrb, "S", &path);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteSlice bytes = path_slice(mrb, path);
    ByteBuffer* names = new_buffer(mrb);
    ExecStatus status = vm->port.host.list_dir(vm->port.context, bytes, names);
    if (status != STATUS_OK) {
        byte_buffer_destroy(names);
        mrb_raisef(mrb, E_RUNTIME_ERROR, "cannot list %v: %s", path, list_reason(status));
    }
    return script_str_from_buf(mrb, names);
}

/**
 * implement Novus.language_for(path).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return language name, or nil when the path is unrecognised.
 */
static mrb_value rb_language_for(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_value path = mrb_nil_value();
    mrb_get_args(mrb, "S", &path);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteSlice bytes = path_slice(mrb, path);
    ByteBuffer* name = new_buffer(mrb);
    if (vm->port.host.path_language(vm->port.context, bytes, name) != STATUS_OK) {
        byte_buffer_destroy(name);
        return raise_host_error(mrb, "cannot detect the language");
    }
    return take_optional(mrb, name);
}

/**
 * implement the lookup behind Novus::Buffer#language.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return language name, or nil when the buffer has none.
 */
static mrb_value rb_language(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_int id = 0;
    mrb_get_args(mrb, "i", &id);
    if (id < 0 || id > static_cast(mrb_int, UINT32_MAX)) {
        return raise_host_error(mrb, "invalid buffer");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* name = new_buffer(mrb);
    if (vm->port.buffer.language(vm->port.context, static_cast(u32, id), name) != STATUS_OK) {
        byte_buffer_destroy(name);
        return raise_host_error(mrb, "failed to read buffer language");
    }
    return take_optional(mrb, name);
}

/**
 * implement Novus.config_dir.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return configuration directory, or nil when the environment names none.
 */
static mrb_value rb_config_dir(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* path = new_buffer(mrb);
    ExecStatus status = vm->port.host.config_dir(vm->port.context, path);
    if (status != STATUS_OK && status != STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(path);
        return raise_host_error(mrb, "cannot locate the configuration directory");
    }
    return take_optional(mrb, path);
}

/**
 * stage callbacks and register every language as one host transaction.
 *
 * @param vm active scripting runtime.
 * @param spec definition without its language or callback id.
 * @param langs array of language name strings, already checked.
 * @param block snippet block.
 * @return success or the first registration error, with existing definitions
 * intact when staging or registry preparation fails.
 */
static ExecStatus add_languages(
    ScriptVm* vm,
    ScriptSnippetSpec spec,
    mrb_value langs,
    mrb_value block
) {
    ScriptSnippetSpec staged[LANG_MAX] = { 0 };
    u32 ids[LANG_MAX] = { 0 };
    u32 old_callbacks[LANG_MAX] = { 0 };
    u32 count = 0U;
    for (mrb_int index = 0; index < RARRAY_LEN(langs); index += 1) {
        mrb_value lang = mrb_ary_ref(vm->mrb, langs, index);
        bool repeated = false;
        for (mrb_int later = index + 1; later < RARRAY_LEN(langs); later += 1) {
            mrb_value other = mrb_ary_ref(vm->mrb, langs, later);
            ByteSlice current = slice_from_mrb(RSTRING_PTR(lang), RSTRING_LEN(lang));
            ByteSlice next = slice_from_mrb(RSTRING_PTR(other), RSTRING_LEN(other));
            if (slice_eq(current, next)) {
                repeated = true;
                break;
            }
        }
        if (repeated) {
            continue;
        }
        spec.lang = slice_from_mrb(RSTRING_PTR(lang), RSTRING_LEN(lang));
        staged[count] = spec;
        ExecStatus status = script_store_cb(vm, block, &staged[count].callback_id);
        if (status != STATUS_OK) {
            for (u32 cleanup = 0U; cleanup < count; cleanup += 1U) {
                script_vm_release_callback(vm, staged[cleanup].callback_id);
            }
            return status;
        }
        count += 1U;
    }
    ExecStatus status =
        vm->port.snippet.add_many(vm->port.context, staged, count, ids, old_callbacks);
    if (status != STATUS_OK) {
        for (u32 index = 0U; index < count; index += 1U) {
            script_vm_release_callback(vm, staged[index].callback_id);
        }
    }
    return status;
}

/**
 * implement the registration behind Novus.snippet(name, language:, detail:).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_snippet(mrb_state* mrb, mrb_value self) {
    script_deny_expanding(mrb);
    static_cast(void, self);
    const char* name = nullptr;
    mrb_int name_len = 0;
    const char* detail = nullptr;
    mrb_int detail_len = 0;
    mrb_value langs = mrb_nil_value();
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "sAs&!", &name, &name_len, &langs, &detail, &detail_len, &block);
    if (RARRAY_LEN(langs) == 0 || RARRAY_LEN(langs) > LANG_MAX) {
        mrb_raise(mrb, E_ARGUMENT_ERROR, "snippet language must name 1 to 64 languages");
    }
    for (mrb_int index = 0; index < RARRAY_LEN(langs); index += 1) {
        mrb_ensure_string_type(mrb, mrb_ary_ref(mrb, langs, index));
    }
    ScriptSnippetSpec spec = {
        .name = slice_from_mrb(name, name_len),
        .detail = slice_from_mrb(detail, detail_len),
    };
    ExecStatus status = add_languages(vm_from_mrb(mrb), spec, langs, block);
    if (status == STATUS_ERR_INVALID) {
        return raise_host_error(mrb, "snippet names may use only letters, digits and underscores");
    }
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to register snippet");
    }
    return mrb_nil_value();
}

/**
 * register the snippet primitives on the Novus module.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_snippets(ScriptVm* vm) {
    mrb_state* mrb = vm->mrb;
    struct RClass* mod = vm->novus_mod;
    mrb_define_module_function(mrb, mod, "time", rb_time, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "read", rb_read, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "config_dir", rb_config_dir, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "language_for", rb_language_for, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "__list_dir", rb_list_dir, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "__language", rb_language, MRB_ARGS_REQ(1));
    mrb_define_module_function(
        mrb, mod, "__snippet", rb_snippet, MRB_ARGS_REQ(3) | MRB_ARGS_BLOCK()
    );
}
