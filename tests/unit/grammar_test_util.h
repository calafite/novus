/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"
#include "grammar_internal.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <tree_sitter/api.h>

typedef struct {
    const char* module_path;
    const char* highlights_path;
    const char* abi_path;
    const char* alias_path;
} GrammarArgs;

typedef struct {
    Buffer* buf;
    GrammarRegistry* reg;
    GrammarId lang;
    GrammarParse* parse;
    ByteBuffer* steps;
    Arena* scratch;
} GFx;

static inline void gfx_read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* f = fopen(path, "rb");
    TEST_ASSERT(f != nullptr);
    uint8_t chunk[4096];
    while (!feof(f) && !ferror(f)) {
        size_t n = fread(chunk, 1, sizeof(chunk), f);
        if (n > 0) {
            TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, (uint64_t)n)) == STATUS_OK);
        }
    }
    TEST_ASSERT(!ferror(f));
    TEST_ASSERT(fclose(f) == 0);
}

static inline void gfx_load_language(
    GrammarRegistry* reg,
    Arena* scratch,
    const GrammarArgs* args,
    GrammarId* out
) {
    TEST_ASSERT(grammar_declare(reg, slice_from_cstr("json"), out) == STATUS_OK);
    GrammarReport rep = { 0 };
    TEST_ASSERT(
        grammar_load_library(reg, *out, scratch, slice_from_cstr(args->module_path), &rep)
        == STATUS_OK
    );
    ByteBuffer* source = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &source) == STATUS_OK);
    gfx_read_file(args->highlights_path, source);
    TEST_ASSERT(grammar_load_highlights(reg, *out, byte_buffer_slice(source), &rep) == STATUS_OK);
    TEST_ASSERT(rep.ignored_patterns == 0);
    byte_buffer_destroy(source);
}

static inline void gfx_init(GFx* fx, const GrammarArgs* args, const char* text) {
    *fx = (GFx){ 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx->scratch) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &fx->buf) == STATUS_OK);
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = src }, nullptr) == STATUS_OK
        );
    }
    TEST_ASSERT(grammar_registry_create(allocator_heap(), &fx->reg) == STATUS_OK);
    gfx_load_language(fx->reg, fx->scratch, args, &fx->lang);
    TEST_ASSERT(grammar_parse_create(allocator_heap(), &fx->parse) == STATUS_OK);
    TEST_ASSERT(grammar_parse_attach(fx->parse, fx->reg, fx->lang) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &fx->steps) == STATUS_OK);
}

static inline void gfx_destroy(GFx* fx) {
    byte_buffer_destroy(fx->steps);
    fx->steps = nullptr;
    grammar_parse_destroy(fx->parse);
    fx->parse = nullptr;
    buffer_destroy(fx->buf);
    grammar_registry_destroy(fx->reg);
    fx->reg = nullptr;
    arena_destroy(fx->scratch);
    fx->scratch = nullptr;
}

static inline void gfx_finish(GFx* fx) {
    while (grammar_parse_has_work(fx->parse)) {
        TEST_ASSERT(grammar_parse_advance(fx->parse, fx->buf, 0) == STATUS_OK);
    }
}

typedef struct {
    uint64_t pos;
    uint64_t del;
    ByteSlice ins;
} GEdit;

static inline void gfx_edit(GFx* fx, const GEdit* edits, uint64_t count) {
    TEST_ASSERT(buffer_begin_edit(fx->buf, slice_empty()) == STATUS_OK);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(
            buffer_edit_replace(
                fx->buf,
                (BufferReplaceSpec){
                    .offset = edits[i].pos,
                    .delete_length = edits[i].del,
                    .text = edits[i].ins,
                }
            )
                .status
            == STATUS_OK
        );
    }
    UndoId id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(fx->buf, slice_empty(), &id) == STATUS_OK);
    const ChangeSet* changes =
        undo_node_changes(undo_tree_get_const(buffer_undo_tree(fx->buf), id));
    TEST_ASSERT(grammar_parse_on_changes(fx->parse, fx->buf, changes) == STATUS_OK);
}

static inline void gfx_edit_one(GFx* fx, uint64_t pos, uint64_t del, const char* ins) {
    GEdit edit = { .pos = pos, .del = del, .ins = slice_from_cstr(ins) };
    gfx_edit(fx, &edit, 1);
}

static inline bool gfx_history(GFx* fx, bool redo) {
    ExecStatus st = redo ? buffer_redo(fx->buf, fx->steps) : buffer_undo(fx->buf, fx->steps);
    if (st == STATUS_ERR_NOT_FOUND) {
        return false;
    }
    TEST_ASSERT(st == STATUS_OK);
    TEST_ASSERT(
        grammar_parse_on_undo(
            fx->parse, fx->buf, (const UndoStep*)byte_buffer_data(fx->steps),
            byte_buffer_length(fx->steps) / (uint64_t)sizeof(UndoStep)
        )
        == STATUS_OK
    );
    return true;
}

static inline void gfx_flat(const GFx* fx, ByteBuffer* out) {
    uint64_t total = buffer_total_bytes(fx->buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(fx->buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

static inline TSTree* gfx_parse_flat(const GFx* fx, const ByteBuffer* text) {
    TSParser* parser = ts_parser_new();
    TEST_ASSERT(parser != nullptr);
    TEST_ASSERT(ts_parser_set_language(parser, grammar_lang(fx->reg, fx->lang)->language));
    TSTree* tree = ts_parser_parse_string(
        parser, nullptr, reinterpret_cast(const char*, byte_buffer_data(text)),
        static_cast(uint32_t, byte_buffer_length(text))
    );
    TEST_ASSERT(tree != nullptr);
    ts_parser_delete(parser);
    return tree;
}

static inline bool gfx_node_eq(TSNode na, TSNode nb) {
    return ts_node_symbol(na) == ts_node_symbol(nb)
           && ts_node_start_byte(na) == ts_node_start_byte(nb)
           && ts_node_end_byte(na) == ts_node_end_byte(nb)
           && ts_node_start_point(na).row == ts_node_start_point(nb).row
           && ts_node_start_point(na).column == ts_node_start_point(nb).column
           && ts_node_end_point(na).row == ts_node_end_point(nb).row
           && ts_node_end_point(na).column == ts_node_end_point(nb).column
           && ts_node_is_named(na) == ts_node_is_named(nb)
           && ts_node_has_error(na) == ts_node_has_error(nb);
}

static inline bool gfx_same_nodes(const TSTree* a, const TSTree* b) {
    TSTreeCursor ca = ts_tree_cursor_new(ts_tree_root_node(a));
    TSTreeCursor cb = ts_tree_cursor_new(ts_tree_root_node(b));
    bool same = true;
    bool walking = true;
    while (same && walking) {
        same = gfx_node_eq(ts_tree_cursor_current_node(&ca), ts_tree_cursor_current_node(&cb));
        bool down_a = ts_tree_cursor_goto_first_child(&ca);
        bool down_b = ts_tree_cursor_goto_first_child(&cb);
        same = same && down_a == down_b;
        bool moved = down_a && down_b;
        while (same && walking && !moved) {
            bool next_a = ts_tree_cursor_goto_next_sibling(&ca);
            bool next_b = ts_tree_cursor_goto_next_sibling(&cb);
            same = next_a == next_b;
            moved = next_a && next_b;
            if (same && !moved) {
                bool up_a = ts_tree_cursor_goto_parent(&ca);
                bool up_b = ts_tree_cursor_goto_parent(&cb);
                same = up_a == up_b;
                walking = up_a && up_b;
            }
        }
    }
    ts_tree_cursor_delete(&ca);
    ts_tree_cursor_delete(&cb);
    return same;
}

static inline void gfx_check_mirror(const GFx* fx) {
    if (fx->parse->tree == nullptr) {
        return;
    }
    TEST_ASSERT(fx->parse->mirror_valid);
    TEST_ASSERT(fx->parse->text_len == buffer_total_bytes(fx->buf));
    const u64* starts = reinterpret_cast(const u64*, byte_buffer_data(fx->parse->lines));
    u64 count = byte_buffer_length(fx->parse->lines) / static_cast(u64, sizeof(u64));
    TEST_ASSERT(count + 1U == buffer_line_count(fx->buf));
    for (u64 i = 0; i < count; i += 1U) {
        u64 expect = 0;
        TEST_ASSERT(buffer_line_start(fx->buf, i + 1U, &expect) == STATUS_OK);
        TEST_ASSERT(starts[i] == expect);
    }
}

typedef enum : uint8_t {
    TREE_CHECK_STRICT = 0,
    TREE_CHECK_VALID,
    TREE_CHECK_LENIENT,
} TreeCheck;

/*
 * The incremental tree must equal a from-scratch parse of the flat text, node for node.
 * Error recovery is not required to be history independent, so TREE_CHECK_LENIENT only holds
 * a tree to that when the text parses without errors and otherwise checks the root extent;
 * TREE_CHECK_VALID additionally requires the text to be error free.
 */
static inline bool gfx_check_tree(GFx* fx, TreeCheck mode) {
    gfx_finish(fx);
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    gfx_flat(fx, text);
    TSTree* fresh = gfx_parse_flat(fx, text);
    TEST_ASSERT(fx->parse->tree != nullptr);
    TSNode fresh_root = ts_tree_root_node(fresh);
    TSNode inc_root = ts_tree_root_node(fx->parse->tree);
    bool clean = !ts_node_has_error(fresh_root);
    if (mode == TREE_CHECK_VALID) {
        if (!clean) {
            fprintf(
                stderr, "INVALID TEXT:\n%.*s\n", static_cast(int, byte_buffer_length(text)),
                reinterpret_cast(const char*, byte_buffer_data(text))
            );
        }
        TEST_ASSERT(clean);
    }
    TEST_ASSERT(ts_node_end_byte(inc_root) == ts_node_end_byte(fresh_root));
    if (clean || mode == TREE_CHECK_STRICT) {
        char* inc_str = ts_node_string(inc_root);
        char* fresh_str = ts_node_string(fresh_root);
        TEST_ASSERT(strcmp(inc_str, fresh_str) == 0);
        core_free(inc_str);
        core_free(fresh_str);
        TEST_ASSERT(gfx_same_nodes(fx->parse->tree, fresh));
    }
    gfx_check_mirror(fx);
    ts_tree_delete(fresh);
    byte_buffer_destroy(text);
    return clean;
}

static inline void gfx_check_equals_fresh(GFx* fx) {
    (void)gfx_check_tree(fx, TREE_CHECK_STRICT);
}

static inline TSPoint gfx_point_in(const ByteBuffer* text, uint64_t byte) {
    const u8* data = byte_buffer_data(text);
    uint32_t row = 0;
    uint64_t line_start = 0;
    for (uint64_t i = 0; i < byte; i += 1U) {
        if (data[i] == '\n') {
            row += 1U;
            line_start = i + 1U;
        }
    }
    return (TSPoint){ .row = row, .column = (uint32_t)(byte - line_start) };
}

static inline bool gfx_point_is(TSPoint a, TSPoint b) {
    return a.row == b.row && a.column == b.column;
}

/*
 * Between an edit and the re-parse the old tree is what renders, so every node the edits did
 * not touch must already sit at its true byte range and row/column in the edited text.
 */
static inline void gfx_check_edited_points(GFx* fx) {
    if (fx->parse->tree == nullptr) {
        return;
    }
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    gfx_flat(fx, text);
    uint64_t text_len = byte_buffer_length(text);
    TSTreeCursor cur = ts_tree_cursor_new(ts_tree_root_node(fx->parse->tree));
    bool walking = true;
    while (walking) {
        TSNode node = ts_tree_cursor_current_node(&cur);
        if (!ts_node_has_changes(node)) {
            uint64_t start = ts_node_start_byte(node);
            uint64_t end = ts_node_end_byte(node);
            TEST_ASSERT(end <= text_len);
            TEST_ASSERT(gfx_point_is(ts_node_start_point(node), gfx_point_in(text, start)));
            TEST_ASSERT(gfx_point_is(ts_node_end_point(node), gfx_point_in(text, end)));
        }
        bool moved = ts_tree_cursor_goto_first_child(&cur);
        while (!moved && walking) {
            moved = ts_tree_cursor_goto_next_sibling(&cur);
            if (!moved) {
                walking = ts_tree_cursor_goto_parent(&cur);
            }
        }
    }
    ts_tree_cursor_delete(&cur);
    byte_buffer_destroy(text);
}
