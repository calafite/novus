/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#include "config/toml_doc.h"

#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "toml_internal.h"

#include <assert.h>
#include <stdio.h>
#include <tomlc17.h>

typedef struct {
    const toml_datum_t* datum;
    u32 node;
    i32 next;
    u32 last;
} ParseFrame;

/**
 * forward tomlc17 reallocations through the core allocator wrapper.
 */
static void* hook_realloc(void* memory, usize size) {
    return core_realloc(memory, static_cast(u64, size));
}

/**
 * forward tomlc17 frees through the core allocator wrapper.
 */
static void hook_free(void* memory) {
    core_free(memory);
}

/**
 * return true when the build includes TOML parsing support.
 */
[[nodiscard]] bool toml_supported(void) {
    return true;
}

/**
 * install allocator hooks for the TOML parser before any document is parsed.
 */
void toml_runtime_init(void) {
    toml_option_t opt = toml_default_option();
    opt.check_utf8 = true;
    opt.mem_realloc = hook_realloc;
    opt.mem_free = hook_free;
    toml_set_option(opt);
}

/**
 * populate out_error with kind, line, and truncated text.
 */
static void set_error(TomlError* out_error, TomlErrorKind kind, u32 line, ByteSlice text) {
    *out_error = (TomlError){ .kind = kind, .line = line };
    ByteSlice kept = slice_take(text, TOML_ERROR_TEXT_MAX);
    core_memcpy(out_error->text, kept.ptr, kept.len);
    out_error->text_len = narrow_u32(kept.len);
}

/**
 * test whether byte is an ASCII decimal digit.
 */
[[nodiscard]] static bool is_digit(u8 byte) {
    return byte >= '0' && byte <= '9';
}

/**
 * parse an optional (line N) prefix from a tomlc17 error message.
 */
static void set_library_error(TomlError* out_error, const char* text_ptr) {
    ByteSlice text = slice_from_cstr(text_ptr);
    u32 line = 0U;
    if (slice_starts_with(text, SLICE_LIT("(line "))) {
        u64 cursor = 6U;
        while (cursor < text.len && is_digit(text.ptr[cursor])) {
            if (line >= UINT32_MAX / 10U) {
                break;
            }
            line = line * 10U + static_cast(u32, text.ptr[cursor] - '0');
            cursor += 1U;
        }
        while (cursor < text.len && text.ptr[cursor] != ' ') {
            cursor += 1U;
        }
        if (cursor < text.len) {
            text = slice_drop(text, cursor + 1U);
        }
    }
    set_error(out_error, TOML_ERR_SYNTAX, line, text);
}

/**
 * return the 1-based source line of datum, or zero when unavailable.
 */
[[nodiscard]] static u32 line_of(const toml_datum_t* datum) {
    if (datum->lineno > 0) {
        return static_cast(u32, datum->lineno);
    }
    return 0U;
}

/**
 * return the 1-based byte column of datum, or zero when unavailable.
 */
[[nodiscard]] static u32 col_of(const toml_datum_t* datum) {
    if (datum->colno > 0) {
        return static_cast(u32, datum->colno);
    }
    return 0U;
}

/**
 * append bytes to the document string pool and return the starting offset.
 */
[[nodiscard]] static ExecStatus pool_add(TomlDoc* document, ByteSlice data, u32* out_offset) {
    u64 current = byte_buffer_length(document->pool);
    if (current + data.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    *out_offset = narrow_u32(current);
    return byte_buffer_append(document->pool, data);
}

/**
 * return a mutable pointer to the node stored at index.
 */
[[nodiscard]] static TomlNode* node_mut(TomlDoc* document, u32 index) {
    u64 offset = static_cast(u64, index) * static_cast(u64, sizeof(TomlNode));
    u8* base = byte_buffer_mutable_data(document->nodes);
    return reinterpret_cast(TomlNode*, base + offset);
}

/**
 * populate a string node from raw pointer and signed length.
 */
[[nodiscard]] static ExecStatus fill_string(
    TomlDoc* document,
    u32 index,
    const char* text_ptr,
    i32 signed_len
) {
    u64 length = 0ULL;
    if (signed_len > 0) {
        length = static_cast(u64, signed_len);
    }
    u32 offset = 0U;
    ByteSlice slice = slice_from_parts(reinterpret_cast(const u8*, text_ptr), length);
    TRY(pool_add(document, slice, &offset));
    TomlNode* node = node_mut(document, index);
    node->kind = TOML_NODE_STRING;
    node->text_off = offset;
    node->text_len = narrow_u32(length);
    return STATUS_OK;
}

/**
 * populate a floating-point node with its shortest round-trip literal.
 */
[[nodiscard]] static ExecStatus fill_float(TomlDoc* document, u32 index, f64 value) {
    char literal[40];
    i32 written = snprintf(literal, sizeof(literal), "%.17g", value);
    u64 length = 0ULL;
    if (written > 0 && static_cast(usize, written) < sizeof(literal)) {
        length = static_cast(u64, written);
    }
    u32 offset = 0U;
    ByteSlice slice = slice_from_parts(reinterpret_cast(const u8*, literal), length);
    TRY(pool_add(document, slice, &offset));
    TomlNode* node = node_mut(document, index);
    node->kind = TOML_NODE_FLOAT;
    node->text_off = offset;
    node->text_len = narrow_u32(length);
    return STATUS_OK;
}

/**
 * populate a non-container node from datum.
 */
[[nodiscard]] static ExecStatus fill_scalar(
    TomlDoc* document,
    u32 index,
    const toml_datum_t* datum
) {
    TomlNode* node = node_mut(document, index);
    switch (datum->type) {
    case TOML_STRING:
        return fill_string(document, index, datum->u.str.ptr, datum->u.str.len);
    case TOML_INT64:
        node->kind = TOML_NODE_INT;
        node->int_val = datum->u.int64;
        return STATUS_OK;
    case TOML_FP64:
        return fill_float(document, index, datum->u.fp64);
    case TOML_BOOLEAN:
        node->kind = TOML_NODE_BOOL;
        node->bool_val = datum->u.boolean;
        return STATUS_OK;
    case TOML_UNKNOWN:
    case TOML_DATE:
    case TOML_TIME:
    case TOML_DATETIME:
    case TOML_DATETIMETZ:
        node->kind = TOML_NODE_OTHER;
        return STATUS_OK;
    case TOML_ARRAY:
    case TOML_TABLE:
        break;
    }
    return STATUS_OK;
}

/**
 * append a new node for datum and optional member key, returning its index.
 */
[[nodiscard]] static ExecStatus add_node(
    TomlDoc* document,
    const toml_datum_t* datum,
    ByteSlice key,
    u32* out_index
) {
    u64 count = byte_buffer_length(document->nodes) / static_cast(u64, sizeof(TomlNode));
    if (count >= TOML_NODES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TomlNode fresh = { .line = line_of(datum), .col = col_of(datum) };
    if (key.len > 0U) {
        TRY(pool_add(document, key, &fresh.key_off));
        fresh.key_len = narrow_u32(key.len);
    }
    ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &fresh), sizeof(fresh));
    TRY(byte_buffer_append(document->nodes, raw));
    *out_index = narrow_u32(count);
    if (datum->type == TOML_TABLE) {
        node_mut(document, *out_index)->kind = TOML_NODE_TABLE;
        return STATUS_OK;
    }
    if (datum->type == TOML_ARRAY) {
        node_mut(document, *out_index)->kind = TOML_NODE_ARRAY;
        return STATUS_OK;
    }
    return fill_scalar(document, *out_index, datum);
}

/**
 * return the number of direct children in a table or array datum.
 */
[[nodiscard]] static i32 child_count(const toml_datum_t* datum) {
    if (datum->type == TOML_TABLE) {
        return datum->u.tab.size;
    }
    return datum->u.arr.size;
}

/**
 * extract the child datum and optional key slice at child_index.
 */
[[nodiscard]] static const toml_datum_t* child_datum(
    const toml_datum_t* parent,
    i32 child_index,
    ByteSlice* out_key
) {
    *out_key = slice_empty();
    if (parent->type != TOML_TABLE) {
        return &parent->u.arr.elem[child_index];
    }
    i32 raw_len = parent->u.tab.len[child_index];
    u64 key_len = 0ULL;
    if (raw_len > 0) {
        key_len = static_cast(u64, raw_len);
    }
    const u8* key_ptr = reinterpret_cast(const u8*, parent->u.tab.key[child_index]);
    *out_key = slice_from_parts(key_ptr, key_len);
    return &parent->u.tab.value[child_index];
}

/**
 * link a newly created child node onto the end of frame's sibling list.
 */
static void link_child(TomlDoc* document, ParseFrame* frame, u32 child_index) {
    if (frame->last == TOML_NODE_NONE) {
        node_mut(document, frame->node)->first_child = child_index;
    } else {
        node_mut(document, frame->last)->next = child_index;
    }
    frame->last = child_index;
    node_mut(document, frame->node)->count += 1U;
}

/**
 * return true when datum represents a table or array container.
 */
[[nodiscard]] static bool datum_is_container(const toml_datum_t* datum) {
    return datum->type == TOML_TABLE || datum->type == TOML_ARRAY;
}

/**
 * iteratively convert a parsed tomlc17 tree into the flat node array.
 */
[[nodiscard]] static ExecStatus convert_tree(
    TomlDoc* document,
    const toml_datum_t* top,
    TomlError* out_error
) {
    ParseFrame stack[TOML_DEPTH_MAX];
    u32 root = 0U;
    TRY(add_node(document, top, slice_empty(), &root));
    stack[0] = (ParseFrame){ .datum = top, .node = root, .next = 0, .last = TOML_NODE_NONE };
    u32 depth = 1U;
    while (depth > 0U) {
        ParseFrame* frame = &stack[depth - 1U];
        if (frame->next >= child_count(frame->datum)) {
            depth -= 1U;
            continue;
        }
        i32 at = frame->next;
        frame->next += 1;
        ByteSlice key = slice_empty();
        const toml_datum_t* child = child_datum(frame->datum, at, &key);
        u32 index = 0U;
        TRY(add_node(document, child, key, &index));
        link_child(document, frame, index);
        if (!datum_is_container(child)) {
            continue;
        }
        if (depth >= TOML_DEPTH_MAX) {
            set_error(out_error, TOML_ERR_TOO_DEEP, line_of(child), SLICE_LIT("nesting too deep"));
            return STATUS_ERR_INVALID;
        }
        stack[depth] =
            (ParseFrame){ .datum = child, .node = index, .next = 0, .last = TOML_NODE_NONE };
        depth += 1U;
    }
    return STATUS_OK;
}

/**
 * parse source as TOML 1.0 into document, describing rejections in out_error.
 */
[[nodiscard]] ExecStatus toml_doc_parse(TomlDoc* document, ByteSlice source, TomlError* out_error) {
    assert(document != nullptr);
    assert(out_error != nullptr);
    *out_error = (TomlError){ 0 };
    toml_doc_clear(document);
    if (source.len > TOML_SOURCE_MAX) {
        set_error(out_error, TOML_ERR_TOO_BIG, 0U, SLICE_LIT("file too large"));
        return STATUS_ERR_INVALID;
    }
    const char* text = "";
    if (source.len > 0U) {
        text = reinterpret_cast(const char*, source.ptr);
    }
    toml_result_t result = toml_parse(text, narrow_i32(source.len));
    if (!result.ok) {
        set_library_error(out_error, result.errmsg);
        toml_free(result);
        return STATUS_ERR_INVALID;
    }
    ExecStatus status = convert_tree(document, &result.toptab, out_error);
    toml_free(result);
    if (status == STATUS_ERR_OVERFLOW) {
        set_error(out_error, TOML_ERR_TOO_BIG, 0U, SLICE_LIT("document too large"));
        status = STATUS_ERR_INVALID;
    }
    if (status != STATUS_OK) {
        toml_doc_clear(document);
    }
    return status;
}
