/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-29
 */
#include "../unit/grammar_test_util.h"
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"

#include <stdio.h>

constexpr u32 VALID_SEEDS = 6;
constexpr u32 GARBAGE_SEEDS = 4;
constexpr u32 ITEMS_MAX = 128;
constexpr u32 FUZZ_OPS = 400;
constexpr u32 FULL_CHECK_EVERY = 7;
constexpr u64 TEXT_SOFT_CAP = 20000;

static const char* const SNIPPETS[] = {
    "{",
    "}",
    "[",
    "]",
    ",",
    ":",
    "\"k\"",
    "\"Abc\"",
    "\"yes\"",
    "\"special\"",
    "\"fn\"",
    "12",
    "-3.5e2",
    "true",
    "null",
    "/* c */",
    "/*",
    "*/",
    "// line\n",
    "\n",
    "\n",
    "\n\n",
    " ",
    "\"open",
    "\\n",
    "\"a\\nb\"",
    "\xC3\xA9",
    "\xE2\x82\xAC",
    "\xF0\x9F\x98\x80",
    "\xFF",
    "\t",
    "\r\n",
};

constexpr u32 SNIPPET_COUNT = static_cast(u32, sizeof(SNIPPETS) / sizeof(SNIPPETS[0]));

typedef struct {
    u64 state;
} Rng;

/**
 * advance an xorshift64 PRNG state and return the next pseudo-random word.
 *
 * @param rng non-null generator state
 * @return next 64-bit pseudo-random value
 */
static u64 rng_next(Rng* rng) {
    rng->state ^= rng->state << 13;
    rng->state ^= rng->state >> 7;
    rng->state ^= rng->state << 17;
    return rng->state;
}

/**
 * sample a pseudo-random integer strictly below bound.
 *
 * @param rng non-null generator state
 * @param bound exclusive upper bound, or zero to return zero
 * @return sampled integer in [0, bound)
 */
static u64 rng_below(Rng* rng, u64 bound) {
    if (bound == 0U) {
        return 0U;
    }
    return (rng_next(rng) >> 11) % bound;
}

/**
 * synthesize a random edit operation against the current grammar fixture buffer.
 *
 * @param rng non-null generator state
 * @param fx grammar fixture supplying the current buffer length
 * @return generated edit descriptor
 */
static GEdit random_edit(Rng* rng, const GFx* fx) {
    u64 total = buffer_total_bytes(fx->buf);
    u64 offset = rng_below(rng, total + 1U);
    u64 del = 0U;
    if (rng_below(rng, 4U) == 0U) {
        del = rng_below(rng, min_u64(total - offset, 12U) + 1U);
    }
    bool insert = total < TEXT_SOFT_CAP;
    if (insert && del != 0U) {
        if (rng_below(rng, 3U) == 0U) {
            insert = false;
        }
    }
    const char* snippet = SNIPPETS[rng_below(rng, SNIPPET_COUNT)];
    ByteSlice ins = slice_empty();
    if (insert) {
        ins = slice_from_cstr(snippet);
    }
    return (GEdit){ .pos = offset, .del = del, .ins = ins };
}

static const char* const ITEMS[] = {
    "1",
    "-3.5e2",
    "\"str\"",
    "\"Abc\"",
    "\"yes\"",
    "\"special\"",
    "\"fn\"",
    "\"x\"",
    "\"\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\"",
    "\"esc\\n\\u00e9\\\"q\"",
    "true",
    "false",
    "null",
    "[1, 2, 3]",
    "{\"k\": \"v\", \"n\": [true, null]}",
    "{\n      \"a\": 1,\n      \"b\": [\n        2\n      ]\n    }",
    "/* c */ 1",
    "/* multi\n    line */ \"x\"",
    "[ /* in */ ]",
    "[]",
    "{}",
    "[[[]]]",
    "{\"a\": {\"b\": {\"c\": null}}}",
    "[\n    1,\n    2\n    ]",
};

constexpr u32 ITEM_COUNT = static_cast(u32, sizeof(ITEMS) / sizeof(ITEMS[0]));

typedef struct {
    u64 line_start;
    u64 value_start;
    u64 comma;
    u64 line_end;
} Item;

typedef struct {
    Item items[ITEMS_MAX];
    u32 count;
    u64 terminator;
} Layout;

typedef struct {
    u64 pos;
    u64 del;
    u64 off;
    u64 len;
} PendingEdit;

/**
 * parse top-level indented JSON array element ranges from the fixture buffer.
 *
 * @param fx grammar fixture supplying the current buffer
 * @param out output layout structure receiving item spans
 */
static void scan_layout(const GFx* fx, Layout* out) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
    gfx_flat(fx, text);
    const u8* data = byte_buffer_data(text);
    u64 length = byte_buffer_length(text);
    out->count = 0U;
    out->terminator = length;
    u64 offset = 0U;
    while (offset < length) {
        u64 end = offset;
        while (end < length && data[end] != '\n') {
            end += 1U;
        }
        u64 next = end;
        if (end < length) {
            next = end + 1U;
        }
        bool head = end - offset >= 3U && data[offset] == ' ';
        if (head) {
            head = data[offset + 1U] == ' ' && data[offset + 2U] != ' ';
        }
        bool indented = end > offset && data[offset] == ' ';
        if (head && out->count < ITEMS_MAX) {
            out->items[out->count] = (Item){ .line_start = offset, .value_start = offset + 2U };
            out->count += 1U;
        } else if (!indented && offset > 0U) {
            out->terminator = offset;
            break;
        }
        if (out->count > 0U) {
            Item* current = &out->items[out->count - 1U];
            current->line_end = next;
            current->comma = end - 1U;
        }
        offset = next;
    }
    byte_buffer_destroy(text);
}

/**
 * construct one valid insert, delete, or replace edit against a scanned array layout.
 *
 * @param rng non-null generator state
 * @param layout current scanned JSON array layout
 * @param kind edit kind: 0 insert, 1 delete, 2 replace
 * @param index target element index within layout
 * @param store byte buffer storing generated replacement text
 * @return pending edit record referencing store
 */
static PendingEdit pending_edit(
    Rng* rng,
    const Layout* layout,
    u32 kind,
    u32 index,
    ByteBuffer* store
) {
    const char* tmpl = ITEMS[rng_below(rng, ITEM_COUNT)];
    PendingEdit edit = { .off = byte_buffer_length(store) };
    if (kind == 0U) {
        if (index < layout->count) {
            edit.pos = layout->items[index].line_start;
        } else {
            edit.pos = layout->terminator;
        }
        TEST_ASSERT(byte_buffer_append(store, SLICE_LIT("  ")) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(store, slice_from_cstr(tmpl)) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(store, SLICE_LIT(",\n")) == STATUS_OK);
    } else if (kind == 1U) {
        edit.pos = layout->items[index].line_start;
        edit.del = layout->items[index].line_end - layout->items[index].line_start;
    } else {
        edit.pos = layout->items[index].value_start;
        edit.del = layout->items[index].comma - layout->items[index].value_start;
        TEST_ASSERT(byte_buffer_append(store, slice_from_cstr(tmpl)) == STATUS_OK);
    }
    edit.len = byte_buffer_length(store) - edit.off;
    return edit;
}

/**
 * sort pending edits in descending byte offset order.
 *
 * @param edits array of pending edits to reorder in place
 * @param count number of elements in edits
 */
static void sort_descending(PendingEdit* edits, u64 count) {
    for (u64 outer = 0U; outer < count; outer += 1U) {
        for (u64 inner = outer + 1U; inner < count; inner += 1U) {
            if (edits[inner].pos > edits[outer].pos) {
                PendingEdit temp = edits[outer];
                edits[outer] = edits[inner];
                edits[inner] = temp;
            }
        }
    }
}

/**
 * choose a valid edit kind and element index respecting layout bounds.
 *
 * @param rng non-null generator state
 * @param layout current scanned JSON array layout
 * @param out_kind output receiving chosen edit kind
 * @return chosen element index
 */
static u32 pick_valid_target(Rng* rng, const Layout* layout, u32* out_kind) {
    u32 kind = static_cast(u32, rng_below(rng, 3U));
    if (layout->count == 0U) {
        kind = 0U;
    } else if (layout->count > 90U && kind == 0U) {
        kind = 1U;
    }
    *out_kind = kind;
    u64 limit = layout->count;
    if (kind == 0U) {
        limit = layout->count + 1U;
    }
    return static_cast(u32, rng_below(rng, limit));
}

/**
 * apply one or more syntactically valid edits to the grammar fixture.
 *
 * @param rng non-null generator state
 * @param fx grammar fixture under test
 */
static void valid_op(Rng* rng, GFx* fx) {
    Layout layout = { 0 };
    scan_layout(fx, &layout);
    ByteBuffer* store = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &store) == STATUS_OK);
    PendingEdit pending[4];
    u32 picked[4];
    u64 made = 0U;
    u64 count = 1U;
    if (rng_below(rng, 3U) == 0U) {
        count = 2U + rng_below(rng, 3U);
    }
    for (u64 index = 0U; index < count; index += 1U) {
        u32 kind = 0U;
        u32 target = pick_valid_target(rng, &layout, &kind);
        bool clash = false;
        for (u64 seen = 0U; seen < made; seen += 1U) {
            clash = clash || picked[seen] == target;
        }
        if (!clash) {
            picked[made] = target;
            pending[made] = pending_edit(rng, &layout, kind, target, store);
            made += 1U;
        }
    }
    sort_descending(pending, made);
    bool ascending = rng_below(rng, 2U) == 0U;
    GEdit edits[4];
    u64 grown = 0U;
    u64 shrunk = 0U;
    const u8* store_data = byte_buffer_data(store);
    for (u64 index = 0U; index < made; index += 1U) {
        u64 slot = index;
        if (ascending) {
            slot = made - 1U - index;
        }
        const PendingEdit* source = &pending[slot];
        u64 offset = source->pos;
        if (ascending) {
            offset = source->pos + grown - shrunk;
        }
        edits[index] = (GEdit){
            .pos = offset,
            .del = source->del,
            .ins = slice_from_parts(store_data + source->off, source->len),
        };
        grown += source->len;
        shrunk += source->del;
    }
    if (made > 0U) {
        gfx_edit(fx, edits, made);
    }
    byte_buffer_destroy(store);
}

/**
 * apply a random arbitrary edit, history step, or incremental parse advance.
 *
 * @param rng non-null generator state
 * @param fx grammar fixture under test
 */
static void garbage_op(Rng* rng, GFx* fx) {
    u64 kind = rng_below(rng, 10U);
    if (kind < 4U) {
        GEdit edit = random_edit(rng, fx);
        gfx_edit(fx, &edit, 1U);
    } else if (kind < 6U) {
        GEdit edits[6];
        u64 count = 2U + rng_below(rng, 5U);
        for (u64 index = 0U; index < count; index += 1U) {
            edits[index] = random_edit(rng, fx);
        }
        u64 total = buffer_total_bytes(fx->buf);
        for (u64 index = 0U; index < count; index += 1U) {
            edits[index].pos = min_u64(edits[index].pos, total);
            edits[index].del = min_u64(edits[index].del, total - edits[index].pos);
        }
        gfx_edit(fx, edits, count);
    } else if (kind < 8U) {
        u64 times = 1U + rng_below(rng, 3U);
        for (u64 index = 0U; index < times; index += 1U) {
            static_cast(void, gfx_history(fx, rng_below(rng, 2U) == 0U));
        }
    } else {
        u64 steps = rng_below(rng, 4U);
        for (u64 index = 0U; index < steps; index += 1U) {
            TEST_ASSERT(grammar_parse_advance(fx->parse, fx->buf, 1U) == STATUS_OK);
        }
    }
}

/**
 * assert that incremental and fresh parses emit identical highlight spans for a byte range.
 *
 * @param fx grammar fixture holding the incremental parse
 * @param other fresh full parse of the same buffer
 * @param top inclusive range start offset
 * @param bound exclusive range end offset
 */
static void spans_equal(GFx* fx, GrammarParse* other, u64 top, u64 bound) {
    GrammarSpanList first = { 0 };
    GrammarSpanList second = { 0 };
    ByteRange range = range_new(byte_offset(top), byte_offset(bound));
    TEST_ASSERT(grammar_parse_collect(fx->parse, fx->reg, fx->buf, range, &first) == STATUS_OK);
    TEST_ASSERT(grammar_parse_collect(other, fx->reg, fx->buf, range, &second) == STATUS_OK);
    TEST_ASSERT(first.count == second.count);
    for (u64 index = 0U; index < first.count; index += 1U) {
        TEST_ASSERT(
            first.spans[index].start == second.spans[index].start
            && first.spans[index].end == second.spans[index].end
            && first.spans[index].kind == second.spans[index].kind
        );
    }
}

/**
 * compare incremental highlight output against a fresh parse when the tree is error-free.
 *
 * @param fx grammar fixture under test
 * @param rng non-null generator state
 */
static void check_spans(GFx* fx, Rng* rng) {
    GrammarParse* other = nullptr;
    TEST_ASSERT(grammar_parse_create(test_allocator(), &other) == STATUS_OK);
    TEST_ASSERT(grammar_parse_attach(other, fx->reg, fx->lang) == STATUS_OK);
    while (grammar_parse_has_work(other)) {
        TEST_ASSERT(grammar_parse_advance(other, fx->buf, 0U) == STATUS_OK);
    }
    if (!ts_node_has_error(ts_tree_root_node(other->tree))) {
        u64 total = buffer_total_bytes(fx->buf);
        spans_equal(fx, other, 0U, total);
        for (u32 index = 0U; index < 4U; index += 1U) {
            u64 top = rng_below(rng, total + 1U);
            u64 bound = top + rng_below(rng, total - top + 1U);
            spans_equal(fx, other, top, bound);
        }
    }
    grammar_parse_destroy(other);
}

/**
 * navigate undo or redo without moving before the base snapshot.
 *
 * @param fx grammar fixture under test
 * @param base earliest undo node allowed for undo traversal
 * @param redo true to redo, false to undo
 * @return true when history navigation succeeded
 */
static bool guarded_history(GFx* fx, UndoId base, bool redo) {
    if (!redo && undo_id_eq(undo_tree_current(buffer_undo_tree(fx->buf)), base)) {
        return false;
    }
    return gfx_history(fx, redo);
}

/**
 * execute a valid edit, guarded history step, or incremental parse advance.
 *
 * @param rng non-null generator state
 * @param fx grammar fixture under test
 * @param base earliest undo node allowed for undo traversal
 */
static void valid_op_or_history(Rng* rng, GFx* fx, UndoId base) {
    u64 kind = rng_below(rng, 10U);
    if (kind < 6U) {
        valid_op(rng, fx);
    } else if (kind < 8U) {
        u64 times = 1U + rng_below(rng, 3U);
        for (u64 index = 0U; index < times; index += 1U) {
            static_cast(void, guarded_history(fx, base, rng_below(rng, 2U) == 0U));
        }
    } else {
        u64 steps = rng_below(rng, 4U);
        for (u64 index = 0U; index < steps; index += 1U) {
            TEST_ASSERT(grammar_parse_advance(fx->parse, fx->buf, 1U) == STATUS_OK);
        }
    }
}

/**
 * run one grammar fuzzing seed in valid or garbage input mode.
 *
 * @param args grammar module and highlights query paths
 * @param seed seed identifier
 * @param valid_mode true to emit valid JSON array edits, false for arbitrary snippets
 */
static void run_seed(const GrammarArgs* args, u64 seed, bool valid_mode) {
    Rng rng = { .state = seed * 0x9E3779B97F4A7C15ULL + 1U };
    GFx fx = { 0 };
    gfx_init(&fx, args, "[\n  1,\n  \"a\",\n  {\"k\": null},\n0\n]\n");
    TreeCheck mode = TREE_CHECK_LENIENT;
    if (valid_mode) {
        mode = TREE_CHECK_VALID;
    }
    UndoId base = UNDO_NULL;
    if (valid_mode) {
        base = undo_tree_current(buffer_undo_tree(fx.buf));
    }
    for (u32 op = 0U; op < FUZZ_OPS; op += 1U) {
        if (valid_mode) {
            valid_op_or_history(&rng, &fx, base);
        } else {
            garbage_op(&rng, &fx);
        }
        if (fx.parse->tree != nullptr) {
            TEST_ASSERT(fx.parse->mirror_valid);
            gfx_check_edited_points(&fx);
        }
        if (op % FULL_CHECK_EVERY == 0U) {
            static_cast(void, gfx_check_tree(&fx, mode));
            check_spans(&fx, &rng);
        }
    }
    static_cast(void, gfx_check_tree(&fx, mode));
    check_spans(&fx, &rng);
    while (guarded_history(&fx, base, false)) {
        if (rng_below(&rng, 8U) == 0U) {
            static_cast(void, gfx_check_tree(&fx, mode));
        }
    }
    static_cast(void, gfx_check_tree(&fx, mode));
    while (gfx_history(&fx, true)) {
        if (rng_below(&rng, 8U) == 0U) {
            static_cast(void, gfx_check_tree(&fx, mode));
        }
    }
    static_cast(void, gfx_check_tree(&fx, mode));
    gfx_destroy(&fx);
}

/**
 * load grammar test arguments and run all valid and garbage fuzz seeds.
 *
 * @param argc argument count
 * @param argv argument vector containing grammar module and highlights query paths
 * @return exit status code
 */
int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: fuzz_grammar <grammar module> <highlights.scm>\n");
        return 2;
    }
    grammar_runtime_init();
    GrammarArgs args = { .module_path = argv[1], .highlights_path = argv[2] };
    for (u32 seed = 1U; seed <= VALID_SEEDS + GARBAGE_SEEDS; seed += 1U) {
        bool valid_mode = seed <= VALID_SEEDS;
        run_seed(&args, seed, valid_mode);
        const char* label = "garbage";
        if (valid_mode) {
            label = "valid";
        }
        fprintf(stdout, "PASS %s seed %u\n", label, seed);
    }
    return 0;
}
