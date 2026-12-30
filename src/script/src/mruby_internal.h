/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/string.h>

typedef struct {
    u32 id;
    u32 author;
    mrb_value block;
} ScriptCallback;

/**
 * processor time left for the running Ruby code. a zero deadline means no limit.
 * steps counts down to the next check, and spent is set once the deadline passed.
 * check_at_ns is the earliest wall time at which the deadline can have passed.
 */
typedef struct {
    u64 deadline_ns;
    u64 check_at_ns;
    u32 limit_ms;
    u32 steps;
    bool spent;
} ScriptBudget;

struct ScriptVm {
    Allocator allocator;
    ScriptPort port;
    mrb_state* mrb;
    struct RClass* novus_mod;
    struct RClass* buffer_cls;
    struct RClass* view_cls;
    struct RClass* sel_cls;
    struct RClass* event_cls;
    struct RClass* plugin_cls;
    struct RClass* timeout_cls;
    ScriptLimits limits;
    ScriptBudget budget;
    ScriptCallback* callbacks;
    u32 cb_count;
    u32 cb_cap;
    u32 next_cb_id;
    u32 author;
    bool expanding;
    bool timed_out;
};

/**
 * recover the owning ScriptVm pointer from an mruby state.
 *
 * @param mrb active mruby interpreter state.
 * @return owning ScriptVm handle.
 */
static inline ScriptVm* vm_from_mrb(mrb_state* mrb) {
    return reinterpret_cast(ScriptVm*, mrb->ud);
}

/**
 * convert a pointer and mruby string length into a ByteSlice.
 *
 * @param data raw string bytes pointer.
 * @param length byte length reported by mruby.
 * @return slice viewing data without copying.
 */
static inline ByteSlice slice_from_mrb(const char* data, mrb_int length) {
    if (data == nullptr || length <= 0) {
        return slice_empty();
    }
    return slice_from_parts(reinterpret_cast(const u8*, data), static_cast(u64, length));
}

/**
 * construct an mruby String copying bytes from a ByteSlice.
 *
 * @param mrb active mruby interpreter state.
 * @param slice source byte slice.
 * @return string value containing a copy of slice.
 */
static inline mrb_value str_from_slice(mrb_state* mrb, ByteSlice slice) {
    if (slice.len == 0U) {
        return mrb_str_new(mrb, "", 0);
    }
    return mrb_str_new(
        mrb, reinterpret_cast(const char*, slice.ptr), static_cast(mrb_int, slice.len)
    );
}

/**
 * raise a Ruby RuntimeError describing a failed host port operation.
 *
 * @param mrb active mruby interpreter state.
 * @param message null-terminated error description.
 * @return unreachable nil value satisfying C method return type.
 */
static inline mrb_value raise_host_error(mrb_state* mrb, const char* message) {
    mrb_raise(mrb, E_RUNTIME_ERROR, message);
    return mrb_nil_value();
}

/**
 * refuse a call that would change the editor or its registrations while a
 * snippet block runs, because the insert undo group is open. every mutating
 * binding calls this before it allocates.
 *
 * @param mrb active mruby interpreter state.
 */
static inline void script_deny_expanding(mrb_state* mrb) {
    if (vm_from_mrb(mrb)->expanding) {
        mrb_raise(mrb, E_RUNTIME_ERROR, "cannot change the editor while a snippet expands");
    }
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
mrb_value script_str_from_buf(mrb_state* mrb, ByteBuffer* temp);

/**
 * pin a Ruby block as a GC root and assign it a unique nonzero callback id.
 *
 * @param vm active scripting runtime.
 * @param block callable Ruby Proc/block object.
 * @param out_id non-null output receiving the assigned callback identifier.
 * @return success status STATUS_OK, or an overflow or allocation error.
 */
[[nodiscard]] ExecStatus script_store_cb(ScriptVm* vm, mrb_value block, u32* out_id);

/**
 * register the Novus module, object model classes, and Ruby prelude on vm.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_api(ScriptVm* vm);

/**
 * register command, event, keymap, and picker host methods on the Novus module.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_host_api(ScriptVm* vm);

/**
 * register the snippet primitives on the Novus module.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_snippets(ScriptVm* vm);

/**
 * define the timeout exception and start checking the budget between instructions.
 *
 * @param vm active scripting runtime under initialization.
 */
[[nodiscard]] ExecStatus script_init_budget(ScriptVm* vm);

/**
 * start timing a Ruby call. inside another timed call the earlier deadline holds.
 *
 * @param vm active scripting runtime.
 * @param limit_ms processor time allowed in milliseconds, or zero for no limit.
 * @return previous budget, to be passed to script_budget_end.
 */
[[nodiscard]] ScriptBudget script_budget_begin(ScriptVm* vm, u32 limit_ms);

/**
 * stop timing a Ruby call and resume the budget of the call around it.
 *
 * @param vm active scripting runtime.
 * @param previous budget returned by the matching script_budget_begin.
 */
void script_budget_end(ScriptVm* vm, ScriptBudget previous);

/**
 * raise the timeout exception, naming the limit of the current budget.
 *
 * has the signature of a protected body, so that host code can turn a block that
 * swallowed its timeout into a failed one.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data unused.
 * @return unreachable nil value.
 */
mrb_value script_raise_timeout(mrb_state* mrb, void* user_data);
