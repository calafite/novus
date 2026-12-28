/*
 * author: Walter Linhares
 * created: 2026-11-21
 * modified: 2026-12-27
 */
#include "core/dl.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <dlfcn.h>
#include <stddef.h>
#include <string.h>

struct DynamicLib {
    Allocator allocator;
    void* handle;
};

/**
 * copy the latest dynamic loader error string into out_error, truncated to DL_ERROR_CAP bytes.
 *
 * safely ignores a null out_error pointer.
 *
 * @param out_error optional error buffer receiving the diagnostic text
 */
static void capture_error(DlError* out_error) {
    if (out_error == nullptr) {
        return;
    }
    const char* message = dlerror();
    if (message == nullptr) {
        out_error->len = 0;
        return;
    }
    u64 length = min_u64(static_cast(u64, strlen(message)), DL_ERROR_CAP);
    core_memcpy(out_error->text, message, length);
    out_error->len = u32_from_u64(length);
}

/**
 * open a shared object with its symbols resolved eagerly and kept local.
 *
 * records the loader diagnostic into out_error when provided. leaves out_library set to null
 * on failure.
 *
 * @param allocator valid allocator owning the returned library handle
 * @param scratch temporary arena used for null-terminated path formatting
 * @param path filesystem path to the shared object
 * @param out_library non-null output receiving the opened library handle
 * @param out_error optional output receiving the truncated loader error message
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_NOT_FOUND if the file does not exist, STATUS_ERR_IO on other loader failures, or
 * STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus dynamic_lib_open(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    DynamicLib** out_library,
    DlError* out_error
) {
    if (out_library == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_library = nullptr;
    if (out_error != nullptr) {
        out_error->len = 0;
    }
    if (!allocator_is_valid(allocator) || scratch == nullptr) {
        return STATUS_ERR_INVALID;
    }
    const char* c_path = nullptr;
    ExecStatus status = arena_push_cstr(scratch, path, &c_path);
    if (status != STATUS_OK) {
        return status;
    }
    FileStat stat_info = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, path, &stat_info);
    void* handle = dlopen(c_path, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        capture_error(out_error);
        if (stat_status == STATUS_ERR_NOT_FOUND) {
            return STATUS_ERR_NOT_FOUND;
        }
        return STATUS_ERR_IO;
    }
    void* raw_library = nullptr;
    status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(DynamicLib)), static_cast(u64, alignof(DynamicLib)),
        &raw_library
    );
    if (status != STATUS_OK) {
        dlclose(handle);
        return status;
    }
    DynamicLib* library = static_cast(DynamicLib*, raw_library);
    library->allocator = allocator;
    library->handle = handle;
    *out_library = library;
    return STATUS_OK;
}

/**
 * resolve a named symbol from an open dynamic library handle.
 *
 * @param library open dynamic library handle
 * @param scratch temporary arena used for null-terminated symbol formatting
 * @param name symbol name to look up
 * @param out_symbol non-null output receiving the resolved function pointer
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_NOT_FOUND if the symbol is absent, or STATUS_ERR_OOM on scratch allocation failure
 */
[[nodiscard]] ExecStatus dynamic_lib_symbol(
    const DynamicLib* library,
    Arena* scratch,
    ByteSlice name,
    DlFn* out_symbol
) {
    if (library == nullptr || library->handle == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (scratch == nullptr || out_symbol == nullptr) {
        return STATUS_ERR_INVALID;
    }
    const char* c_name = nullptr;
    ExecStatus status = arena_push_cstr(scratch, name, &c_name);
    if (status != STATUS_OK) {
        return status;
    }
    void* symbol = dlsym(library->handle, c_name);
    if (symbol == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    memcpy(out_symbol, &symbol, sizeof(symbol));
    return STATUS_OK;
}

/**
 * close a dynamic library handle and release its wrapper allocation.
 *
 * safely ignores a null library pointer.
 *
 * @param library handle to close, or null for a no-op
 */
void dynamic_lib_close(DynamicLib* library) {
    if (library == nullptr) {
        return;
    }
    Allocator allocator = library->allocator;
    if (library->handle != nullptr) {
        dlclose(library->handle);
    }
    allocator_free(allocator, library, static_cast(u64, sizeof(DynamicLib)));
}
