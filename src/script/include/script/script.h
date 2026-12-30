/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script_port.h"

typedef struct ScriptVm ScriptVm;

constexpr u32 SCRIPT_AUTHOR_USER = 0U;

/**
 * processor time that Ruby code may use before it is stopped, in milliseconds.
 * waiting, for example for a shell command, does not count.
 */
typedef struct {
    u32 snippet_ms;
    u32 event_ms;
    u32 command_ms;
} ScriptLimits;

/**
 * result of a snippet block: the text to insert, written to a caller-owned
 * buffer, and the byte offset of the cursor inside it.
 */
typedef struct {
    ByteBuffer* text;
    u64 cursor;
} ScriptExpansion;

/**
 * report whether this build includes the embedded mruby scripting runtime.
 *
 * @return true when mruby support is compiled in, false in stub builds.
 */
[[nodiscard]] bool script_supported(void);

/**
 * allocate and initialize an embedded scripting runtime bound to port.
 *
 * leaves out_vm unchanged on failure.
 *
 * @param allocator allocator used for runtime and VM heap allocations.
 * @param port complete host callback table bound for the lifetime of the VM.
 * @param out_vm non-null output receiving the created ScriptVm handle.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus script_vm_create(Allocator allocator, ScriptPort port, ScriptVm** out_vm);

/**
 * release all callbacks, VM heap memory, and the ScriptVm handle itself.
 *
 * safely ignores null pointers.
 *
 * @param vm scripting runtime handle to tear down, or null for a no-op.
 */
void script_vm_destroy(ScriptVm* vm);

/**
 * replace the processor time limits. a new runtime allows two seconds for
 * snippet blocks and event hooks, and ten for everything else.
 *
 * @param vm non-null scripting runtime handle.
 * @param limits new limits; zero removes a limit.
 */
void script_vm_set_limits(ScriptVm* vm, ScriptLimits limits);

/**
 * change who is recorded as the author of the Ruby code about to run. every
 * callback remembers the author current at its registration, and runs as it.
 *
 * @param vm non-null scripting runtime handle.
 * @param author host-defined identifier, or SCRIPT_AUTHOR_USER.
 * @return previous author, to be restored by the caller.
 */
u32 script_vm_set_author(ScriptVm* vm, u32 author);

/**
 * return the author of the Ruby code that is running.
 *
 * @param vm non-null scripting runtime handle.
 * @return host-defined identifier, or SCRIPT_AUTHOR_USER.
 */
[[nodiscard]] u32 script_vm_author(const ScriptVm* vm);

/**
 * evaluate Ruby source bytes inside vm, catching and reporting any exception.
 *
 * @param vm non-null scripting runtime handle.
 * @param source Ruby source text to compile and execute.
 * @return success status STATUS_OK, STATUS_ERR_INVALID on Ruby error, or STATUS_ERR_NOT_FOUND
 * when mruby is disabled.
 */
[[nodiscard]] ExecStatus script_vm_eval(ScriptVm* vm, ByteSlice source);

/**
 * read a Ruby file from disk and evaluate its contents inside vm.
 *
 * @param vm non-null scripting runtime handle.
 * @param scratch temporary arena used for filesystem path null-termination.
 * @param path path to the Ruby script file.
 * @return success status STATUS_OK, or an I/O, allocation, or script error.
 */
[[nodiscard]] ExecStatus script_vm_load_file(ScriptVm* vm, Arena* scratch, ByteSlice path);

/**
 * invoke a previously registered command block with an optional string payload.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero identifier emitted when the host registered the callback.
 * @param payload optional argument payload passed as a single Ruby string.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND if absent or disabled, or
 * STATUS_ERR_INVALID on Ruby exception.
 */
[[nodiscard]] ExecStatus script_vm_invoke(ScriptVm* vm, u32 callback_id, ByteSlice payload);

/**
 * invoke a previously registered event block with a Novus::Event instance.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero identifier emitted when the host registered the callback.
 * @param event non-null event payload wrapped as a Ruby Novus::Event object.
 * @return success status STATUS_OK, STATUS_ERR_NOT_FOUND if absent or disabled,
 * STATUS_ERR_OVERFLOW if the block used up its own time limit, or STATUS_ERR_INVALID on any
 * other Ruby exception.
 */
[[nodiscard]] ExecStatus script_vm_invoke_event(
    ScriptVm* vm,
    u32 callback_id,
    const ScriptEvent* event
);

/**
 * release the GC root associated with a registered callback identifier.
 *
 * safely ignores null vm, zero callback_id, or unknown identifiers.
 *
 * @param vm scripting runtime handle, or null for a no-op.
 * @param callback_id identifier previously registered with the host.
 */
void script_vm_release_callback(ScriptVm* vm, u32 callback_id);

/**
 * run a registered snippet block and copy its result out of the runtime.
 *
 * editing, registration, and layout calls made by the block raise in Ruby.
 *
 * @param vm non-null scripting runtime handle.
 * @param callback_id nonzero identifier of the snippet block.
 * @param out destination with a non-null text buffer.
 * @return success, STATUS_ERR_NOT_FOUND if the block is absent or mruby is disabled,
 * STATUS_ERR_INVALID after reporting a Ruby error, or an allocation error.
 */
[[nodiscard]] ExecStatus script_vm_expand(ScriptVm* vm, u32 callback_id, ScriptExpansion* out);
