#include "config/toml_doc.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

void toml_doc_init(TomlDoc* doc) {
    assert(doc != nullptr);
    heap_buf_init(&doc->nodes);
    heap_buf_init(&doc->pool);
}

void toml_doc_destroy(TomlDoc* doc) {
    assert(doc != nullptr);
    heap_buf_destroy(&doc->nodes);
    heap_buf_destroy(&doc->pool);
}

const TomlNode* toml_node(const TomlDoc* doc, uint32_t index) {
    assert(doc != nullptr);
    assert((uint64_t)index * sizeof(TomlNode) < doc->nodes.len);
    return &((const TomlNode*)doc->nodes.data)[index];
}

ByteSlice toml_key(const TomlDoc* doc, const TomlNode* node) {
    return slice_from_parts(doc->pool.data + node->key_off, node->key_len);
}

ByteSlice toml_text(const TomlDoc* doc, const TomlNode* node) {
    return slice_from_parts(doc->pool.data + node->text_off, node->text_len);
}

uint32_t toml_find(const TomlDoc* doc, uint32_t table, ByteSlice key) {
    const TomlNode* tab = toml_node(doc, table);
    if (tab->kind != TOML_NODE_TABLE) {
        return TOML_NODE_NONE;
    }
    for (uint32_t at = tab->first_child; at != TOML_NODE_NONE; at = toml_node(doc, at)->next) {
        if (slice_eq(toml_key(doc, toml_node(doc, at)), key)) {
            return at;
        }
    }
    return TOML_NODE_NONE;
}

static ExecStatus put(HeapBuf* out, const char* text) {
    ByteSlice slice = slice_from_cstr(text);
    return heap_buf_append(out, slice.ptr, slice.len);
}

static ExecStatus put_byte(HeapBuf* out, uint8_t byte) {
    return heap_buf_append(out, &byte, 1);
}

static ExecStatus put_int(HeapBuf* out, int64_t value) {
    uint8_t digits[20];
    uint32_t n = 0;
    bool negative = value < 0;
    uint64_t mag = negative ? (uint64_t)0 - (uint64_t)value : (uint64_t)value;
    do {
        digits[n] = u8_from_u64('0' + mag % 10U);
        mag /= 10U;
        n += 1U;
    } while (mag > 0);
    ExecStatus st = negative ? put_byte(out, '-') : STATUS_OK;
    while (st == STATUS_OK && n > 0) {
        n -= 1U;
        st = put_byte(out, digits[n]);
    }
    return st;
}

static ExecStatus put_string(HeapBuf* out, ByteSlice text) {
    static const char HEX[] = "0123456789abcdef";
    ExecStatus st = put_byte(out, '"');
    for (uint64_t i = 0; st == STATUS_OK && i < text.len; i += 1U) {
        uint8_t ch = text.ptr[i];
        if (ch == '"' || ch == '\\') {
            st = put_byte(out, '\\');
            st = st == STATUS_OK ? put_byte(out, ch) : st;
        } else if (ch < 0x20U) {
            st = put(out, "\\u00");
            st = st == STATUS_OK ? put_byte(out, (uint8_t)HEX[ch >> 4U]) : st;
            st = st == STATUS_OK ? put_byte(out, (uint8_t)HEX[ch & 15U]) : st;
        } else {
            st = put_byte(out, ch);
        }
    }
    return st == STATUS_OK ? put_byte(out, '"') : st;
}

static bool float_is_finite(ByteSlice literal) {
    for (uint64_t i = 0; i < literal.len; i += 1U) {
        if (literal.ptr[i] == 'n') {
            return false;
        }
    }
    return literal.len > 0;
}

typedef struct {
    uint32_t node;
    uint32_t next_child;
} JsonFrame;

static ExecStatus put_scalar(const TomlDoc* doc, const TomlNode* node, HeapBuf* out) {
    switch (node->kind) {
    case TOML_NODE_STRING:
        return put_string(out, toml_text(doc, node));
    case TOML_NODE_INT:
        return put_int(out, node->int_val);
    case TOML_NODE_FLOAT: {
        ByteSlice literal = toml_text(doc, node);
        if (!float_is_finite(literal)) {
            return put(out, "null");
        }
        return heap_buf_append(out, literal.ptr, literal.len);
    }
    case TOML_NODE_BOOL:
        return put(out, node->bool_val ? "true" : "false");
    case TOML_NODE_OTHER:
        return put(out, "null");
    case TOML_NODE_TABLE:
    case TOML_NODE_ARRAY:
        break;
    }
    return put(out, "null");
}

[[nodiscard]] ExecStatus toml_to_json(const TomlDoc* doc, uint32_t node, HeapBuf* out) {
    assert(doc != nullptr);
    assert(out != nullptr);
    JsonFrame stack[TOML_DEPTH_MAX + 1U];
    uint32_t depth = 0;
    const TomlNode* start = toml_node(doc, node);
    if (start->kind != TOML_NODE_TABLE && start->kind != TOML_NODE_ARRAY) {
        return put_scalar(doc, start, out);
    }
    ExecStatus st = put_byte(out, start->kind == TOML_NODE_TABLE ? '{' : '[');
    stack[0] = (JsonFrame){ .node = node, .next_child = start->first_child };
    depth = 1;
    while (st == STATUS_OK && depth > 0) {
        JsonFrame* top = &stack[depth - 1U];
        const TomlNode* parent = toml_node(doc, top->node);
        bool is_table = parent->kind == TOML_NODE_TABLE;
        if (top->next_child == TOML_NODE_NONE) {
            st = put_byte(out, is_table ? '}' : ']');
            depth -= 1U;
            continue;
        }
        uint32_t child_idx = top->next_child;
        const TomlNode* child = toml_node(doc, child_idx);
        if (child_idx != parent->first_child) {
            st = put_byte(out, ',');
        }
        top->next_child = child->next;
        if (st == STATUS_OK && is_table) {
            st = put_string(out, toml_key(doc, child));
            st = st == STATUS_OK ? put_byte(out, ':') : st;
        }
        if (st != STATUS_OK) {
            break;
        }
        if (child->kind != TOML_NODE_TABLE && child->kind != TOML_NODE_ARRAY) {
            st = put_scalar(doc, child, out);
            continue;
        }
        if (depth > TOML_DEPTH_MAX) {
            return STATUS_ERR_OVERFLOW;
        }
        st = put_byte(out, child->kind == TOML_NODE_TABLE ? '{' : '[');
        stack[depth] = (JsonFrame){ .node = child_idx, .next_child = child->first_child };
        depth += 1U;
    }
    return st;
}
