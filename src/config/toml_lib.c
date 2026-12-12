/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-10
 */

#include "config/toml_doc.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <tomlc17.h>

typedef struct {
    const toml_datum_t* datum;
    uint32_t node;
    int32_t next;
    uint32_t last;
} Frame;

static void* hook_realloc(void* ptr, size_t len) {
    return core_realloc(ptr, (uint64_t)len);
}

static void hook_free(void* ptr) {
    core_free(ptr);
}

bool toml_supported(void) {
    return true;
}

void toml_runtime_init(void) {
    toml_option_t opt = toml_default_option();
    opt.check_utf8 = true;
    opt.mem_realloc = hook_realloc;
    opt.mem_free = hook_free;
    toml_set_option(opt);
}

static void set_error(TomlError* err, TomlErrorKind kind, uint32_t line, ByteSlice text) {
    *err = (TomlError){ .kind = kind, .line = line };
    ByteSlice kept = slice_take(text, TOML_ERROR_TEXT_MAX);
    core_memcpy(err->text, kept.ptr, kept.len);
    err->text_len = u32_from_u64(kept.len);
}

static void set_library_error(TomlError* err, const char* message) {
    ByteSlice text = slice_from_cstr(message);
    uint32_t line = 0;
    if (slice_starts_with(text, slice_from_cstr("(line "))) {
        uint64_t pos = 6;
        while (pos < text.len && text.ptr[pos] >= '0' && text.ptr[pos] <= '9'
               && line < UINT32_MAX / 10U) {
            line = line * 10U + (uint32_t)(text.ptr[pos] - '0');
            pos += 1U;
        }
        while (pos < text.len && text.ptr[pos] != ' ') {
            pos += 1U;
        }
        if (pos < text.len) {
            text = slice_drop(text, pos + 1U);
        }
    }
    set_error(err, TOML_ERR_SYNTAX, line, text);
}

/* the 1-based source line of a parsed value, or 0 when the library did not record one. */
static uint32_t line_of(const toml_datum_t* datum) {
    return datum->lineno > 0 ? (uint32_t)datum->lineno : 0U;
}

/*
 * the 1-based byte column of a parsed value, or 0 when the library did not record one. the
 * column is where the value starts, not the key.
 */
static uint32_t col_of(const toml_datum_t* datum) {
    return datum->colno > 0 ? (uint32_t)datum->colno : 0U;
}

static ExecStatus pool_add(TomlDoc* doc, const void* data, uint64_t len, uint32_t* out_off) {
    if (doc->pool.len + len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    *out_off = u32_from_u64(doc->pool.len);
    return heap_buf_append(&doc->pool, data, len);
}

static TomlNode* node_at(TomlDoc* doc, uint32_t index) {
    return &((TomlNode*)doc->nodes.data)[index];
}

static ExecStatus fill_scalar(TomlDoc* doc, uint32_t index, const toml_datum_t* datum) {
    TomlNode* node = node_at(doc, index);
    switch (datum->type) {
    case TOML_STRING: {
        node->kind = TOML_NODE_STRING;
        uint32_t off = 0;
        uint64_t len = datum->u.str.len < 0 ? 0U : (uint64_t)datum->u.str.len;
        ExecStatus st = pool_add(doc, datum->u.str.ptr, len, &off);
        node = node_at(doc, index);
        node->text_off = off;
        node->text_len = u32_from_u64(len);
        return st;
    }
    case TOML_INT64:
        node->kind = TOML_NODE_INT;
        node->int_val = datum->u.int64;
        return STATUS_OK;
    case TOML_FP64: {
        char literal[40];
        int written = snprintf(literal, sizeof(literal), "%.17g", datum->u.fp64);
        uint64_t len = written > 0 && (size_t)written < sizeof(literal) ? (uint64_t)written : 0U;
        node->kind = TOML_NODE_FLOAT;
        uint32_t off = 0;
        ExecStatus st = pool_add(doc, literal, len, &off);
        node = node_at(doc, index);
        node->text_off = off;
        node->text_len = u32_from_u64(len);
        return st;
    }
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

static ExecStatus add_node(
    TomlDoc* doc,
    const toml_datum_t* datum,
    const char* key,
    int key_len,
    uint32_t* out_index
) {
    uint64_t count = doc->nodes.len / (uint64_t)sizeof(TomlNode);
    if (count >= TOML_NODES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TomlNode fresh = { .line = line_of(datum), .col = col_of(datum) };
    if (key != nullptr) {
        uint64_t len = key_len < 0 ? 0U : (uint64_t)key_len;
        ExecStatus kst = pool_add(doc, key, len, &fresh.key_off);
        if (kst != STATUS_OK) {
            return kst;
        }
        fresh.key_len = u32_from_u64(len);
    }
    ExecStatus st = heap_buf_append(&doc->nodes, &fresh, (uint64_t)sizeof(fresh));
    if (st != STATUS_OK) {
        return st;
    }
    *out_index = u32_from_u64(count);
    if (datum->type == TOML_TABLE || datum->type == TOML_ARRAY) {
        node_at(doc, *out_index)->kind =
            datum->type == TOML_TABLE ? TOML_NODE_TABLE : TOML_NODE_ARRAY;
        return STATUS_OK;
    }
    return fill_scalar(doc, *out_index, datum);
}

static int32_t child_count(const toml_datum_t* datum) {
    return datum->type == TOML_TABLE ? datum->u.tab.size : datum->u.arr.size;
}

static ExecStatus convert(TomlDoc* doc, const toml_datum_t* top, TomlError* err) {
    Frame stack[TOML_DEPTH_MAX];
    uint32_t depth = 0;
    uint32_t root = 0;
    ExecStatus st = add_node(doc, top, nullptr, 0, &root);
    if (st != STATUS_OK) {
        return st;
    }
    stack[0] = (Frame){ .datum = top, .node = root, .next = 0, .last = TOML_NODE_NONE };
    depth = 1;
    while (depth > 0) {
        Frame* frame = &stack[depth - 1U];
        const toml_datum_t* parent = frame->datum;
        if (frame->next >= child_count(parent)) {
            depth -= 1U;
            continue;
        }
        int32_t at = frame->next;
        frame->next += 1;
        bool is_table = parent->type == TOML_TABLE;
        const toml_datum_t* child = is_table ? &parent->u.tab.value[at] : &parent->u.arr.elem[at];
        uint32_t index = 0;
        st = add_node(
            doc, child, is_table ? parent->u.tab.key[at] : nullptr,
            is_table ? parent->u.tab.len[at] : 0, &index
        );
        if (st != STATUS_OK) {
            return st;
        }
        if (frame->last == TOML_NODE_NONE) {
            node_at(doc, frame->node)->first_child = index;
        } else {
            node_at(doc, frame->last)->next = index;
        }
        frame->last = index;
        node_at(doc, frame->node)->count += 1U;
        if (child->type != TOML_TABLE && child->type != TOML_ARRAY) {
            continue;
        }
        if (depth >= TOML_DEPTH_MAX) {
            set_error(err, TOML_ERR_TOO_DEEP, line_of(child), slice_from_cstr("nesting too deep"));
            return STATUS_ERR_INVALID;
        }
        stack[depth] = (Frame){ .datum = child, .node = index, .next = 0, .last = TOML_NODE_NONE };
        depth += 1U;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus toml_doc_parse(TomlDoc* doc, ByteSlice src, TomlError* err) {
    assert(doc != nullptr);
    assert(err != nullptr);
    *err = (TomlError){ 0 };
    doc->nodes.len = 0;
    doc->pool.len = 0;
    if (src.len > TOML_SOURCE_MAX) {
        set_error(err, TOML_ERR_TOO_BIG, 0, slice_from_cstr("file too large"));
        return STATUS_ERR_INVALID;
    }
    const char* text = src.len == 0 ? "" : (const char*)src.ptr;
    toml_result_t result = toml_parse(text, i32_from_u64(src.len));
    if (!result.ok) {
        set_library_error(err, result.errmsg);
        toml_free(result);
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = convert(doc, &result.toptab, err);
    toml_free(result);
    if (st == STATUS_ERR_OVERFLOW) {
        set_error(err, TOML_ERR_TOO_BIG, 0, slice_from_cstr("document too large"));
        st = STATUS_ERR_INVALID;
    }
    if (st != STATUS_OK) {
        doc->nodes.len = 0;
        doc->pool.len = 0;
    }
    return st;
}
