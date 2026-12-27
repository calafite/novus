/*
 * author: Walter Linhares
 * created: 2026-11-21
 * modified: 2026-12-27
 */
#include "core/dl.h"

#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

static void capture_error(DlError* err) {
    if (err == nullptr) {
        return;
    }
    const char* msg = dlerror();
    uint64_t len = msg == nullptr ? 0 : (uint64_t)strlen(msg);
    len = min_u64(len, DL_ERROR_CAP);
    core_memcpy(err->text, msg, len);
    err->len = u32_from_u64(len);
}

[[nodiscard]] ExecStatus dl_open(Arena* scratch, ByteSlice path, DlHandle* out, DlError* err) {
    assert(scratch != nullptr);
    assert(out != nullptr);
    *out = (DlHandle){ .raw = nullptr };
    if (err != nullptr) {
        err->len = 0;
    }
    const char* cpath = nullptr;
    ExecStatus st = arena_push_cstr(scratch, path, &cpath);
    if (st != STATUS_OK) {
        return st;
    }
    FileStat stat = { 0 };
    ExecStatus stat_st = fs_stat_path(scratch, path, &stat);
    void* handle = dlopen(cpath, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        capture_error(err);
        return stat_st == STATUS_ERR_NOT_FOUND ? STATUS_ERR_NOT_FOUND : STATUS_ERR_IO;
    }
    out->raw = handle;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus dl_symbol(DlHandle handle, Arena* scratch, ByteSlice name, DlFn* out) {
    assert(handle.raw != nullptr);
    assert(out != nullptr);
    const char* cname = nullptr;
    ExecStatus st = arena_push_cstr(scratch, name, &cname);
    if (st != STATUS_OK) {
        return st;
    }
    void* sym = dlsym(handle.raw, cname);
    if (sym == nullptr) {
        return STATUS_ERR_NOT_FOUND;
    }
    memcpy(out, &sym, sizeof(sym));
    return STATUS_OK;
}

void dl_close(DlHandle handle) {
    if (handle.raw != nullptr) {
        dlclose(handle.raw);
    }
}
