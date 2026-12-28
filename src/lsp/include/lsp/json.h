/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"

#include <yyjson.h>

typedef struct {
    yyjson_mut_doc* doc;
    yyjson_mut_val* root;
} LspJson;

/**
 * return the shared yyjson allocator backed by core heap allocation routines.
 */
const yyjson_alc* lsp_json_alc(void);

/**
 * begin a JSON-RPC request envelope and return its mutable params object.
 *
 * caller must call lsp_json_free whether or not serialization succeeds.
 */
[[nodiscard]] ExecStatus lsp_json_begin_request(
    LspJson* json,
    u64 id,
    ByteSlice method,
    yyjson_mut_val** out_params
);

/**
 * begin a JSON-RPC notification envelope and return its mutable params object.
 *
 * caller must call lsp_json_free whether or not serialization succeeds.
 */
[[nodiscard]] ExecStatus lsp_json_begin_notification(
    LspJson* json,
    ByteSlice method,
    yyjson_mut_val** out_params
);

/**
 * begin a JSON-RPC response envelope copying id and initializing result to null.
 */
[[nodiscard]] ExecStatus lsp_json_begin_response(LspJson* json, yyjson_val* id);

/**
 * replace the response result member with a JSON-RPC error object.
 */
[[nodiscard]] ExecStatus lsp_json_set_error(LspJson* json, i32 code, ByteSlice message);

/**
 * release all memory owned by a mutable JSON envelope and reset it to empty.
 */
void lsp_json_free(LspJson* json);

/**
 * serialize an envelope and append it to out; returns STATUS_ERR_INVALID for invalid UTF-8.
 */
[[nodiscard]] ExecStatus lsp_json_serialize(const LspJson* json, PageList* out);

/**
 * copy a byte slice into the document as a JSON string value, or return nullptr on OOM.
 */
yyjson_mut_val* lsp_json_str(LspJson* json, ByteSlice text);

/**
 * copy a byte slice as a named string member on obj.
 */
[[nodiscard]] ExecStatus lsp_json_obj_add_str(
    LspJson* json,
    yyjson_mut_val* obj,
    const char* key,
    ByteSlice text
);

/**
 * return the named member of an object value, or nullptr when absent or not an object.
 */
yyjson_val* lsp_json_get(yyjson_val* obj, const char* key);

/**
 * view a JSON string value as a byte slice, returning empty for non-strings.
 */
ByteSlice lsp_json_slice(yyjson_val* value);

/**
 * extract a non-negative integer fitting in a signed 32-bit protocol field.
 */
bool lsp_json_u32(yyjson_val* value, u32* out);
