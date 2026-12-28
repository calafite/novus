/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u64 TOML_SOURCE_MAX = 1ULL << 20;
constexpr u32 TOML_NODES_MAX = 1U << 16;
constexpr u32 TOML_DEPTH_MAX = 16;
constexpr u32 TOML_ERROR_TEXT_MAX = 160;
constexpr u32 TOML_NODE_NONE = 0;

typedef enum : u8 {
    TOML_NODE_TABLE = 0,
    TOML_NODE_ARRAY,
    TOML_NODE_STRING,
    TOML_NODE_INT,
    TOML_NODE_FLOAT,
    TOML_NODE_BOOL,
    TOML_NODE_OTHER,
} TomlKind;

typedef enum : u8 {
    TOML_ERR_NONE = 0,
    TOML_ERR_UNSUPPORTED,
    TOML_ERR_SYNTAX,
    TOML_ERR_TOO_BIG,
    TOML_ERR_TOO_DEEP,
} TomlErrorKind;

typedef struct {
    i64 int_val;
    u32 line;
    u32 col;
    u32 key_off;
    u32 key_len;
    u32 text_off;
    u32 text_len;
    u32 first_child;
    u32 next;
    u32 count;
    TomlKind kind;
    bool bool_val;
} TomlNode;

typedef struct TomlDoc TomlDoc;

typedef struct {
    TomlErrorKind kind;
    u32 line;
    u32 text_len;
    u8 text[TOML_ERROR_TEXT_MAX];
} TomlError;

/**
 * return true when the build includes TOML parsing support.
 */
[[nodiscard]] bool toml_supported(void);

/**
 * install allocator hooks for the TOML parser before any document is parsed.
 */
void toml_runtime_init(void);

/**
 * allocate an empty TOML document backed by allocator.
 */
[[nodiscard]] ExecStatus toml_doc_create(Allocator allocator, TomlDoc** out_doc);

/**
 * release a TOML document and its backing buffers, ignoring null.
 */
void toml_doc_destroy(TomlDoc* document);

/**
 * reset a TOML document to empty while retaining allocated capacity.
 */
void toml_doc_clear(TomlDoc* document);

/**
 * parse source as TOML 1.0 into document, describing rejections in out_error.
 */
[[nodiscard]] ExecStatus toml_doc_parse(TomlDoc* document, ByteSlice source, TomlError* out_error);

/**
 * return the node stored at index within document.
 */
[[nodiscard]] const TomlNode* toml_node(const TomlDoc* document, u32 index);

/**
 * return the key slice for a table member node.
 */
[[nodiscard]] ByteSlice toml_key(const TomlDoc* document, const TomlNode* node);

/**
 * return the string or float literal slice for a scalar node.
 */
[[nodiscard]] ByteSlice toml_text(const TomlDoc* document, const TomlNode* node);

/**
 * return the child index matching key inside table_index, or TOML_NODE_NONE.
 */
[[nodiscard]] u32 toml_find(const TomlDoc* document, u32 table_index, ByteSlice key);

/**
 * append the node subtree as compact JSON into out_json.
 */
[[nodiscard]] ExecStatus toml_to_json(
    const TomlDoc* document,
    u32 node_index,
    ByteBuffer* out_json
);
