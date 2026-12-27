/*
 * author: Walter Linhares
 * created: 2026-11-21
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t DL_ERROR_CAP = 128;

typedef void (*DlFn)(void);

typedef struct DynamicLib DynamicLib;

typedef struct {
    uint8_t text[DL_ERROR_CAP];
    uint32_t len;
} DlError;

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
);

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
);

/**
 * close a dynamic library handle and release its wrapper allocation.
 *
 * safely ignores a null library pointer.
 *
 * @param library handle to close, or null for a no-op
 */
void dynamic_lib_close(DynamicLib* library);
