/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#include "mruby_internal.h"
#include "script/script.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/array.h>
#include <mruby/compile.h>
#include <mruby/error.h>
#include <mruby/string.h>

#include <stddef.h>

static constexpr u32 INITIAL_CALLBACK_CAP = 8U;
static constexpr u64 SCRIPT_MAX_FILE_BYTES = 4ULL * 1024ULL * 1024ULL;

static thread_local Allocator active_allocator = { 0 };

/**
 * initialize the script API and its timeout guard inside a protected call.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data unused.
 * @return nil after initialization.
 */
static mrb_value init_vm_body(mrb_state* mrb, void* user_data) {
    static_cast(void, user_data);
    ScriptVm* vm = vm_from_mrb(mrb);
    script_init_api(vm);
    if (script_init_budget(vm) != STATUS_OK) {
        mrb_raise(mrb, E_RUNTIME_ERROR, "cannot initialize Ruby timeout guard");
    }
    return mrb_nil_value();
}

typedef struct {
    Allocator allocator;
    u64 size;
    alignas(max_align_t) u8 data[];
} MrbAllocHdr;

typedef struct {
    ScriptVm* vm;
    mrb_value block;
    ByteSlice payload;
} InvokeCtx;

typedef struct {
    ScriptVm* vm;
    mrb_value block;
    const ScriptEvent* event;
} EventCtx;

typedef struct {
    ByteSlice slice;
} StrBufCtx;

typedef struct {
    ByteSlice source;
    const char* filename;
    mrb_ccontext* options;
} LoadCtx;

typedef struct {
    mrb_value block;
    ScriptExpansion* out;
    ExecStatus status;
} ExpandCtx;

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
 * convert an exception to text inside mrb_protect_error.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to the exception value.
 * @return result of calling to_s on the exception.
 */
static mrb_value exc_text_body(mrb_state* mrb, void* user_data) {
    const mrb_value* exception = reinterpret_cast(const mrb_value*, user_data);
    return mrb_funcall(mrb, *exception, "to_s", 0);
}

/**
 * inspect an exception inside mrb_protect_error.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to the exception value.
 * @return result of inspecting the exception.
 */
static mrb_value exc_inspect_body(mrb_state* mrb, void* user_data) {
    const mrb_value* exception = reinterpret_cast(const mrb_value*, user_data);
    return mrb_inspect(mrb, *exception);
}

/**
 * convert an mruby exception value or pending exception into a host UI error.
 *
 * clears vm->mrb->exc before returning. prefers exc_val when non-nil.
 *
 * @param vm active scripting runtime.
 * @param exc_val exception object from mrb_protect_error, or nil to read vm->mrb->exc.
 * @return status code STATUS_ERR_INVALID.
 */
static ExecStatus report_exc(ScriptVm* vm, mrb_value exc_val) {
    mrb_state* mrb = vm->mrb;
    struct RObject* exc_obj = mrb->exc;
    mrb->exc = nullptr;
    mrb_value exc_value = exc_val;
    if (mrb_nil_p(exc_value)) {
        if (exc_obj == nullptr) {
            vm->port.ui.post_error(vm->port.context, SLICE_LIT("ruby error"));
            return STATUS_ERR_INVALID;
        }
        exc_value = mrb_obj_value(exc_obj);
    }
    int arena_idx = mrb_gc_arena_save(mrb);
    mrb_bool failed = false;
    mrb_value text_value = mrb_protect_error(mrb, exc_text_body, &exc_value, &failed);
    if (failed) {
        text_value = mrb_protect_error(mrb, exc_inspect_body, &exc_value, &failed);
    }
    if (failed || !mrb_string_p(text_value)) {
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
 * allocate an mruby String from a ByteSlice inside mrb_protect_error.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to StrBufCtx carrying the source byte slice.
 * @return newly allocated mruby String.
 */
static mrb_value str_from_buf_body(mrb_state* mrb, void* user_data) {
    StrBufCtx* ctx = reinterpret_cast(StrBufCtx*, user_data);
    return str_from_slice(mrb, ctx->slice);
}

/**
 * copy a temporary ByteBuffer into an mruby String and always destroy temp.
 *
 * destroys temp even if mruby raises while allocating the String, then re-raises.
 *
 * @param mrb active mruby interpreter state.
 * @param temp temporary byte buffer to consume and destroy.
 * @return string value containing a copy of temp's bytes.
 */
mrb_value script_str_from_buf(mrb_state* mrb, ByteBuffer* temp) {
    StrBufCtx ctx = { .slice = byte_buffer_slice(temp) };
    mrb_bool failed = false;
    mrb_value outcome = mrb_protect_error(mrb, str_from_buf_body, &ctx, &failed);
    byte_buffer_destroy(temp);
    if (failed) {
        mrb_exc_raise(mrb, outcome);
        return mrb_nil_value();
    }
    return outcome;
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
[[nodiscard]] ExecStatus script_store_cb(ScriptVm* vm, mrb_value block, u32* out_id) {
    if (vm->next_cb_id == 0U) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(grow_callbacks(vm));
    u32 assigned = vm->next_cb_id;
    vm->next_cb_id += 1U;
    mrb_gc_register(vm->mrb, block);
    vm->callbacks[vm->cb_count] = (ScriptCallback){
        .id = assigned,
        .author = vm->author,
        .block = block,
    };
    vm->cb_count += 1U;
    *out_id = assigned;
    return STATUS_OK;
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
    mrb_value payload_val = str_from_slice(mrb, invoke->payload);
    return mrb_yield_argv(mrb, invoke->block, 1, &payload_val);
}

/**
 * invoke a Ruby event block inside mrb_protect_error with a Novus::Event instance.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to EventCtx carrying the block and ScriptEvent payload.
 * @return block return value.
 */
static mrb_value invoke_event_body(mrb_state* mrb, void* user_data) {
    EventCtx* ctx = reinterpret_cast(EventCtx*, user_data);
    const ScriptEvent* event = ctx->event;
    mrb_value kind_val = mrb_nil_value();
    if (event->kind.len > 0U) {
        mrb_sym sym = mrb_intern(
            mrb, reinterpret_cast(const char*, event->kind.ptr), static_cast(usize, event->kind.len)
        );
        kind_val = mrb_symbol_value(sym);
    }
    mrb_value args[4] = {
        kind_val,
        mrb_int_value(mrb, static_cast(mrb_int, event->buffer_id)),
        mrb_int_value(mrb, static_cast(mrb_int, event->view_id)),
        str_from_slice(mrb, event->path),
    };
    mrb_value event_obj = mrb_obj_new(mrb, ctx->vm->event_cls, 4, args);
    return mrb_yield_argv(mrb, ctx->block, 1, &event_obj);
}

/**
 * executes a Ruby body with protected exception reporting and GC arena cleanup.
 * a body that used up its time has failed, even if it rescued the timeout.
 *
 * @param vm active scripting runtime, must not be null.
 * @param limit_ms processor time allowed in milliseconds, or zero for no limit.
 * @param author author the body runs as.
 * @param body protected Ruby body to invoke.
 * @param context body-specific input owned by the caller.
 * @return success status, or STATUS_ERR_INVALID after reporting a Ruby error.
 */
[[nodiscard]] static ExecStatus invoke_protected(
    ScriptVm* vm,
    u32 limit_ms,
    u32 author,
    mrb_protect_error_func* body,
    void* context
) {
    mrb_state* mrb = vm->mrb;
    const ScriptBudget previous = script_budget_begin(vm, limit_ms);
    const u32 previous_author = script_vm_set_author(vm, author);
    int arena_idx = mrb_gc_arena_save(mrb);
    mrb_bool failed = false;
    mrb_value outcome = mrb_protect_error(mrb, body, context, &failed);
    const bool raise_timeout = !failed && mrb->exc == nullptr && vm->budget.spent;
    if (raise_timeout) {
        outcome = mrb_protect_error(mrb, script_raise_timeout, nullptr, &failed);
    }
    ExecStatus status = STATUS_OK;
    if (failed || mrb->exc != nullptr) {
        mrb_value exc_val = mrb_nil_value();
        if (failed) {
            exc_val = outcome;
        }
        status = report_exc(vm, exc_val);
    }
    mrb_gc_arena_restore(mrb, arena_idx);
    const bool own_limit = vm->budget.deadline_ns != previous.deadline_ns;
    vm->timed_out = own_limit && vm->budget.spent;
    script_budget_end(vm, previous);
    static_cast(void, script_vm_set_author(vm, previous_author));
    return status;
}

/**
 * change who is recorded as the author of the Ruby code about to run.
 *
 * @param vm non-null scripting runtime handle.
 * @param author host-defined identifier, or SCRIPT_AUTHOR_USER.
 * @return previous author, to be restored by the caller.
 */
u32 script_vm_set_author(ScriptVm* vm, u32 author) {
    const u32 previous = vm->author;
    vm->author = author;
    return previous;
}

/**
 * return the author of the Ruby code that is running.
 *
 * @param vm non-null scripting runtime handle.
 * @return host-defined identifier, or SCRIPT_AUTHOR_USER.
 */
[[nodiscard]] u32 script_vm_author(const ScriptVm* vm) {
    return vm->author;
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
    mrb_bool failed = false;
    static_cast(void, mrb_protect_error(vm->mrb, init_vm_body, nullptr, &failed));
    ExecStatus status = STATUS_OK;
    if (failed) {
        status = STATUS_ERR_OOM;
    }
    mrb_gc_arena_restore(vm->mrb, arena_idx);
    active_allocator = previous;
    if (status != STATUS_OK) {
        script_vm_destroy(vm);
        return status;
    }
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
 * compile and run Ruby source inside mrb_protect_error, so that a failure in a
 * nested evaluation cannot unwind past the host code that started it.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to LoadCtx carrying the source and compiler options.
 * @return value of the last expression.
 */
static mrb_value load_body(mrb_state* mrb, void* user_data) {
    LoadCtx* ctx = reinterpret_cast(LoadCtx*, user_data);
    ctx->options = mrb_ccontext_new(mrb);
    if (ctx->options == nullptr) {
        mrb_raise(mrb, E_RUNTIME_ERROR, "cannot allocate compiler context");
        return mrb_nil_value();
    }
    if (ctx->filename != nullptr && ctx->filename[0] != '\0') {
        mrb_ccontext_filename(mrb, ctx->options, ctx->filename);
    }
    const char* text = reinterpret_cast(const char*, ctx->source.ptr);
    return mrb_load_nstring_cxt(mrb, text, ctx->source.len, ctx->options);
}

/**
 * evaluate Ruby source inside vm with an optional filename label for diagnostics.
 *
 * @param vm non-null scripting runtime handle.
 * @param source source bytes to compile and execute.
 * @param filename_cstr optional null-terminated source label for stack traces.
 * @return success status STATUS_OK, or STATUS_ERR_INVALID when Ruby raises.
 */
static ExecStatus eval_with_name(ScriptVm* vm, ByteSlice source, const char* filename_cstr) {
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
    LoadCtx ctx = { .source = source, .filename = filename_cstr };
    ExecStatus status = invoke_protected(vm, vm->limits.command_ms, vm->author, load_body, &ctx);
    if (ctx.options != nullptr) {
        mrb_ccontext_free(mrb, ctx.options);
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
    return eval_with_name(vm, source, nullptr);
}

/**
 * read a Ruby file from disk and evaluate its contents inside vm.
 *
 * @param vm non-null scripting runtime handle.
 * @param scratch temporary arena used for filesystem path null-termination.
 * @param path path to the Ruby script file.
 * @return success status STATUS_OK, or an I/O, overflow, allocation, or script error.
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
    ExecStatus status = fs_read_prefix(scratch, path, SCRIPT_MAX_FILE_BYTES + 1U, data);
    if (status == STATUS_OK && byte_buffer_length(data) > SCRIPT_MAX_FILE_BYTES) {
        status = STATUS_ERR_OVERFLOW;
    }
    if (status == STATUS_OK) {
        const char* name_cstr = nullptr;
        ArenaMark mark = arena_mark(scratch);
        status = arena_push_cstr(scratch, path, &name_cstr);
        if (status == STATUS_OK) {
            status = eval_with_name(vm, byte_buffer_slice(data), name_cstr);
        }
        arena_rewind(scratch, mark);
    }
    byte_buffer_destroy(data);
    return status;
}

/**
 * invoke a registered Ruby command block with an optional string payload.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero callback identifier registered earlier.
 * @param payload optional argument payload passed as a Ruby string.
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
    const u32 author = vm->callbacks[slot].author;
    InvokeCtx invoke = {
        .vm = vm,
        .block = vm->callbacks[slot].block,
        .payload = payload,
    };
    ExecStatus status = invoke_protected(vm, vm->limits.command_ms, author, invoke_body, &invoke);
    active_allocator = previous;
    return status;
}

/**
 * invoke a registered Ruby event block with a Novus::Event instance.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero callback identifier registered earlier.
 * @param event non-null event payload wrapped as a Ruby Novus::Event object.
 * @return success, absence, STATUS_ERR_OVERFLOW at the time limit, or STATUS_ERR_INVALID on error.
 */
[[nodiscard]] ExecStatus script_vm_invoke_event(
    ScriptVm* vm,
    u32 callback_id,
    const ScriptEvent* event
) {
    if (vm == nullptr || vm->mrb == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (callback_id == 0U || event == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 slot = find_callback_slot(vm, callback_id);
    if (slot >= vm->cb_count) {
        return STATUS_ERR_NOT_FOUND;
    }
    Allocator previous = active_allocator;
    active_allocator = vm->allocator;
    const u32 author = vm->callbacks[slot].author;
    EventCtx ctx = {
        .vm = vm,
        .block = vm->callbacks[slot].block,
        .event = event,
    };
    ExecStatus status = invoke_protected(vm, vm->limits.event_ms, author, invoke_event_body, &ctx);
    active_allocator = previous;
    if (status != STATUS_OK && vm->timed_out) {
        return STATUS_ERR_OVERFLOW;
    }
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
        Allocator previous = active_allocator;
        active_allocator = vm->allocator;
        mrb_gc_unregister(vm->mrb, vm->callbacks[slot].block);
        active_allocator = previous;
    }
    u32 last = vm->cb_count - 1U;
    if (slot != last) {
        vm->callbacks[slot] = vm->callbacks[last];
    }
    vm->cb_count = last;
}

/**
 * run a snippet block and copy its [text, cursor] pair while it is still rooted.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data pointer to ExpandCtx carrying the block and destination.
 * @return nil.
 */
static mrb_value expand_body(mrb_state* mrb, void* user_data) {
    ExpandCtx* ctx = reinterpret_cast(ExpandCtx*, user_data);
    mrb_value pair = mrb_yield_argv(mrb, ctx->block, 0, nullptr);
    if (!mrb_array_p(pair) || RARRAY_LEN(pair) != 2) {
        mrb_raise(mrb, E_TYPE_ERROR, "snippet block returned no expansion");
    }
    mrb_value text = mrb_ary_ref(mrb, pair, 0);
    mrb_value cursor = mrb_ary_ref(mrb, pair, 1);
    const bool typed = mrb_string_p(text) && mrb_integer_p(cursor);
    if (!typed || mrb_integer(cursor) < 0) {
        mrb_raise(mrb, E_TYPE_ERROR, "snippet block returned no expansion");
    }
    ByteSlice bytes = slice_from_mrb(RSTRING_PTR(text), RSTRING_LEN(text));
    ctx->out->cursor = static_cast(u64, mrb_integer(cursor));
    ctx->status = byte_buffer_append(ctx->out->text, bytes);
    return mrb_nil_value();
}

/**
 * run a registered snippet block and copy its result out of the runtime.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero identifier of the snippet block.
 * @param out destination with a non-null text buffer.
 * @return success, absence, a reported Ruby error, or an allocation error.
 */
[[nodiscard]] ExecStatus script_vm_expand(ScriptVm* vm, u32 callback_id, ScriptExpansion* out) {
    if (vm == nullptr || vm->mrb == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (out == nullptr || out->text == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 slot = find_callback_slot(vm, callback_id);
    if (slot >= vm->cb_count) {
        return STATUS_ERR_NOT_FOUND;
    }
    byte_buffer_clear(out->text);
    const u32 author = vm->callbacks[slot].author;
    ExpandCtx ctx = { .block = vm->callbacks[slot].block, .out = out, .status = STATUS_OK };
    Allocator previous = active_allocator;
    active_allocator = vm->allocator;
    const bool was_expanding = vm->expanding;
    vm->expanding = true;
    ExecStatus status = invoke_protected(vm, vm->limits.snippet_ms, author, expand_body, &ctx);
    vm->expanding = was_expanding;
    active_allocator = previous;
    if (status != STATUS_OK) {
        return status;
    }
    return ctx.status;
}
