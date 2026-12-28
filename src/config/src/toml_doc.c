/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#include "config/toml_doc.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "toml_internal.h"

#include <assert.h>

/**
 * allocate an empty TOML document backed by allocator.
 */
[[nodiscard]] ExecStatus toml_doc_create(Allocator allocator, TomlDoc** out_doc) {
    assert(out_doc != nullptr);
    *out_doc = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    TomlDoc* document = nullptr;
    TRY(allocator_new(allocator, TomlDoc, &document));
    document->allocator = allocator;
    ExecStatus status = byte_buffer_create(allocator, 0, &document->nodes);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &document->pool);
    }
    if (status != STATUS_OK) {
        toml_doc_destroy(document);
        return status;
    }
    *out_doc = document;
    return STATUS_OK;
}

/**
 * release a TOML document and its backing buffers, ignoring null.
 */
void toml_doc_destroy(TomlDoc* document) {
    if (document == nullptr) {
        return;
    }
    Allocator allocator = document->allocator;
    byte_buffer_destroy(document->nodes);
    byte_buffer_destroy(document->pool);
    allocator_delete(allocator, TomlDoc, document);
}

/**
 * reset a TOML document to empty while retaining allocated capacity.
 */
void toml_doc_clear(TomlDoc* document) {
    if (document == nullptr) {
        return;
    }
    byte_buffer_clear(document->nodes);
    byte_buffer_clear(document->pool);
}

/**
 * return the node stored at index within document.
 */
[[nodiscard]] const TomlNode* toml_node(const TomlDoc* document, u32 index) {
    assert(document != nullptr);
    u64 offset = static_cast(u64, index) * static_cast(u64, sizeof(TomlNode));
    assert(offset < byte_buffer_length(document->nodes));
    const u8* base = byte_buffer_data(document->nodes);
    return reinterpret_cast(const TomlNode*, base + offset);
}

/**
 * return the key slice for a table member node.
 */
[[nodiscard]] ByteSlice toml_key(const TomlDoc* document, const TomlNode* node) {
    assert(document != nullptr);
    assert(node != nullptr);
    if (node->key_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(document->pool) + node->key_off, node->key_len);
}

/**
 * return the string or float literal slice for a scalar node.
 */
[[nodiscard]] ByteSlice toml_text(const TomlDoc* document, const TomlNode* node) {
    assert(document != nullptr);
    assert(node != nullptr);
    if (node->text_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(document->pool) + node->text_off, node->text_len);
}

/**
 * return the child index matching key inside table_index, or TOML_NODE_NONE.
 */
[[nodiscard]] u32 toml_find(const TomlDoc* document, u32 table_index, ByteSlice key) {
    const TomlNode* table = toml_node(document, table_index);
    if (table->kind != TOML_NODE_TABLE) {
        return TOML_NODE_NONE;
    }
    for (u32 at = table->first_child; at != TOML_NODE_NONE; at = toml_node(document, at)->next) {
        if (slice_eq(toml_key(document, toml_node(document, at)), key)) {
            return at;
        }
    }
    return TOML_NODE_NONE;
}

/**
 * append a single byte to out_buffer.
 */
[[nodiscard]] static ExecStatus put_byte(ByteBuffer* out_buffer, u8 byte) {
    return byte_buffer_append(out_buffer, slice_from_parts(&byte, 1U));
}

/**
 * append a signed 64-bit integer as decimal ASCII digits.
 */
[[nodiscard]] static ExecStatus put_int(ByteBuffer* out_buffer, i64 value) {
    u8 digits[20];
    u32 count = 0U;
    bool negative = value < 0;
    u64 magnitude = static_cast(u64, value);
    if (negative) {
        magnitude = 0ULL - magnitude;
    }
    do {
        u64 digit = static_cast(u64, '0') + magnitude % 10U;
        digits[count] = narrow_u8(digit);
        magnitude /= 10ULL;
        count += 1U;
    } while (magnitude > 0ULL);
    if (negative) {
        TRY(put_byte(out_buffer, '-'));
    }
    while (count > 0U) {
        count -= 1U;
        TRY(put_byte(out_buffer, digits[count]));
    }
    return STATUS_OK;
}

/**
 * append a single control byte escaped as a four-digit unicode JSON escape.
 */
[[nodiscard]] static ExecStatus put_control_escape(ByteBuffer* out_buffer, u8 byte) {
    static const char HEX[] = "0123456789abcdef";
    TRY(byte_buffer_append(out_buffer, SLICE_LIT("\\u00")));
    TRY(put_byte(out_buffer, static_cast(u8, HEX[byte >> 4U])));
    return put_byte(out_buffer, static_cast(u8, HEX[byte & 15U]));
}

/**
 * append text encoded as a quoted JSON string literal.
 */
[[nodiscard]] static ExecStatus put_string(ByteBuffer* out_buffer, ByteSlice text) {
    TRY(put_byte(out_buffer, '"'));
    for (u64 index = 0U; index < text.len; index += 1U) {
        u8 byte = text.ptr[index];
        if (byte == '"' || byte == '\\') {
            TRY(put_byte(out_buffer, '\\'));
            TRY(put_byte(out_buffer, byte));
        } else if (byte < 0x20U) {
            TRY(put_control_escape(out_buffer, byte));
        } else {
            TRY(put_byte(out_buffer, byte));
        }
    }
    return put_byte(out_buffer, '"');
}

/**
 * return true when a float literal string represents a finite JSON number.
 */
[[nodiscard]] static bool float_is_finite(ByteSlice literal) {
    for (u64 index = 0U; index < literal.len; index += 1U) {
        if (literal.ptr[index] == 'n') {
            return false;
        }
    }
    return literal.len > 0U;
}

/**
 * return true when kind denotes a table or array container node.
 */
[[nodiscard]] static bool is_container_kind(TomlKind kind) {
    return kind == TOML_NODE_TABLE || kind == TOML_NODE_ARRAY;
}

/**
 * append the opening delimiter for a table or array container.
 */
[[nodiscard]] static ExecStatus put_open_delim(ByteBuffer* out_buffer, TomlKind kind) {
    if (kind == TOML_NODE_TABLE) {
        return put_byte(out_buffer, '{');
    }
    return put_byte(out_buffer, '[');
}

/**
 * append the closing delimiter for a table or array container.
 */
[[nodiscard]] static ExecStatus put_close_delim(ByteBuffer* out_buffer, bool is_table) {
    if (is_table) {
        return put_byte(out_buffer, '}');
    }
    return put_byte(out_buffer, ']');
}

/**
 * append a scalar TOML node formatted as JSON into out_buffer.
 */
[[nodiscard]] static ExecStatus put_scalar(
    const TomlDoc* document,
    const TomlNode* node,
    ByteBuffer* out_buffer
) {
    switch (node->kind) {
    case TOML_NODE_STRING:
        return put_string(out_buffer, toml_text(document, node));
    case TOML_NODE_INT:
        return put_int(out_buffer, node->int_val);
    case TOML_NODE_FLOAT: {
        ByteSlice literal = toml_text(document, node);
        if (!float_is_finite(literal)) {
            return byte_buffer_append(out_buffer, SLICE_LIT("null"));
        }
        return byte_buffer_append(out_buffer, literal);
    }
    case TOML_NODE_BOOL:
        if (node->bool_val) {
            return byte_buffer_append(out_buffer, SLICE_LIT("true"));
        }
        return byte_buffer_append(out_buffer, SLICE_LIT("false"));
    case TOML_NODE_OTHER:
    case TOML_NODE_TABLE:
    case TOML_NODE_ARRAY:
        break;
    }
    return byte_buffer_append(out_buffer, SLICE_LIT("null"));
}

typedef struct {
    u32 node;
    u32 next_child;
} JsonFrame;

/**
 * append a table member key and colon prefix when emitting inside a table.
 */
[[nodiscard]] static ExecStatus put_member_key(
    const TomlDoc* document,
    const TomlNode* child,
    bool is_table,
    ByteBuffer* out_buffer
) {
    if (!is_table) {
        return STATUS_OK;
    }
    TRY(put_string(out_buffer, toml_key(document, child)));
    return put_byte(out_buffer, ':');
}

/**
 * append the node subtree as compact JSON into out_json.
 */
[[nodiscard]] ExecStatus toml_to_json(
    const TomlDoc* document,
    u32 node_index,
    ByteBuffer* out_json
) {
    assert(document != nullptr);
    assert(out_json != nullptr);
    JsonFrame stack[TOML_DEPTH_MAX + 1U];
    const TomlNode* start = toml_node(document, node_index);
    if (!is_container_kind(start->kind)) {
        return put_scalar(document, start, out_json);
    }
    TRY(put_open_delim(out_json, start->kind));
    stack[0] = (JsonFrame){ .node = node_index, .next_child = start->first_child };
    u32 depth = 1U;
    while (depth > 0U) {
        JsonFrame* top = &stack[depth - 1U];
        const TomlNode* parent = toml_node(document, top->node);
        bool is_table = parent->kind == TOML_NODE_TABLE;
        if (top->next_child == TOML_NODE_NONE) {
            TRY(put_close_delim(out_json, is_table));
            depth -= 1U;
            continue;
        }
        u32 child_index = top->next_child;
        const TomlNode* child = toml_node(document, child_index);
        if (child_index != parent->first_child) {
            TRY(put_byte(out_json, ','));
        }
        top->next_child = child->next;
        TRY(put_member_key(document, child, is_table, out_json));
        if (!is_container_kind(child->kind)) {
            TRY(put_scalar(document, child, out_json));
            continue;
        }
        if (depth > TOML_DEPTH_MAX) {
            return STATUS_ERR_OVERFLOW;
        }
        TRY(put_open_delim(out_json, child->kind));
        stack[depth] = (JsonFrame){ .node = child_index, .next_child = child->first_child };
        depth += 1U;
    }
    return STATUS_OK;
}
