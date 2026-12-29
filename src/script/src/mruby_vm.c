/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "script/script.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/compile.h>
#include <mruby/error.h>
#include <mruby/string.h>

#include <assert.h>
#include <stddef.h>

static constexpr u32 INITIAL_CALLBACK_CAP = 8U;

static thread_local Allocator active_allocator = { 0 };

typedef struct {
    Allocator allocator;
    u64 size;
    alignas(max_align_t) u8 data[];
} MrbAllocHdr;

typedef struct {
    u32 id;
    mrb_value block;
} ScriptCallback;

struct ScriptVm {
    Allocator allocator;
    ScriptPort port;
    mrb_state* mrb;
    ScriptCallback* callbacks;
    u32 cb_count;
    u32 cb_cap;
    u32 next_cb_id;
};

typedef struct {
    ScriptVm* vm;
    mrb_value block;
    ByteSlice payload;
} InvokeCtx;

/**
 * recover the owning ScriptVm pointer from an mruby state.
 *
 * @param mrb active mruby interpreter state.
 * @return owning ScriptVm handle.
 */
static ScriptVm* vm_from_mrb(mrb_state* mrb) {
    return reinterpret_cast(ScriptVm*, mrb->ud);
}

/**
 * allocate, resize, or free mruby heap blocks strictly through Novus Allocator.
 *
 * overrides mruby 4.1.1's mrb_basic_alloc_func hook. stores the owning Allocator
 * inside each block header so realloc and free remain paired even across VMs.
 *
 * @param memory existing allocation pointer returned by this hook, or null.
 * @param size requested payload size in bytes; zero releases memory.
 * @return aligned payload pointer on success, or null on free or allocation failure.
 */
void* mrb_basic_alloc_func(void* memory, usize size) {
    constexpr u64 HDR_SIZE = static_cast(u64, offsetof(MrbAllocHdr, data));
    constexpr u64 HDR_ALIGN = static_cast(u64, alignof(MrbAllocHdr));

    if (memory == nullptr) {
        if (size == 0U || !allocator_is_valid(active_allocator)) {
            return nullptr;
        }
        u64 want = static_cast(u64, size);
        if (want > UINT64_MAX - HDR_SIZE) {
            return nullptr;
        }
        void* raw = nullptr;
        if (allocator_alloc(active_allocator, HDR_SIZE + want, HDR_ALIGN, &raw) != STATUS_OK) {
            return nullptr;
        }
        MrbAllocHdr* header = reinterpret_cast(MrbAllocHdr*, raw);
        header->allocator = active_allocator;
        header->size = want;
        return header->data;
    }

    u8* base = reinterpret_cast(u8*, memory) - HDR_SIZE;
    MrbAllocHdr* old_header = reinterpret_cast(MrbAllocHdr*, base);
    Allocator owner = old_header->allocator;
    u64 old_total = HDR_SIZE + old_header->size;
    if (size == 0U) {
        allocator_free(owner, old_header, old_total);
        return nullptr;
    }

    u64 want = static_cast(u64, size);
    if (want > UINT64_MAX - HDR_SIZE) {
        return nullptr;
    }
    ReallocSpec spec = {
        .memory = old_header,
        .old_size = old_total,
        .new_size = HDR_SIZE + want,
        .alignment = HDR_ALIGN,
    };
    void* resized = nullptr;
    if (allocator_realloc(owner, spec, &resized) != STATUS_OK) {
        return nullptr;
    }
    MrbAllocHdr* new_header = reinterpret_cast(MrbAllocHdr*, resized);
    new_header->allocator = owner;
    new_header->size = want;
    return new_header->data;
}

/**
 * convert an mruby exception pointer into an error message on the host UI port.
 *
 * clears vm->mrb->exc before returning.
 *
 * @param vm active scripting runtime with a pending exception.
 * @return status code STATUS_ERR_INVALID.
 */
static ExecStatus report_exc(ScriptVm* vm) {
    mrb_state* mrb = vm->mrb;
    struct RObject* exc_obj = mrb->exc;
    mrb->exc = nullptr;
    if (exc_obj == nullptr) {
        vm->port.ui.post_error(vm->port.context, SLICE_LIT("ruby error"));
        return STATUS_ERR_INVALID;
    }
    int arena_idx = mrb_gc_arena_save(mrb);
    mrb_value exc_value = mrb_obj_value(exc_obj);
    mrb_value text_value = mrb_funcall(mrb, exc_value, "to_s", 0);
    if (mrb->exc != nullptr) {
        mrb->exc = nullptr;
        text_value = mrb_inspect(mrb, exc_value);
    }
    if (mrb->exc != nullptr || !mrb_string_p(text_value)) {
        mrb->exc = nullptr;
        vm->port.ui.post_error(vm->port.context, SLICE_LIT("ruby error"));
        mrb_gc_arena_restore(mrb, arena_idx);
        return STATUS_ERR_INVALID;
    }
    ByteSlice text = slice_from_parts(
        reinterpret_cast(const u8*, RSTRING_PTR(text_value)),
        static_cast(u64, RSTRING_LEN(text_value))
    );
    vm->port.ui.post_error(vm->port.context, text);
    mrb_gc_arena_restore(mrb, arena_idx);
    return STATUS_ERR_INVALID;
}

/**
 * raise a Ruby RuntimeError describing a failed host port operation.
 *
 * @param mrb active mruby interpreter state.
 * @param message null-terminated error description.
 * @return unreachable nil value satisfying C method return type.
 */
static mrb_value raise_host_error(mrb_state* mrb, const char* message) {
    mrb_raise(mrb, E_RUNTIME_ERROR, message);
    return mrb_nil_value();
}

/**
 * convert a pointer and mruby string length into a ByteSlice.
 *
 * @param data raw string bytes pointer.
 * @param length byte length reported by mruby.
 * @return slice viewing data without copying.
 */
static ByteSlice slice_from_mrb(const char* data, mrb_int length) {
    if (data == nullptr || length <= 0) {
        return slice_empty();
    }
    return slice_from_parts(reinterpret_cast(const u8*, data), static_cast(u64, length));
}

/**
 * locate the callback table slot matching callback_id.
 *
 * @param vm active scripting runtime.
 * @param callback_id nonzero callback identifier to find.
 * @return index in vm->callbacks, or vm->cb_count when absent.
 */
static u32 find_callback_slot(const ScriptVm* vm, u32 callback_id) {
    for (u32 index = 0U; index < vm->cb_count; index += 1U) {
        if (vm->callbacks[index].id == callback_id) {
            return index;
        }
    }
    return vm->cb_count;
}

/**
 * ensure capacity for one more registered Ruby callback block.
 *
 * @param vm active scripting runtime.
 * @return success status STATUS_OK, or an overflow or allocation error.
 */
static ExecStatus grow_callbacks(ScriptVm* vm) {
    if (vm->cb_count < vm->cb_cap) {
        return STATUS_OK;
    }
    u32 new_cap = INITIAL_CALLBACK_CAP;
    if (vm->cb_cap > 0U) {
        if (vm->cb_cap > UINT32_MAX / 2U) {
            return STATUS_ERR_OVERFLOW;
        }
        new_cap = vm->cb_cap * 2U;
    }
    u64 elem_size = static_cast(u64, sizeof(ScriptCallback));
    ReallocSpec spec = {
        .memory = vm->callbacks,
        .old_size = static_cast(u64, vm->cb_cap) * elem_size,
        .new_size = static_cast(u64, new_cap) * elem_size,
        .alignment = static_cast(u64, alignof(ScriptCallback)),
    };
    void* resized = nullptr;
    TRY(allocator_realloc(vm->allocator, spec, &resized));
    vm->callbacks = reinterpret_cast(ScriptCallback*, resized);
    vm->cb_cap = new_cap;
    return STATUS_OK;
}

/**
 * pin a Ruby block as a GC root and assign it a unique nonzero callback id.
 *
 * @param vm active scripting runtime.
 * @param block callable Ruby Proc/block object.
 * @param out_id non-null output receiving the assigned callback identifier.
 * @return success status STATUS_OK, or an overflow or allocation error.
 */
static ExecStatus store_callback(ScriptVm* vm, mrb_value block, u32* out_id) {
    if (vm->next_cb_id == 0U) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(grow_callbacks(vm));
    u32 assigned = vm->next_cb_id;
    vm->next_cb_id += 1U;
    mrb_gc_register(vm->mrb, block);
    vm->callbacks[vm->cb_count] = (ScriptCallback){
        .id = assigned,
        .block = block,
    };
    vm->cb_count += 1U;
    *out_id = assigned;
    return STATUS_OK;
}

/**
 * implement Novus.message(text) forwarding to the host message callback.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_message(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    vm->port.ui.post_message(vm->port.context, slice_from_mrb(raw, length));
    return mrb_nil_value();
}

/**
 * implement Novus.error(text) forwarding to the host error callback.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_error(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    vm->port.ui.post_error(vm->port.context, slice_from_mrb(raw, length));
    return mrb_nil_value();
}

/**
 * implement Novus.exec(command) executing an ex command via the host port.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return true when the command succeeds.
 */
static mrb_value rb_exec(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.host.run_ex(vm->port.context, slice_from_mrb(raw, length));
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "command execution failed");
    }
    return mrb_true_value();
}

/**
 * implement Novus.buffer_text returning the focused buffer contents as a String.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return string value containing the buffer text.
 */
static mrb_value rb_buffer_text(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.buffer.text(vm->port.context, vm->allocator, temp);
    if (status != STATUS_OK) {
        byte_buffer_destroy(temp);
        return raise_host_error(mrb, "failed to read buffer text");
    }
    ByteSlice text = byte_buffer_slice(temp);
    mrb_value ruby_text =
        mrb_str_new(mrb, reinterpret_cast(const char*, text.ptr), static_cast(mrb_int, text.len));
    byte_buffer_destroy(temp);
    return ruby_text;
}

/**
 * implement Novus.buffer_path returning the focused buffer path as a String.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return string value containing the buffer path.
 */
static mrb_value rb_buffer_path(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.buffer.path(vm->port.context, temp);
    if (status != STATUS_OK) {
        byte_buffer_destroy(temp);
        return raise_host_error(mrb, "failed to read buffer path");
    }
    ByteSlice path = byte_buffer_slice(temp);
    mrb_value ruby_path =
        mrb_str_new(mrb, reinterpret_cast(const char*, path.ptr), static_cast(mrb_int, path.len));
    byte_buffer_destroy(temp);
    return ruby_path;
}

/**
 * implement Novus.buffer_line_count returning the focused buffer line count.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return integer line count.
 */
static mrb_value rb_line_count(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 count = vm->port.buffer.line_count(vm->port.context);
    return mrb_int_value(mrb, static_cast(mrb_int, count));
}

/**
 * implement Novus.buffer_insert(offset, text) inserting UTF-8 bytes into the buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_buffer_insert(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_int offset = 0;
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "is", &offset, &raw, &length);
    if (offset < 0) {
        return raise_host_error(mrb, "offset must be non-negative");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.buffer.insert(
        vm->port.context, static_cast(u64, offset), slice_from_mrb(raw, length)
    );
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "buffer insert failed");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.buffer_delete(start, length) removing bytes from the focused buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_buffer_delete(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_int start = 0;
    mrb_int length = 0;
    mrb_get_args(mrb, "ii", &start, &length);
    if (start < 0 || length < 0) {
        return raise_host_error(mrb, "range must be non-negative");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status =
        vm->port.buffer.remove(vm->port.context, static_cast(u64, start), static_cast(u64, length));
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "buffer delete failed");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.cursor_offset returning the primary cursor byte offset.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return integer byte offset.
 */
static mrb_value rb_cursor_offset(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 offset = vm->port.buffer.cursor_offset(vm->port.context);
    return mrb_int_value(mrb, static_cast(mrb_int, offset));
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
    if (store_callback(vm, block, &callback_id) != STATUS_OK) {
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
 * extract a byte slice from a Ruby Symbol or String event name.
 *
 * @param mrb active mruby interpreter state.
 * @param event_value symbol or string object.
 * @param out_name non-null output receiving the borrowed name slice.
 * @return true when event_value is a Symbol or String.
 */
static bool event_name_slice(mrb_state* mrb, mrb_value event_value, ByteSlice* out_name) {
    if (mrb_symbol_p(event_value)) {
        mrb_int length = 0;
        const char* raw = mrb_sym_name_len(mrb, mrb_symbol(event_value), &length);
        *out_name = slice_from_mrb(raw, length);
        return true;
    }
    if (mrb_string_p(event_value)) {
        *out_name = slice_from_mrb(RSTRING_PTR(event_value), RSTRING_LEN(event_value));
        return true;
    }
    return false;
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
    if (!event_name_slice(mrb, event_value, &event_name)) {
        return raise_host_error(mrb, "Novus.on expects a symbol or string event name");
    }
    if (mrb_nil_p(block)) {
        return raise_host_error(mrb, "Novus.on requires a block");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 callback_id = 0U;
    if (store_callback(vm, block, &callback_id) != STATUS_OK) {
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
 * implement Novus.open_scratch(title, text) presenting text in a scratch buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_open_scratch(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* title_raw = nullptr;
    mrb_int title_len = 0;
    const char* text_raw = nullptr;
    mrb_int text_len = 0;
    mrb_get_args(mrb, "ss", &title_raw, &title_len, &text_raw, &text_len);
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.ui.open_scratch(
        vm->port.context, slice_from_mrb(title_raw, title_len), slice_from_mrb(text_raw, text_len)
    );
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to open scratch buffer");
    }
    return mrb_nil_value();
}

/**
 * register the Novus module and all host bindings on mrb.
 *
 * @param mrb active mruby interpreter state.
 */
static void register_novus_mod(mrb_state* mrb) {
    struct RClass* mod = mrb_define_module(mrb, "Novus");
    mrb_define_module_function(mrb, mod, "message", rb_message, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "error", rb_error, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "exec", rb_exec, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "buffer_text", rb_buffer_text, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffer_path", rb_buffer_path, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffer_line_count", rb_line_count, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffer_insert", rb_buffer_insert, MRB_ARGS_REQ(2));
    mrb_define_module_function(mrb, mod, "buffer_delete", rb_buffer_delete, MRB_ARGS_REQ(2));
    mrb_define_module_function(mrb, mod, "cursor_offset", rb_cursor_offset, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "command", rb_command, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "on", rb_on, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "open_scratch", rb_open_scratch, MRB_ARGS_REQ(2));
}

/**
 * invoke a Ruby block inside mrb_protect_error with an optional string payload.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to InvokeCtx carrying the block and payload slice.
 * @return block return value.
 */
static mrb_value invoke_body(mrb_state* mrb, void* user_data) {
    InvokeCtx* invoke = reinterpret_cast(InvokeCtx*, user_data);
    if (invoke->payload.len == 0U) {
        return mrb_yield_argv(mrb, invoke->block, 0, nullptr);
    }
    mrb_value payload_val = mrb_str_new(
        mrb, reinterpret_cast(const char*, invoke->payload.ptr),
        static_cast(mrb_int, invoke->payload.len)
    );
    return mrb_yield_argv(mrb, invoke->block, 1, &payload_val);
}

/**
 * return true because this build embeds the mruby scripting runtime.
 *
 * @return true when mruby is enabled.
 */
[[nodiscard]] bool script_supported(void) {
    return true;
}

/**
 * allocate and initialize an embedded mruby VM backed strictly by allocator.
 *
 * @param allocator allocator used for VM state, callbacks, and mruby heap memory.
 * @param port complete host callback table bound for the lifetime of the VM.
 * @param out_vm non-null output receiving the created ScriptVm handle.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus script_vm_create(Allocator allocator, ScriptPort port, ScriptVm** out_vm) {
    if (out_vm == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    if (!script_port_valid(port)) {
        return STATUS_ERR_INVALID;
    }
    *out_vm = nullptr;
    ScriptVm* vm = nullptr;
    TRY(allocator_new(allocator, ScriptVm, &vm));
    vm->allocator = allocator;
    vm->port = port;
    vm->next_cb_id = 1U;
    Allocator previous = active_allocator;
    active_allocator = allocator;
    vm->mrb = mrb_open();
    if (vm->mrb == nullptr || vm->mrb->exc != nullptr) {
        if (vm->mrb != nullptr) {
            mrb_close(vm->mrb);
        }
        active_allocator = previous;
        allocator_delete(allocator, ScriptVm, vm);
        return STATUS_ERR_OOM;
    }
    vm->mrb->ud = vm;
    int arena_idx = mrb_gc_arena_save(vm->mrb);
    register_novus_mod(vm->mrb);
    mrb_gc_arena_restore(vm->mrb, arena_idx);
    active_allocator = previous;
    *out_vm = vm;
    return STATUS_OK;
}

/**
 * release all registered GC roots, close mruby, and free vm; ignores null.
 *
 * @param vm scripting runtime handle to tear down, or null for a no-op.
 */
void script_vm_destroy(ScriptVm* vm) {
    if (vm == nullptr) {
        return;
    }
    Allocator previous = active_allocator;
    active_allocator = vm->allocator;
    if (vm->mrb != nullptr) {
        for (u32 index = 0U; index < vm->cb_count; index += 1U) {
            mrb_gc_unregister(vm->mrb, vm->callbacks[index].block);
        }
    }
    if (vm->callbacks != nullptr) {
        u64 bytes = static_cast(u64, vm->cb_cap) * static_cast(u64, sizeof(ScriptCallback));
        allocator_free(vm->allocator, vm->callbacks, bytes);
        vm->callbacks = nullptr;
    }
    if (vm->mrb != nullptr) {
        mrb_close(vm->mrb);
        vm->mrb = nullptr;
    }
    active_allocator = previous;
    allocator_delete(vm->allocator, ScriptVm, vm);
}

/**
 * evaluate Ruby source inside vm with an optional filename label for diagnostics.
 *
 * @param vm non-null scripting runtime handle.
 * @param source source bytes to compile and execute.
 * @param filename optional source label for stack traces.
 * @return success status STATUS_OK, or STATUS_ERR_INVALID when Ruby raises.
 */
static ExecStatus eval_with_name(ScriptVm* vm, ByteSlice source, ByteSlice filename) {
    if (vm == nullptr || vm->mrb == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (source.len == 0U) {
        return STATUS_OK;
    }
    Allocator previous = active_allocator;
    active_allocator = vm->allocator;
    mrb_state* mrb = vm->mrb;
    int arena_idx = mrb_gc_arena_save(mrb);
    mrb_ccontext* cxt = mrb_ccontext_new(mrb);
    if (cxt == nullptr) {
        mrb_gc_arena_restore(mrb, arena_idx);
        active_allocator = previous;
        return STATUS_ERR_OOM;
    }
    if (filename.len > 0U) {
        mrb_ccontext_filename(mrb, cxt, reinterpret_cast(const char*, filename.ptr));
    }
    static_cast(
        void, mrb_load_nstring_cxt(mrb, reinterpret_cast(const char*, source.ptr), source.len, cxt)
    );
    mrb_ccontext_free(mrb, cxt);
    ExecStatus status = STATUS_OK;
    if (mrb->exc != nullptr) {
        status = report_exc(vm);
    }
    mrb_gc_arena_restore(mrb, arena_idx);
    active_allocator = previous;
    return status;
}

/**
 * evaluate Ruby source bytes inside vm, catching and reporting any exception.
 *
 * @param vm non-null scripting runtime handle.
 * @param source source text to compile and execute.
 * @return success status STATUS_OK, or STATUS_ERR_INVALID on Ruby error.
 */
[[nodiscard]] ExecStatus script_vm_eval(ScriptVm* vm, ByteSlice source) {
    return eval_with_name(vm, source, slice_empty());
}

/**
 * read a Ruby file from disk and evaluate its contents inside vm.
 *
 * @param vm non-null scripting runtime handle.
 * @param scratch temporary arena used for filesystem path null-termination.
 * @param path path to the Ruby script file.
 * @return success status STATUS_OK, or an I/O, allocation, or script error.
 */
[[nodiscard]] ExecStatus script_vm_load_file(ScriptVm* vm, Arena* scratch, ByteSlice path) {
    if (vm == nullptr || scratch == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (path.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* data = nullptr;
    TRY(byte_buffer_create(vm->allocator, 0U, &data));
    ExecStatus status = fs_read_file(scratch, path, data);
    if (status == STATUS_OK) {
        const char* name_cstr = nullptr;
        ArenaMark mark = arena_mark(scratch);
        status = arena_push_cstr(scratch, path, &name_cstr);
        if (status == STATUS_OK) {
            status = eval_with_name(vm, byte_buffer_slice(data), slice_from_cstr(name_cstr));
        }
        arena_rewind(scratch, mark);
    }
    byte_buffer_destroy(data);
    return status;
}

/**
 * invoke a registered Ruby command or event block with an optional string payload.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero callback identifier registered earlier.
 * @param payload optional argument or event payload passed as a Ruby string.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND if absent, or STATUS_ERR_INVALID on error.
 */
[[nodiscard]] ExecStatus script_vm_invoke(ScriptVm* vm, u32 callback_id, ByteSlice payload) {
    if (vm == nullptr || vm->mrb == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (callback_id == 0U) {
        return STATUS_ERR_INVALID;
    }
    u32 slot = find_callback_slot(vm, callback_id);
    if (slot >= vm->cb_count) {
        return STATUS_ERR_NOT_FOUND;
    }
    Allocator previous = active_allocator;
    active_allocator = vm->allocator;
    mrb_state* mrb = vm->mrb;
    int arena_idx = mrb_gc_arena_save(mrb);
    InvokeCtx invoke = {
        .vm = vm,
        .block = vm->callbacks[slot].block,
        .payload = payload,
    };
    mrb_bool failed = false;
    static_cast(void, mrb_protect_error(mrb, invoke_body, &invoke, &failed));
    ExecStatus status = STATUS_OK;
    if (failed || mrb->exc != nullptr) {
        status = report_exc(vm);
    }
    mrb_gc_arena_restore(mrb, arena_idx);
    active_allocator = previous;
    return status;
}

/**
 * release the GC root associated with a registered callback identifier.
 *
 * @param vm scripting runtime handle, or null for a no-op.
 * @param callback_id identifier previously registered with the host.
 */
void script_vm_release_callback(ScriptVm* vm, u32 callback_id) {
    if (vm == nullptr || callback_id == 0U) {
        return;
    }
    u32 slot = find_callback_slot(vm, callback_id);
    if (slot >= vm->cb_count) {
        return;
    }
    if (vm->mrb != nullptr) {
        mrb_gc_unregister(vm->mrb, vm->callbacks[slot].block);
    }
    u32 last = vm->cb_count - 1U;
    if (slot != last) {
        vm->callbacks[slot] = vm->callbacks[last];
    }
    vm->cb_count = last;
}
