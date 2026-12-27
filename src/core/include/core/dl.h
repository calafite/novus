/*
 * author: Walter Linhares
 * created: 2026-11-21
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t DL_ERROR_CAP = 128;

typedef void (*DlFn)(void);

typedef struct {
    void* raw;
} DlHandle;

/* The loader's own message for the last failed call, truncated to DL_ERROR_CAP bytes. */
typedef struct {
    uint8_t text[DL_ERROR_CAP];
    uint32_t len;
} DlError;

/*
 * Loads a shared object with its symbols kept local. A missing file yields STATUS_ERR_NOT_FOUND
 * and any other loader failure STATUS_ERR_IO; err receives the loader's message either way.
 */
[[nodiscard]] ExecStatus dl_open(Arena* scratch, ByteSlice path, DlHandle* out, DlError* err);
[[nodiscard]] ExecStatus dl_symbol(DlHandle handle, Arena* scratch, ByteSlice name, DlFn* out);
void dl_close(DlHandle handle);
