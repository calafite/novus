/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-29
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

/**
 * read an entire binary file into a cleared byte buffer.
 *
 * @param path path to the file to read
 * @param out destination byte buffer
 */
static inline void gfx_read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* file = fopen(path, "rb");
    TEST_ASSERT(file != nullptr);
    u8 chunk[4096];
    while (!feof(file) && !ferror(file)) {
        usize read_count = fread(chunk, 1, sizeof(chunk), file);
        if (read_count > 0) {
            TEST_ASSERT(
                byte_buffer_append(out, slice_from_parts(chunk, static_cast(u64, read_count)))
                == STATUS_OK
            );
        }
    }
    TEST_ASSERT(!ferror(file));
    TEST_ASSERT(fclose(file) == 0);
}

/**
 * declare and load the json test grammar and highlights query into a registry.
 *
 * @param registry grammar registry to populate
 * @param scratch temporary arena used while loading the library
 * @param args paths to the compiled module and highlights query
 * @param out receives the declared grammar identifier
 */
static inline void gfx_load_language(
    GrammarRegistry* registry,
    Arena* scratch,
    const GrammarArgs* args,
    GrammarId* out
) {
    TEST_ASSERT(grammar_declare(registry, slice_from_cstr("json"), out) == STATUS_OK);
    GrammarReport rep = { 0 };
    TEST_ASSERT(
        grammar_load_library(registry, *out, scratch, slice_from_cstr(args->module_path), &rep)
        == STATUS_OK
    );
    ByteBuffer* source = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &source) == STATUS_OK);
    gfx_read_file(args->highlights_path, source);
    TEST_ASSERT(
        grammar_load_highlights(registry, *out, byte_buffer_slice(source), &rep) == STATUS_OK
    );
    TEST_ASSERT(rep.ignored_patterns == 0);
    byte_buffer_destroy(source);
}

/**
 * initialize a grammar test fixture with the json grammar and initial text.
 *
 * @param fx fixture to initialize
 * @param args paths to the compiled grammar module and highlights query
 * @param text initial null-terminated buffer content
 */
static inline void gfx_init(GFx* fx, const GrammarArgs* args, const char* text) {
    *fx = (GFx){ 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx->scratch) == STATUS_OK);
    TEST_ASSERT(buffer_create_empty(test_allocator(), &fx->buf) == STATUS_OK);
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = src }, nullptr) == STATUS_OK
        );
    }
    TEST_ASSERT(grammar_registry_create(test_allocator(), &fx->reg) == STATUS_OK);
    gfx_load_language(fx->reg, fx->scratch, args, &fx->lang);
    TEST_ASSERT(grammar_parse_create(test_allocator(), &fx->parse) == STATUS_OK);
    TEST_ASSERT(grammar_parse_attach(fx->parse, fx->reg, fx->lang) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fx->steps) == STATUS_OK);
}

/**
 * destroy resources owned by a grammar test fixture.
 *
 * @param fx fixture to tear down
 */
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

/**
 * advance the incremental parser until no pending parse work remains.
 *
 * @param fx fixture to finish parsing
 */
static inline void gfx_finish(GFx* fx) {
    while (grammar_parse_has_work(fx->parse)) {
        TEST_ASSERT(grammar_parse_advance(fx->parse, fx->buf, 0) == STATUS_OK);
    }
}

typedef struct {
    u64 pos;
    u64 del;
    ByteSlice ins;
} GEdit;

/**
 * apply a batch of edits as one undo transaction and notify the parser.
 *
 * @param fx fixture to edit
 * @param edits array of replacement edits
 * @param count number of entries in edits
 */
static inline void gfx_edit(GFx* fx, const GEdit* edits, u64 count) {
    TEST_ASSERT(buffer_begin_edit(fx->buf, slice_empty()) == STATUS_OK);
    for (u64 i = 0; i < count; i += 1U) {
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

/**
 * apply a single replacement edit and notify the incremental parser.
 *
 * @param fx fixture to edit
 * @param offset starting byte offset in the buffer
 * @param del number of bytes to delete
 * @param ins null-terminated replacement text
 */
static inline void gfx_edit_one(GFx* fx, u64 offset, u64 del, const char* ins) {
    GEdit edit = { .pos = offset, .del = del, .ins = slice_from_cstr(ins) };
    gfx_edit(fx, &edit, 1);
}

/**
 * undo or redo one buffer transaction and notify the incremental parser.
 *
 * @param fx fixture to step
 * @param redo true to redo, false to undo
 * @return true when history moved, false when at the end of history
 */
static inline bool gfx_history(GFx* fx, bool redo) {
    ExecStatus st = STATUS_OK;
    if (redo) {
        st = buffer_redo(fx->buf, fx->steps);
    } else {
        st = buffer_undo(fx->buf, fx->steps);
    }
    if (st == STATUS_ERR_NOT_FOUND) {
        return false;
    }
    TEST_ASSERT(st == STATUS_OK);
    TEST_ASSERT(
        grammar_parse_on_undo(
            fx->parse, fx->buf, reinterpret_cast(const UndoStep*, byte_buffer_data(fx->steps)),
            byte_buffer_length(fx->steps) / static_cast(u64, sizeof(UndoStep))
        )
        == STATUS_OK
    );
    return true;
}

/**
 * read the entire fixture buffer into a contiguous byte buffer.
 *
 * @param fx fixture supplying the buffer
 * @param out destination byte buffer
 */
static inline void gfx_flat(const GFx* fx, ByteBuffer* out) {
    u64 total = buffer_total_bytes(fx->buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(fx->buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * perform a fresh non-incremental tree-sitter parse over a flat byte buffer.
 *
 * @param fx fixture supplying the loaded grammar language
 * @param text flat document bytes to parse
 * @return newly allocated tree-sitter parse tree
 */
static inline TSTree* gfx_parse_flat(const GFx* fx, const ByteBuffer* text) {
    TSParser* parser = ts_parser_new();
    TEST_ASSERT(parser != nullptr);
    TEST_ASSERT(ts_parser_set_language(parser, grammar_lang(fx->reg, fx->lang)->language));
    TSTree* tree = ts_parser_parse_string(
        parser, nullptr, reinterpret_cast(const char*, byte_buffer_data(text)),
        static_cast(u32, byte_buffer_length(text))
    );
    TEST_ASSERT(tree != nullptr);
    ts_parser_delete(parser);
    return tree;
}

/**
 * compare two tree-sitter nodes for identical symbol, span, points, and flags.
 *
 * @param left first node
 * @param right second node
 * @return true when all node properties match
 */
static inline bool gfx_node_eq(TSNode left, TSNode right) {
    return ts_node_symbol(left) == ts_node_symbol(right)
           && ts_node_start_byte(left) == ts_node_start_byte(right)
           && ts_node_end_byte(left) == ts_node_end_byte(right)
           && ts_node_start_point(left).row == ts_node_start_point(right).row
           && ts_node_start_point(left).column == ts_node_start_point(right).column
           && ts_node_end_point(left).row == ts_node_end_point(right).row
           && ts_node_end_point(left).column == ts_node_end_point(right).column
           && ts_node_is_named(left) == ts_node_is_named(right)
           && ts_node_has_error(left) == ts_node_has_error(right);
}

/**
 * walk two parse trees in lockstep and verify every node matches.
 *
 * @param left first parse tree
 * @param right second parse tree
 * @return true when both trees have identical structure and node metadata
 */
static inline bool gfx_same_nodes(const TSTree* left, const TSTree* right) {
    TSTreeCursor cur_left = ts_tree_cursor_new(ts_tree_root_node(left));
    TSTreeCursor cur_right = ts_tree_cursor_new(ts_tree_root_node(right));
    bool same = true;
    bool walking = true;
    while (same && walking) {
        same = gfx_node_eq(
            ts_tree_cursor_current_node(&cur_left), ts_tree_cursor_current_node(&cur_right)
        );
        bool down_left = ts_tree_cursor_goto_first_child(&cur_left);
        bool down_right = ts_tree_cursor_goto_first_child(&cur_right);
        same = same && down_left == down_right;
        bool moved = down_left && down_right;
        while (same && walking) {
            if (moved) {
                break;
            }
            bool next_left = ts_tree_cursor_goto_next_sibling(&cur_left);
            bool next_right = ts_tree_cursor_goto_next_sibling(&cur_right);
            same = next_left == next_right;
            moved = next_left && next_right;
            if (same && !moved) {
                bool up_left = ts_tree_cursor_goto_parent(&cur_left);
                bool up_right = ts_tree_cursor_goto_parent(&cur_right);
                same = up_left == up_right;
                walking = up_left && up_right;
            }
        }
    }
    ts_tree_cursor_delete(&cur_left);
    ts_tree_cursor_delete(&cur_right);
    return same;
}

/**
 * assert that the parser's line-start mirror matches the buffer line table.
 *
 * @param fx fixture whose parser mirror is checked
 */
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

typedef enum : u8 {
    TREE_CHECK_STRICT = 0,
    TREE_CHECK_VALID,
    TREE_CHECK_LENIENT,
} TreeCheck;

/**
 * compare the incremental tree against a fresh parse according to mode.
 *
 * @param fx fixture to verify
 * @param mode strict requires exact match, valid also forbids errors, lenient checks clean parses
 * @return true when the fresh parse contains no syntax errors
 */
static inline bool gfx_check_tree(GFx* fx, TreeCheck mode) {
    gfx_finish(fx);
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    gfx_flat(fx, text);
    TSTree* fresh = gfx_parse_flat(fx, text);
    TEST_ASSERT(fx->parse->tree != nullptr);
    TSNode fresh_root = ts_tree_root_node(fresh);
    TSNode inc_root = ts_tree_root_node(fx->parse->tree);
    bool clean = !ts_node_has_error(fresh_root);
    if (mode == TREE_CHECK_VALID) {
        if (!clean) {
            fprintf(
                stderr, "INVALID TEXT:\n%.*s\n", static_cast(i32, byte_buffer_length(text)),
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

/**
 * assert that the incremental tree matches a fresh parse node for node.
 *
 * @param fx fixture to verify
 */
static inline void gfx_check_equals_fresh(GFx* fx) {
    static_cast(void, gfx_check_tree(fx, TREE_CHECK_STRICT));
}

/**
 * compute the row and byte column for a byte offset inside flat text.
 *
 * @param text flat document bytes
 * @param byte target byte offset
 * @return tree-sitter row and column point
 */
static inline TSPoint gfx_point_in(const ByteBuffer* text, u64 byte) {
    const u8* data = byte_buffer_data(text);
    u32 row = 0;
    u64 line_start = 0;
    for (u64 i = 0; i < byte; i += 1U) {
        if (data[i] == '\n') {
            row += 1U;
            line_start = i + 1U;
        }
    }
    return (TSPoint){ .row = row, .column = static_cast(u32, byte - line_start) };
}

/**
 * compare two tree-sitter points for equality.
 *
 * @param left first point
 * @param right second point
 * @return true when row and column both match
 */
static inline bool gfx_point_is(TSPoint left, TSPoint right) {
    return left.row == right.row && left.column == right.column;
}

/**
 * assert that untouched nodes after an edit carry accurate byte ranges and points.
 *
 * @param fx fixture whose edited tree is checked
 */
static inline void gfx_check_edited_points(GFx* fx) {
    if (fx->parse->tree == nullptr) {
        return;
    }
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    gfx_flat(fx, text);
    u64 text_len = byte_buffer_length(text);
    TSTreeCursor cur = ts_tree_cursor_new(ts_tree_root_node(fx->parse->tree));
    bool walking = true;
    while (walking) {
        TSNode node = ts_tree_cursor_current_node(&cur);
        if (!ts_node_has_changes(node)) {
            u64 start = ts_node_start_byte(node);
            u64 end = ts_node_end_byte(node);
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
