/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "script/script.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script_port.h"

struct ScriptVm {
    Allocator allocator;
    ScriptPort port;
};

/**
 * report that this build omits the embedded mruby scripting runtime.
 *
 * @param vm scripting runtime handle receiving the error message, or null.
 */
static void report_disabled(const ScriptVm* vm) {
    if (vm != nullptr && vm->port.ui.post_error != nullptr) {
        vm->port.ui.post_error(vm->port.context, SLICE_LIT("mruby support is disabled"));
    }
}

/**
 * return false when the build omits embedded mruby support.
 *
 * @return false in stub builds.
 */
[[nodiscard]] bool script_supported(void) {
    return false;
}

/**
 * allocate an empty stub ScriptVm bound to allocator and port.
 *
 * @param allocator allocator used for the stub handle.
 * @param port host callback table stored for disabled-build error reporting.
 * @param out_vm non-null output receiving the created handle.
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
    *out_vm = vm;
    return STATUS_OK;
}

/**
 * release the stub ScriptVm handle; safely ignores null.
 *
 * @param vm stub runtime handle to destroy, or null for a no-op.
 */
void script_vm_destroy(ScriptVm* vm) {
    if (vm == nullptr) {
        return;
    }
    allocator_delete(vm->allocator, ScriptVm, vm);
}

/**
 * report disabled mruby support instead of evaluating Ruby source.
 *
 * @param vm scripting runtime handle.
 * @param source unused Ruby source slice.
 * @return status code STATUS_ERR_NOT_FOUND.
 */
[[nodiscard]] ExecStatus script_vm_eval(ScriptVm* vm, ByteSlice source) {
    static_cast(void, source);
    report_disabled(vm);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * report disabled mruby support instead of loading a Ruby script file.
 *
 * @param vm scripting runtime handle.
 * @param scratch unused scratch arena.
 * @param path unused script file path.
 * @return status code STATUS_ERR_NOT_FOUND.
 */
[[nodiscard]] ExecStatus script_vm_load_file(ScriptVm* vm, Arena* scratch, ByteSlice path) {
    static_cast(void, scratch);
    static_cast(void, path);
    report_disabled(vm);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * report disabled mruby support instead of invoking a callback.
 *
 * @param vm scripting runtime handle.
 * @param callback_id unused callback identifier.
 * @param payload unused callback payload.
 * @return status code STATUS_ERR_NOT_FOUND.
 */
[[nodiscard]] ExecStatus script_vm_invoke(ScriptVm* vm, u32 callback_id, ByteSlice payload) {
    static_cast(void, callback_id);
    static_cast(void, payload);
    report_disabled(vm);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * report disabled mruby support instead of invoking an event callback.
 *
 * @param vm scripting runtime handle.
 * @param callback_id unused callback identifier.
 * @param event unused event payload.
 * @return status code STATUS_ERR_NOT_FOUND.
 */
[[nodiscard]] ExecStatus script_vm_invoke_event(
    ScriptVm* vm,
    u32 callback_id,
    const ScriptEvent* event
) {
    static_cast(void, callback_id);
    static_cast(void, event);
    report_disabled(vm);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * ignore callback release requests in stub builds.
 *
 * @param vm unused scripting runtime handle.
 * @param callback_id unused callback identifier.
 */
void script_vm_release_callback(ScriptVm* vm, u32 callback_id) {
    static_cast(void, vm);
    static_cast(void, callback_id);
}

/**
 * report that snippet blocks cannot run in stub builds.
 *
 * @param vm runtime handle used for the message, or null.
 * @param callback_id unused callback identifier.
 * @param out unused destination.
 * @return not found.
 */
[[nodiscard]] ExecStatus script_vm_expand(ScriptVm* vm, u32 callback_id, ScriptExpansion* out) {
    static_cast(void, callback_id);
    static_cast(void, out);
    report_disabled(vm);
    return STATUS_ERR_NOT_FOUND;
}

/**
 * ignore time limits in stub builds.
 *
 * @param vm unused scripting runtime handle.
 * @param limits unused limits.
 */
void script_vm_set_limits(ScriptVm* vm, ScriptLimits limits) {
    static_cast(void, vm);
    static_cast(void, limits);
}

/**
 * ignore authorship in stub builds.
 *
 * @param vm unused scripting runtime handle.
 * @param author unused identifier.
 * @return the user.
 */
u32 script_vm_set_author(ScriptVm* vm, u32 author) {
    static_cast(void, vm);
    static_cast(void, author);
    return SCRIPT_AUTHOR_USER;
}

/**
 * report the user as the author in stub builds.
 *
 * @param vm unused scripting runtime handle.
 * @return the user.
 */
[[nodiscard]] u32 script_vm_author(const ScriptVm* vm) {
    static_cast(void, vm);
    return SCRIPT_AUTHOR_USER;
}
