#pragma once

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>
#include <yyjson.h>

/* The allocator every document of the client uses; it forwards to the src/core allocators. */
const yyjson_alc* lsp_json_alc(void);

/* An outgoing message under construction; the root holds the JSON-RPC envelope. */
typedef struct {
    yyjson_mut_doc* doc;
    yyjson_mut_val* root;
} LspJson;

/*
 * Each begin function creates the envelope and returns the params (or result) value to be
 * filled with the yyjson_mut_* functions on j->doc, which owns every value. Free with
 * lsp_json_free whether or not the message was serialized.
 */
[[nodiscard]] ExecStatus lsp_json_begin_request(
    LspJson* j,
    uint64_t id,
    ByteSlice method,
    yyjson_mut_val** out_params
);
[[nodiscard]] ExecStatus lsp_json_begin_notification(
    LspJson* j,
    ByteSlice method,
    yyjson_mut_val** out_params
);

/* id is copied from the request being answered; the result starts out null. */
[[nodiscard]] ExecStatus lsp_json_begin_response(LspJson* j, yyjson_val* id);
[[nodiscard]] ExecStatus lsp_json_set_error(LspJson* j, int32_t code, ByteSlice message);
void lsp_json_free(LspJson* j);

/* Appends the serialized message to out; STATUS_ERR_INVALID for text that is not UTF-8. */
[[nodiscard]] ExecStatus lsp_json_serialize(const LspJson* j, PageList* out);

/* Copies text into the document; null on exhaustion. */
yyjson_mut_val* lsp_json_str(LspJson* j, ByteSlice text);
[[nodiscard]] ExecStatus lsp_json_obj_add_str(
    LspJson* j,
    yyjson_mut_val* obj,
    const char* key,
    ByteSlice text
);

/* The member of an object, or null. */
yyjson_val* lsp_json_get(yyjson_val* obj, const char* key);

/* A string value as a slice, empty for anything else. */
ByteSlice lsp_json_slice(yyjson_val* val);

/* A non-negative integer that fits 32 bits (the protocol's positions and versions). */
bool lsp_json_u32(yyjson_val* val, uint32_t* out);
