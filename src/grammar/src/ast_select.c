/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "grammar/parse.h"

#include "core/slice.h"
#include "core/types.h"
#include "grammar_internal.h"

#include <assert.h>
#include <tree_sitter/api.h>

typedef struct {
    const char* const* names;
    u64 count;
} NodeTypeTable;

typedef struct {
    GrammarObjKind kind;
    u64 offset;
    bool forward;
    bool found;
    ByteRange best;
} NextSearch;

static const char* const FUNCTION_TYPES[] = {
    "function_definition",
    "function_declaration",
    "function_item",
    "function_expression",
    "arrow_function",
    "method_definition",
    "method_declaration",
    "method",
    "singleton_method",
    "func_literal",
    "closure_expression",
    "constructor_declaration",
    "lambda",
    "function",
};

static const char* const CLASS_TYPES[] = {
    "class_definition",
    "class_declaration",
    "class",
    "module",
    "struct_specifier",
    "struct_item",
    "enum_specifier",
    "enum_item",
    "enum_declaration",
    "union_specifier",
    "trait_item",
    "impl_item",
    "interface_declaration",
    "type_declaration",
    "type_alias_declaration",
    "class_specifier",
    "record_declaration",
};

static const char* const PARAMETER_TYPES[] = {
    "parameter_declaration", "parameter",          "formal_parameter",
    "typed_parameter",       "default_parameter",  "typed_default_parameter",
    "required_parameter",    "optional_parameter", "rest_parameter",
    "variadic_parameter",    "spread_element",     "pair",
};

static const char* const COMMENT_TYPES[] = {
    "comment",
    "line_comment",
    "block_comment",
};

static const char* const BLOCK_TYPES[] = {
    "compound_statement",
    "block",
    "statement_block",
    "object",
    "array",
    "declaration_list",
    "field_declaration_list",
    "class_body",
    "interface_body",
    "match_block",
    "switch_body",
};

/**
 * return the static table of tree-sitter node type names matching kind.
 *
 * @param kind structural object category to resolve
 * @return node type name table for kind
 */
[[nodiscard]] static NodeTypeTable type_table_for(GrammarObjKind kind) {
    switch (kind) {
    case GRAMMAR_OBJ_FUNCTION:
        return (NodeTypeTable){
            .names = FUNCTION_TYPES,
            .count = static_cast(u64, sizeof(FUNCTION_TYPES) / sizeof(FUNCTION_TYPES[0])),
        };
    case GRAMMAR_OBJ_CLASS:
        return (NodeTypeTable){
            .names = CLASS_TYPES,
            .count = static_cast(u64, sizeof(CLASS_TYPES) / sizeof(CLASS_TYPES[0])),
        };
    case GRAMMAR_OBJ_PARAMETER:
        return (NodeTypeTable){
            .names = PARAMETER_TYPES,
            .count = static_cast(u64, sizeof(PARAMETER_TYPES) / sizeof(PARAMETER_TYPES[0])),
        };
    case GRAMMAR_OBJ_COMMENT:
        return (NodeTypeTable){
            .names = COMMENT_TYPES,
            .count = static_cast(u64, sizeof(COMMENT_TYPES) / sizeof(COMMENT_TYPES[0])),
        };
    case GRAMMAR_OBJ_BLOCK:
        return (NodeTypeTable){
            .names = BLOCK_TYPES,
            .count = static_cast(u64, sizeof(BLOCK_TYPES) / sizeof(BLOCK_TYPES[0])),
        };
    }
    return (NodeTypeTable){ .names = nullptr, .count = 0U };
}

/**
 * return the half-open byte range spanned by node.
 *
 * @param node valid tree-sitter syntax node
 * @return byte range from node start byte to end byte
 */
[[nodiscard]] static ByteRange node_range(TSNode node) {
    return range_new(byte_offset(ts_node_start_byte(node)), byte_offset(ts_node_end_byte(node)));
}

/**
 * report whether inner is strictly contained within or larger than outer.
 *
 * @param outer candidate enclosing byte range
 * @param inner candidate inner byte range
 * @return true when outer covers inner and at least one endpoint expands outward
 */
[[nodiscard]] static bool range_strictly_larger(ByteRange outer, ByteRange inner) {
    const bool covers_start = outer.start.raw <= inner.start.raw;
    const bool covers_end = outer.end.raw >= inner.end.raw;
    if (!covers_start || !covers_end) {
        return false;
    }
    return outer.start.raw < inner.start.raw || outer.end.raw > inner.end.raw;
}

/**
 * clamp a byte range to document bounds and ensure start does not exceed end.
 *
 * @param range caller-supplied byte range
 * @param limit exclusive document byte bound
 * @return ordered clamped byte range within zero to limit
 */
[[nodiscard]] static ByteRange clamp_ordered(ByteRange range, ByteOffset limit) {
    ByteRange clamped = range_clamp(range, limit);
    if (clamped.start.raw > clamped.end.raw) {
        clamped.start = clamped.end;
    }
    return clamped;
}

/**
 * report whether node is named and its type name belongs to kind's table.
 *
 * @param node valid tree-sitter syntax node
 * @param kind structural object category to match
 * @return true when node is named and matches kind
 */
[[nodiscard]] static bool is_named_match(TSNode node, GrammarObjKind kind) {
    if (!ts_node_is_named(node)) {
        return false;
    }
    const char* raw_type = ts_node_type(node);
    if (raw_type == nullptr) {
        return false;
    }
    const ByteSlice node_type = slice_from_cstr(raw_type);
    const NodeTypeTable table = type_table_for(kind);
    for (u64 index = 0U; index < table.count; index += 1U) {
        if (slice_eq(node_type, slice_from_cstr(table.names[index]))) {
            return true;
        }
    }
    return false;
}

/**
 * report whether two delimiter token type strings form a matching bracket pair.
 *
 * @param open_type tree-sitter token type for the opening child
 * @param close_type tree-sitter token type for the closing child
 * @return true for brace, parenthesis, or bracket pairs
 */
[[nodiscard]] static bool is_delim_pair(const char* open_type, const char* close_type) {
    if (open_type == nullptr || close_type == nullptr) {
        return false;
    }
    const ByteSlice open = slice_from_cstr(open_type);
    const ByteSlice close = slice_from_cstr(close_type);
    if (slice_eq(open, SLICE_LIT("{"))) {
        return slice_eq(close, SLICE_LIT("}"));
    }
    if (slice_eq(open, SLICE_LIT("("))) {
        return slice_eq(close, SLICE_LIT(")"));
    }
    if (slice_eq(open, SLICE_LIT("["))) {
        return slice_eq(close, SLICE_LIT("]"));
    }
    return false;
}

/**
 * strip matching outer delimiter child tokens from node when present.
 *
 * @param node valid tree-sitter syntax node
 * @return interior range between outer delimiters, or the full node range
 */
[[nodiscard]] static ByteRange strip_delims(TSNode node) {
    const u32 count = ts_node_child_count(node);
    if (count >= 2U) {
        TSNode first = ts_node_child(node, 0U);
        TSNode last = ts_node_child(node, count - 1U);
        if (is_delim_pair(ts_node_type(first), ts_node_type(last))) {
            u64 start = ts_node_end_byte(first);
            u64 end = ts_node_start_byte(last);
            if (end < start) {
                end = start;
            }
            return range_new(byte_offset(start), byte_offset(end));
        }
    }
    return node_range(node);
}

/**
 * compute the inner byte range for a matched text-object node.
 *
 * @param node matched tree-sitter syntax node
 * @return stripped body range, delimiter-stripped node range, value field range, or full range
 */
[[nodiscard]] static ByteRange inner_range(TSNode node) {
    TSNode body = ts_node_child_by_field_name(node, "body", 4U);
    if (!ts_node_is_null(body)) {
        return strip_delims(body);
    }
    const u32 count = ts_node_child_count(node);
    if (count >= 2U) {
        TSNode first = ts_node_child(node, 0U);
        TSNode last = ts_node_child(node, count - 1U);
        if (is_delim_pair(ts_node_type(first), ts_node_type(last))) {
            return strip_delims(node);
        }
    }
    TSNode value = ts_node_child_by_field_name(node, "value", 5U);
    if (!ts_node_is_null(value)) {
        return node_range(value);
    }
    return node_range(node);
}

/**
 * inspect one node during iterative cursor traversal and report whether to descend.
 *
 * @param state search state tracking direction, offset, and best match
 * @param node current tree-sitter node visited in pre-order
 * @return true when descendants of node may yield a better match
 */
[[nodiscard]] static bool visit_next_node(NextSearch* state, TSNode node) {
    const u64 start = ts_node_start_byte(node);
    const u64 end = ts_node_end_byte(node);
    if (state->forward) {
        if (end <= state->offset) {
            return false;
        }
        if (state->found && start >= state->best.start.raw) {
            return false;
        }
        if (start > state->offset && is_named_match(node, state->kind)) {
            state->best = range_new(byte_offset(start), byte_offset(end));
            state->found = true;
            return false;
        }
        return true;
    }
    if (start >= state->offset) {
        return false;
    }
    const bool is_better = !state->found || start > state->best.start.raw;
    if (is_better && is_named_match(node, state->kind)) {
        state->best = range_new(byte_offset(start), byte_offset(end));
        state->found = true;
    }
    return true;
}

/**
 * find the smallest named AST node strictly larger than range.
 *
 * @param parse non-null parse handle
 * @param range byte range to expand
 * @param out_range non-null output receiving the enclosing range, zeroed on false
 * @return true when a strictly larger named enclosing node was found
 */
[[nodiscard]] bool grammar_parse_node_enclosing(
    const GrammarParse* parse,
    ByteRange range,
    ByteRange* out_range
) {
    assert(parse != nullptr);
    assert(out_range != nullptr);

    *out_range = (ByteRange){ 0 };
    if (parse->tree == nullptr) {
        return false;
    }
    TSNode root = ts_tree_root_node(parse->tree);
    const ByteRange clamped = clamp_ordered(range, node_range(root).end);
    const u32 start = narrow_u32(min_u64(clamped.start.raw, GPARSE_MAX_BYTES));
    const u32 end = narrow_u32(min_u64(clamped.end.raw, GPARSE_MAX_BYTES));
    TSNode node = ts_node_named_descendant_for_byte_range(root, start, end);
    while (!ts_node_is_null(node)) {
        const ByteRange nr = node_range(node);
        if (ts_node_is_named(node) && range_strictly_larger(nr, clamped)) {
            *out_range = nr;
            return true;
        }
        node = ts_node_parent(node);
    }
    return false;
}

/**
 * find the first named child node strictly inside range.
 *
 * @param parse non-null parse handle
 * @param range byte range to shrink
 * @param out_range non-null output receiving the child range, zeroed on false
 * @return true when a strictly smaller named child node was found
 */
[[nodiscard]] bool grammar_parse_node_child(
    const GrammarParse* parse,
    ByteRange range,
    ByteRange* out_range
) {
    assert(parse != nullptr);
    assert(out_range != nullptr);

    *out_range = (ByteRange){ 0 };
    if (parse->tree == nullptr) {
        return false;
    }
    TSNode root = ts_tree_root_node(parse->tree);
    const ByteRange clamped = clamp_ordered(range, node_range(root).end);
    const u32 start = narrow_u32(min_u64(clamped.start.raw, GPARSE_MAX_BYTES));
    const u32 end = narrow_u32(min_u64(clamped.end.raw, GPARSE_MAX_BYTES));
    TSNode node = ts_node_named_descendant_for_byte_range(root, start, end);
    while (!ts_node_is_null(node)) {
        const u32 count = ts_node_named_child_count(node);
        if (count == 0U) {
            return false;
        }
        TSNode first = ts_node_named_child(node, 0U);
        const ByteRange first_range = node_range(first);
        if (range_strictly_larger(clamped, first_range)) {
            *out_range = first_range;
            return true;
        }
        if (byte_range_eq(first_range, clamped)) {
            node = first;
            continue;
        }
        return false;
    }
    return false;
}

/**
 * locate the nearest enclosing AST text object of kind containing offset.
 *
 * @param parse non-null parse handle
 * @param offset byte offset within the parsed document
 * @param kind structural object category to match
 * @param around true for the full node range, false to select the interior range
 * @param out_range non-null output receiving the matched range, zeroed on false
 * @return true when a matching enclosing node was found
 */
[[nodiscard]] bool grammar_parse_textobject(
    const GrammarParse* parse,
    u64 offset,
    GrammarObjKind kind,
    bool around,
    ByteRange* out_range
) {
    assert(parse != nullptr);
    assert(out_range != nullptr);

    *out_range = (ByteRange){ 0 };
    if (parse->tree == nullptr) {
        return false;
    }
    TSNode root = ts_tree_root_node(parse->tree);
    const u64 limit = min_u64(ts_node_end_byte(root), GPARSE_MAX_BYTES);
    const u32 point = narrow_u32(min_u64(offset, limit));
    TSNode node = ts_node_named_descendant_for_byte_range(root, point, point);
    while (!ts_node_is_null(node)) {
        if (is_named_match(node, kind)) {
            if (around) {
                *out_range = node_range(node);
            } else {
                *out_range = inner_range(node);
            }
            return true;
        }
        node = ts_node_parent(node);
    }
    return false;
}

/**
 * find the next or previous named AST node of kind relative to offset.
 *
 * @param parse non-null parse handle
 * @param offset reference byte offset within the parsed document
 * @param kind structural object category to match
 * @param forward true to search strictly after offset, false to search strictly before
 * @param out_range non-null output receiving the matched range, zeroed on false
 * @return true when a matching node was found
 */
[[nodiscard]] bool grammar_parse_next_node(
    const GrammarParse* parse,
    u64 offset,
    GrammarObjKind kind,
    bool forward,
    ByteRange* out_range
) {
    assert(parse != nullptr);
    assert(out_range != nullptr);

    *out_range = range_new(byte_offset(0U), byte_offset(0U));
    if (parse->tree == nullptr) {
        return false;
    }
    TSNode root = ts_tree_root_node(parse->tree);
    NextSearch state = {
        .kind = kind,
        .offset = min_u64(offset, ts_node_end_byte(root)),
        .forward = forward,
        .found = false,
        .best = range_new(byte_offset(0U), byte_offset(0U)),
    };
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    bool visited = false;
    for (;;) {
        if (!visited) {
            const bool descend = visit_next_node(&state, ts_tree_cursor_current_node(&cursor));
            if (descend && ts_tree_cursor_goto_first_child(&cursor)) {
                continue;
            }
        }
        if (ts_tree_cursor_goto_next_sibling(&cursor)) {
            visited = false;
            continue;
        }
        if (!ts_tree_cursor_goto_parent(&cursor)) {
            break;
        }
        visited = true;
    }
    ts_tree_cursor_delete(&cursor);
    if (!state.found) {
        return false;
    }
    *out_range = state.best;
    return true;
}
