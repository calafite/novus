/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/json.h"

#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"

#include <stddef.h>
#include <yyjson.h>

/**
 * allocate bytes through core_alloc for yyjson.
 */
static void* alc_malloc(void* context, usize size) {
    static_cast(void, context);
    return core_alloc(static_cast(u64, size));
}

/**
 * resize an allocation through core_realloc for yyjson.
 */
static void* alc_realloc(void* context, void* memory, usize old_size, usize size) {
    static_cast(void, context);
    static_cast(void, old_size);
    return core_realloc(memory, static_cast(u64, size));
}

/**
 * release memory through core_free for yyjson.
 */
static void alc_free(void* context, void* memory) {
    static_cast(void, context);
    core_free(memory);
}

static const yyjson_alc ALC = {
    .malloc = alc_malloc,
    .realloc = alc_realloc,
    .free = alc_free,
    .ctx = nullptr,
};

/**
 * return the shared yyjson allocator backed by core memory primitives.
 */
const yyjson_alc* lsp_json_alc(void) {
    return &ALC;
}

/**
 * allocate a new mutable document with a JSON-RPC 2.0 root object.
 */
static ExecStatus begin_envelope(LspJson* json) {
    json->doc = yyjson_mut_doc_new(&ALC);
    if (json->doc == nullptr) {
        json->root = nullptr;
        return STATUS_ERR_OOM;
    }
    json->root = yyjson_mut_obj(json->doc);
    if (json->root == nullptr) {
        lsp_json_free(json);
        return STATUS_ERR_OOM;
    }
    if (!yyjson_mut_obj_add_str(json->doc, json->root, "jsonrpc", "2.0")) {
        lsp_json_free(json);
        return STATUS_ERR_OOM;
    }
    yyjson_mut_doc_set_root(json->doc, json->root);
    return STATUS_OK;
}

/**
 * add the JSON-RPC method string field to the envelope root.
 */
static ExecStatus add_method(LspJson* json, ByteSlice method) {
    const char* text = reinterpret_cast(const char*, method.ptr);
    bool ok = yyjson_mut_obj_add_strncpy(
        json->doc, json->root, "method", text, static_cast(usize, method.len)
    );
    if (ok) {
        return STATUS_OK;
    }
    return STATUS_ERR_OOM;
}

/**
 * create and attach an empty params object to the envelope root.
 */
static ExecStatus add_params(LspJson* json, yyjson_mut_val** out_params) {
    yyjson_mut_val* params = yyjson_mut_obj(json->doc);
    if (params == nullptr) {
        return STATUS_ERR_OOM;
    }
    if (!yyjson_mut_obj_add_val(json->doc, json->root, "params", params)) {
        return STATUS_ERR_OOM;
    }
    *out_params = params;
    return STATUS_OK;
}

/**
 * initialize a JSON-RPC request envelope with id, method, and params object.
 */
[[nodiscard]] ExecStatus lsp_json_begin_request(
    LspJson* json,
    u64 id,
    ByteSlice method,
    yyjson_mut_val** out_params
) {
    ExecStatus status = begin_envelope(json);
    if (status != STATUS_OK) {
        return status;
    }
    if (!yyjson_mut_obj_add_uint(json->doc, json->root, "id", id)) {
        status = STATUS_ERR_OOM;
    }
    if (status == STATUS_OK) {
        status = add_method(json, method);
    }
    if (status == STATUS_OK) {
        status = add_params(json, out_params);
    }
    if (status != STATUS_OK) {
        lsp_json_free(json);
    }
    return status;
}

/**
 * initialize a JSON-RPC notification envelope with method and params object.
 */
[[nodiscard]] ExecStatus lsp_json_begin_notification(
    LspJson* json,
    ByteSlice method,
    yyjson_mut_val** out_params
) {
    ExecStatus status = begin_envelope(json);
    if (status != STATUS_OK) {
        return status;
    }
    status = add_method(json, method);
    if (status == STATUS_OK) {
        status = add_params(json, out_params);
    }
    if (status != STATUS_OK) {
        lsp_json_free(json);
    }
    return status;
}

/**
 * initialize a JSON-RPC response envelope carrying a copy of id and a null result.
 */
[[nodiscard]] ExecStatus lsp_json_begin_response(LspJson* json, yyjson_val* id) {
    ExecStatus status = begin_envelope(json);
    if (status != STATUS_OK) {
        return status;
    }
    yyjson_mut_val* copy = yyjson_val_mut_copy(json->doc, id);
    if (copy == nullptr) {
        lsp_json_free(json);
        return STATUS_ERR_OOM;
    }
    if (!yyjson_mut_obj_add_val(json->doc, json->root, "id", copy)) {
        lsp_json_free(json);
        return STATUS_ERR_OOM;
    }
    if (!yyjson_mut_obj_add_null(json->doc, json->root, "result")) {
        lsp_json_free(json);
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

/**
 * replace result on a response envelope with an error object holding code and message.
 */
[[nodiscard]] ExecStatus lsp_json_set_error(LspJson* json, i32 code, ByteSlice message) {
    yyjson_mut_val* error = yyjson_mut_obj(json->doc);
    if (error == nullptr) {
        return STATUS_ERR_OOM;
    }
    if (!yyjson_mut_obj_add_sint(json->doc, error, "code", static_cast(i64, code))) {
        return STATUS_ERR_OOM;
    }
    const char* text = reinterpret_cast(const char*, message.ptr);
    if (!yyjson_mut_obj_add_strncpy(
            json->doc, error, "message", text, static_cast(usize, message.len)
        )) {
        return STATUS_ERR_OOM;
    }
    static_cast(void, yyjson_mut_obj_remove_key(json->root, "result"));
    if (!yyjson_mut_obj_add_val(json->doc, json->root, "error", error)) {
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

/**
 * free the mutable yyjson document owned by json and clear its fields.
 */
void lsp_json_free(LspJson* json) {
    if (json->doc != nullptr) {
        yyjson_mut_doc_free(json->doc);
    }
    *json = (LspJson){ 0 };
}

/**
 * write the mutable document as compact JSON and append it to out.
 */
[[nodiscard]] ExecStatus lsp_json_serialize(const LspJson* json, PageList* out) {
    usize length = 0;
    yyjson_write_err error = { 0 };
    char* text = yyjson_mut_write_opts(json->doc, YYJSON_WRITE_NOFLAG, &ALC, &length, &error);
    if (text == nullptr) {
        if (error.code == YYJSON_WRITE_ERROR_MEMORY_ALLOCATION) {
            return STATUS_ERR_OOM;
        }
        return STATUS_ERR_INVALID;
    }
    ByteSlice slice = slice_from_parts(reinterpret_cast(const u8*, text), static_cast(u64, length));
    ExecStatus status = page_list_append(out, slice);
    core_free(text);
    return status;
}

/**
 * copy text into the mutable document as a string value.
 */
yyjson_mut_val* lsp_json_str(LspJson* json, ByteSlice text) {
    const char* data = reinterpret_cast(const char*, text.ptr);
    return yyjson_mut_strncpy(json->doc, data, static_cast(usize, text.len));
}

/**
 * add a copied string member under key on obj.
 */
[[nodiscard]] ExecStatus lsp_json_obj_add_str(
    LspJson* json,
    yyjson_mut_val* obj,
    const char* key,
    ByteSlice text
) {
    const char* data = reinterpret_cast(const char*, text.ptr);
    bool ok = yyjson_mut_obj_add_strncpy(json->doc, obj, key, data, static_cast(usize, text.len));
    if (ok) {
        return STATUS_OK;
    }
    return STATUS_ERR_OOM;
}

/**
 * look up a member by key on a JSON object, returning nullptr for non-objects.
 */
yyjson_val* lsp_json_get(yyjson_val* obj, const char* key) {
    if (yyjson_is_obj(obj)) {
        return yyjson_obj_get(obj, key);
    }
    return nullptr;
}

/**
 * borrow a JSON string value as a byte slice, or return an empty slice otherwise.
 */
ByteSlice lsp_json_slice(yyjson_val* value) {
    if (!yyjson_is_str(value)) {
        return slice_empty();
    }
    const u8* data = reinterpret_cast(const u8*, yyjson_get_str(value));
    return slice_from_parts(data, static_cast(u64, yyjson_get_len(value)));
}

/**
 * read a non-negative integer value bounded by INT32_MAX into out.
 */
bool lsp_json_u32(yyjson_val* value, u32* out) {
    if (!yyjson_is_int(value)) {
        return false;
    }
    if (yyjson_is_uint(value)) {
        u64 number = yyjson_get_uint(value);
        if (number > INT32_MAX) {
            return false;
        }
        *out = narrow_u32(number);
        return true;
    }
    return false;
}
