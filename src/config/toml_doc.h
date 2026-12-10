/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-10
 */

#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint64_t TOML_SOURCE_MAX = 1ULL << 20;
constexpr uint32_t TOML_NODES_MAX = 1U << 16;
constexpr uint32_t TOML_DEPTH_MAX = 16;
constexpr uint32_t TOML_ERROR_TEXT_MAX = 160;
constexpr uint32_t TOML_NODE_NONE = 0;

typedef enum : uint8_t {
    TOML_NODE_TABLE = 0,
    TOML_NODE_ARRAY,
    TOML_NODE_STRING,
    TOML_NODE_INT,
    TOML_NODE_FLOAT,
    TOML_NODE_BOOL,
    TOML_NODE_OTHER,
} TomlKind;

typedef enum : uint8_t {
    TOML_ERR_NONE = 0,
    TOML_ERR_UNSUPPORTED,
    TOML_ERR_SYNTAX,
    TOML_ERR_TOO_BIG,
    TOML_ERR_TOO_DEEP,
} TomlErrorKind;

/*
 * a parsed document as a flat node array; node 0 is the root table and 0 doubles as "no node"
 * for links, since nothing links to the root. a table's or array's children form a list through
 * first_child and next, in source order. key names a table member and text holds a string's
 * bytes or a float's literal, both offsets into the document's pool. line is the 1-based source
 * line of the value and col its 1-based column, both 0 when the library does not know them.
 */
typedef struct {
    int64_t int_val;
    uint32_t line;
    uint32_t col;
    uint32_t key_off;
    uint32_t key_len;
    uint32_t text_off;
    uint32_t text_len;
    uint32_t first_child;
    uint32_t next;
    uint32_t count;
    TomlKind kind;
    bool bool_val;
} TomlNode;

typedef struct {
    HeapBuf nodes;
    HeapBuf pool;
} TomlDoc;

typedef struct {
    TomlErrorKind kind;
    uint32_t line;
    uint32_t text_len;
    uint8_t text[TOML_ERROR_TEXT_MAX];
} TomlError;

bool toml_supported(void);

/*
 * installs the allocator of the TOML library. the library keeps it in process-wide state, so
 * this is called once from main (and from each test's main) before any document is parsed.
 */
void toml_runtime_init(void);

void toml_doc_init(TomlDoc* doc);
void toml_doc_destroy(TomlDoc* doc);

/*
 * parses src as TOML 1.0. a document the grammar rejects, that exceeds the node, depth or size
 * caps, or that this build cannot parse yields STATUS_ERR_INVALID with err describing why; only
 * STATUS_ERR_OOM is another error. a failed parse leaves the document empty.
 */
[[nodiscard]] ExecStatus toml_doc_parse(TomlDoc* doc, ByteSlice src, TomlError* err);

const TomlNode* toml_node(const TomlDoc* doc, uint32_t index);
ByteSlice toml_key(const TomlDoc* doc, const TomlNode* node);
ByteSlice toml_text(const TomlDoc* doc, const TomlNode* node);

/* the index of the member of a table with that key, or TOML_node_none. */
uint32_t toml_find(const TomlDoc* doc, uint32_t table, ByteSlice key);

/*
 * appends the node as compact JSON. dates and times, which JSON lacks, become null, as do
 * non-finite floats. the nesting is bounded by TOML_depth_max.
 */
[[nodiscard]] ExecStatus toml_to_json(const TomlDoc* doc, uint32_t node, HeapBuf* out);
