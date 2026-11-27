#include "lsp/json.h"

#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"

#include <stddef.h>
#include <stdint.h>
#include <yyjson.h>

static void* alc_malloc(void* ctx, size_t size) {
    (void)ctx;
    return core_alloc((uint64_t)size);
}

static void* alc_realloc(void* ctx, void* ptr, size_t old_size, size_t size) {
    (void)ctx;
    (void)old_size;
    return core_realloc(ptr, (uint64_t)size);
}

static void alc_free(void* ctx, void* ptr) {
    (void)ctx;
    core_free(ptr);
}

static const yyjson_alc ALC = {
    .malloc = alc_malloc,
    .realloc = alc_realloc,
    .free = alc_free,
    .ctx = nullptr,
};

const yyjson_alc* lsp_json_alc(void) {
    return &ALC;
}

static ExecStatus begin_envelope(LspJson* j) {
    j->doc = yyjson_mut_doc_new(&ALC);
    if (j->doc == nullptr) {
        j->root = nullptr;
        return STATUS_ERR_OOM;
    }
    j->root = yyjson_mut_obj(j->doc);
    if (j->root == nullptr || !yyjson_mut_obj_add_str(j->doc, j->root, "jsonrpc", "2.0")) {
        lsp_json_free(j);
        return STATUS_ERR_OOM;
    }
    yyjson_mut_doc_set_root(j->doc, j->root);
    return STATUS_OK;
}

static ExecStatus add_method(LspJson* j, ByteSlice method) {
    bool ok = yyjson_mut_obj_add_strncpy(
        j->doc, j->root, "method", (const char*)method.ptr, (size_t)method.len
    );
    return ok ? STATUS_OK : STATUS_ERR_OOM;
}

static ExecStatus add_params(LspJson* j, yyjson_mut_val** out_params) {
    yyjson_mut_val* params = yyjson_mut_obj(j->doc);
    if (params == nullptr || !yyjson_mut_obj_add_val(j->doc, j->root, "params", params)) {
        return STATUS_ERR_OOM;
    }
    *out_params = params;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_json_begin_request(
    LspJson* j,
    uint64_t id,
    ByteSlice method,
    yyjson_mut_val** out_params
) {
    ExecStatus st = begin_envelope(j);
    if (st != STATUS_OK) {
        return st;
    }
    if (!yyjson_mut_obj_add_uint(j->doc, j->root, "id", id)) {
        st = STATUS_ERR_OOM;
    }
    if (st == STATUS_OK) {
        st = add_method(j, method);
    }
    if (st == STATUS_OK) {
        st = add_params(j, out_params);
    }
    if (st != STATUS_OK) {
        lsp_json_free(j);
    }
    return st;
}

[[nodiscard]] ExecStatus lsp_json_begin_notification(
    LspJson* j,
    ByteSlice method,
    yyjson_mut_val** out_params
) {
    ExecStatus st = begin_envelope(j);
    if (st != STATUS_OK) {
        return st;
    }
    st = add_method(j, method);
    if (st == STATUS_OK) {
        st = add_params(j, out_params);
    }
    if (st != STATUS_OK) {
        lsp_json_free(j);
    }
    return st;
}

[[nodiscard]] ExecStatus lsp_json_begin_response(LspJson* j, yyjson_val* id) {
    ExecStatus st = begin_envelope(j);
    if (st != STATUS_OK) {
        return st;
    }
    yyjson_mut_val* copy = yyjson_val_mut_copy(j->doc, id);
    if (copy == nullptr || !yyjson_mut_obj_add_val(j->doc, j->root, "id", copy)
        || !yyjson_mut_obj_add_null(j->doc, j->root, "result")) {
        lsp_json_free(j);
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_json_set_error(LspJson* j, int32_t code, ByteSlice message) {
    yyjson_mut_val* err = yyjson_mut_obj(j->doc);
    bool ok = err != nullptr && yyjson_mut_obj_add_sint(j->doc, err, "code", (int64_t)code)
        && yyjson_mut_obj_add_strncpy(
            j->doc, err, "message", (const char*)message.ptr, (size_t)message.len
        );
    if (ok) {
        (void)yyjson_mut_obj_remove_key(j->root, "result");
        ok = yyjson_mut_obj_add_val(j->doc, j->root, "error", err);
    }
    return ok ? STATUS_OK : STATUS_ERR_OOM;
}

void lsp_json_free(LspJson* j) {
    if (j->doc != nullptr) {
        yyjson_mut_doc_free(j->doc);
    }
    *j = (LspJson){ 0 };
}

[[nodiscard]] ExecStatus lsp_json_serialize(const LspJson* j, PageList* out) {
    size_t len = 0;
    yyjson_write_err err = { 0 };
    char* text = yyjson_mut_write_opts(j->doc, YYJSON_WRITE_NOFLAG, &ALC, &len, &err);
    if (text == nullptr) {
        return err.code == YYJSON_WRITE_ERROR_MEMORY_ALLOCATION ? STATUS_ERR_OOM
                                                                 : STATUS_ERR_INVALID;
    }
    ExecStatus st = page_list_append(out, slice_from_parts((const uint8_t*)text, (uint64_t)len));
    core_free(text);
    return st;
}

yyjson_mut_val* lsp_json_str(LspJson* j, ByteSlice text) {
    return yyjson_mut_strncpy(j->doc, (const char*)text.ptr, (size_t)text.len);
}

[[nodiscard]] ExecStatus lsp_json_obj_add_str(
    LspJson* j,
    yyjson_mut_val* obj,
    const char* key,
    ByteSlice text
) {
    bool ok = yyjson_mut_obj_add_strncpy(j->doc, obj, key, (const char*)text.ptr, (size_t)text.len);
    return ok ? STATUS_OK : STATUS_ERR_OOM;
}

yyjson_val* lsp_json_get(yyjson_val* obj, const char* key) {
    return yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : nullptr;
}

ByteSlice lsp_json_slice(yyjson_val* val) {
    if (!yyjson_is_str(val)) {
        return slice_empty();
    }
    return slice_from_parts((const uint8_t*)yyjson_get_str(val), (uint64_t)yyjson_get_len(val));
}

bool lsp_json_u32(yyjson_val* val, uint32_t* out) {
    if (!yyjson_is_int(val)) {
        return false;
    }
    if (yyjson_is_uint(val)) {
        uint64_t v = yyjson_get_uint(val);
        if (v > INT32_MAX) {
            return false;
        }
        *out = u32_from_u64(v);
        return true;
    }
    return false;
}
