/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-28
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

#include <stdint.h>
#include <stdio.h>

constexpr uint32_t VALID_SEEDS = 6;
constexpr uint32_t GARBAGE_SEEDS = 4;
constexpr uint32_t ITEMS_MAX = 128;
constexpr uint32_t FUZZ_OPS = 400;
constexpr uint32_t FULL_CHECK_EVERY = 7;
constexpr uint64_t TEXT_SOFT_CAP = 20000;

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

constexpr uint32_t SNIPPET_COUNT = (uint32_t)(sizeof(SNIPPETS) / sizeof(SNIPPETS[0]));

typedef struct {
    uint64_t state;
} Rng;

static uint64_t rng_next(Rng* rng) {
    rng->state ^= rng->state << 13;
    rng->state ^= rng->state >> 7;
    rng->state ^= rng->state << 17;
    return rng->state;
}

static uint64_t rng_below(Rng* rng, uint64_t bound) {
    return bound == 0 ? 0 : (rng_next(rng) >> 11) % bound;
}

static GEdit random_edit(Rng* rng, const GFx* fx) {
    uint64_t total = buffer_total_bytes(fx->buf);
    uint64_t pos = rng_below(rng, total + 1U);
    uint64_t del = rng_below(rng, 4U) == 0 ? rng_below(rng, min_u64(total - pos, 12U) + 1U) : 0;
    bool insert = total < TEXT_SOFT_CAP && (del == 0 || rng_below(rng, 3U) != 0);
    const char* snippet = SNIPPETS[rng_below(rng, SNIPPET_COUNT)];
    ByteSlice ins = insert ? slice_from_cstr(snippet) : slice_empty();
    return (GEdit){ .pos = pos, .del = del, .ins = ins };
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

constexpr uint32_t ITEM_COUNT = (uint32_t)(sizeof(ITEMS) / sizeof(ITEMS[0]));

typedef struct {
    uint64_t line_start;
    uint64_t value_start;
    uint64_t comma;
    uint64_t line_end;
} Item;

typedef struct {
    Item items[ITEMS_MAX];
    uint32_t count;
    uint64_t terminator;
} Layout;

typedef struct {
    uint64_t pos;
    uint64_t del;
    uint64_t off;
    uint64_t len;
} PendingEdit;

static void scan_layout(const GFx* fx, Layout* out) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    gfx_flat(fx, text);
    const u8* data = byte_buffer_data(text);
    uint64_t len = byte_buffer_length(text);
    out->count = 0;
    out->terminator = len;
    uint64_t pos = 0;
    while (pos < len) {
        uint64_t end = pos;
        while (end < len && data[end] != '\n') {
            end += 1U;
        }
        uint64_t next = end < len ? end + 1U : end;
        bool head =
            end - pos >= 3U && data[pos] == ' ' && data[pos + 1U] == ' ' && data[pos + 2U] != ' ';
        bool indented = end > pos && data[pos] == ' ';
        if (head && out->count < ITEMS_MAX) {
            out->items[out->count] = (Item){ .line_start = pos, .value_start = pos + 2U };
            out->count += 1U;
        } else if (!indented && pos > 0) {
            out->terminator = pos;
            break;
        }
        if (out->count > 0) {
            Item* cur = &out->items[out->count - 1U];
            cur->line_end = next;
            cur->comma = end - 1U;
        }
        pos = next;
    }
    byte_buffer_destroy(text);
}

static PendingEdit pending_edit(
    Rng* rng,
    const Layout* lay,
    uint32_t kind,
    uint32_t idx,
    ByteBuffer* store
) {
    const char* tmpl = ITEMS[rng_below(rng, ITEM_COUNT)];
    PendingEdit edit = { .off = byte_buffer_length(store) };
    if (kind == 0) {
        edit.pos = idx < lay->count ? lay->items[idx].line_start : lay->terminator;
        TEST_ASSERT(byte_buffer_append(store, SLICE_LIT("  ")) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(store, slice_from_cstr(tmpl)) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(store, SLICE_LIT(",\n")) == STATUS_OK);
    } else if (kind == 1) {
        edit.pos = lay->items[idx].line_start;
        edit.del = lay->items[idx].line_end - lay->items[idx].line_start;
    } else {
        edit.pos = lay->items[idx].value_start;
        edit.del = lay->items[idx].comma - lay->items[idx].value_start;
        TEST_ASSERT(byte_buffer_append(store, slice_from_cstr(tmpl)) == STATUS_OK);
    }
    edit.len = byte_buffer_length(store) - edit.off;
    return edit;
}

static void sort_descending(PendingEdit* edits, uint64_t count) {
    for (uint64_t i = 0; i < count; i += 1U) {
        for (uint64_t j = i + 1U; j < count; j += 1U) {
            if (edits[j].pos > edits[i].pos) {
                PendingEdit tmp = edits[i];
                edits[i] = edits[j];
                edits[j] = tmp;
            }
        }
    }
}

static void valid_op(Rng* rng, GFx* fx) {
    Layout lay = { 0 };
    scan_layout(fx, &lay);
    ByteBuffer* store = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &store) == STATUS_OK);
    PendingEdit pending[4];
    uint32_t picked[4];
    uint64_t made = 0;
    uint64_t count = rng_below(rng, 3U) == 0 ? 2U + rng_below(rng, 3U) : 1U;
    for (uint64_t i = 0; i < count; i += 1U) {
        uint32_t kind = (uint32_t)rng_below(rng, 3U);
        if (lay.count == 0 || (lay.count > 90U && kind == 0)) {
            kind = lay.count == 0 ? 0U : 1U;
        }
        uint32_t idx = (uint32_t)rng_below(rng, kind == 0 ? lay.count + 1U : lay.count);
        bool clash = false;
        for (uint64_t j = 0; j < made; j += 1U) {
            clash = clash || picked[j] == idx;
        }
        if (!clash) {
            picked[made] = idx;
            pending[made] = pending_edit(rng, &lay, kind, idx, store);
            made += 1U;
        }
    }
    sort_descending(pending, made);
    bool ascending = rng_below(rng, 2U) == 0;
    GEdit edits[4];
    uint64_t grown = 0;
    uint64_t shrunk = 0;
    const u8* store_data = byte_buffer_data(store);
    for (uint64_t i = 0; i < made; i += 1U) {
        const PendingEdit* src = &pending[ascending ? made - 1U - i : i];
        uint64_t pos = ascending ? src->pos + grown - shrunk : src->pos;
        edits[i] = (GEdit){ .pos = pos,
                            .del = src->del,
                            .ins = slice_from_parts(store_data + src->off, src->len) };
        grown += src->len;
        shrunk += src->del;
    }
    if (made > 0) {
        gfx_edit(fx, edits, made);
    }
    byte_buffer_destroy(store);
}

static void garbage_op(Rng* rng, GFx* fx) {
    uint64_t kind = rng_below(rng, 10U);
    if (kind < 4U) {
        GEdit edit = random_edit(rng, fx);
        gfx_edit(fx, &edit, 1);
    } else if (kind < 6U) {
        GEdit edits[6];
        uint64_t count = 2U + rng_below(rng, 5U);
        for (uint64_t i = 0; i < count; i += 1U) {
            edits[i] = random_edit(rng, fx);
        }
        uint64_t total = buffer_total_bytes(fx->buf);
        for (uint64_t i = 0; i < count; i += 1U) {
            edits[i].pos = min_u64(edits[i].pos, total);
            edits[i].del = min_u64(edits[i].del, total - edits[i].pos);
        }
        gfx_edit(fx, edits, count);
    } else if (kind < 8U) {
        uint64_t times = 1U + rng_below(rng, 3U);
        for (uint64_t i = 0; i < times; i += 1U) {
            (void)gfx_history(fx, rng_below(rng, 2U) == 0);
        }
    } else {
        uint64_t steps = rng_below(rng, 4U);
        for (uint64_t i = 0; i < steps; i += 1U) {
            TEST_ASSERT(grammar_parse_advance(fx->parse, fx->buf, 1) == STATUS_OK);
        }
    }
}

static void spans_equal(GFx* fx, GrammarParse* other, uint64_t top, uint64_t bound) {
    GrammarSpanList a = { 0 };
    GrammarSpanList b = { 0 };
    ByteRange range = range_new(byte_offset(top), byte_offset(bound));
    TEST_ASSERT(grammar_parse_collect(fx->parse, fx->reg, fx->buf, range, &a) == STATUS_OK);
    TEST_ASSERT(grammar_parse_collect(other, fx->reg, fx->buf, range, &b) == STATUS_OK);
    TEST_ASSERT(a.count == b.count);
    for (uint64_t i = 0; i < a.count; i += 1U) {
        TEST_ASSERT(
            a.spans[i].start == b.spans[i].start && a.spans[i].end == b.spans[i].end
            && a.spans[i].kind == b.spans[i].kind
        );
    }
}

static void check_spans(GFx* fx, Rng* rng) {
    GrammarParse* other = nullptr;
    TEST_ASSERT(grammar_parse_create(allocator_heap(), &other) == STATUS_OK);
    TEST_ASSERT(grammar_parse_attach(other, fx->reg, fx->lang) == STATUS_OK);
    while (grammar_parse_has_work(other)) {
        TEST_ASSERT(grammar_parse_advance(other, fx->buf, 0) == STATUS_OK);
    }
    if (!ts_node_has_error(ts_tree_root_node(other->tree))) {
        uint64_t total = buffer_total_bytes(fx->buf);
        spans_equal(fx, other, 0, total);
        for (uint32_t i = 0; i < 4U; i += 1U) {
            uint64_t top = rng_below(rng, total + 1U);
            uint64_t bound = top + rng_below(rng, total - top + 1U);
            spans_equal(fx, other, top, bound);
        }
    }
    grammar_parse_destroy(other);
}

static bool guarded_history(GFx* fx, UndoId base, bool redo) {
    if (!redo && undo_id_eq(undo_tree_current(buffer_undo_tree(fx->buf)), base)) {
        return false;
    }
    return gfx_history(fx, redo);
}

static void valid_op_or_history(Rng* rng, GFx* fx, UndoId base) {
    uint64_t kind = rng_below(rng, 10U);
    if (kind < 6U) {
        valid_op(rng, fx);
    } else if (kind < 8U) {
        uint64_t times = 1U + rng_below(rng, 3U);
        for (uint64_t i = 0; i < times; i += 1U) {
            (void)guarded_history(fx, base, rng_below(rng, 2U) == 0);
        }
    } else {
        uint64_t steps = rng_below(rng, 4U);
        for (uint64_t i = 0; i < steps; i += 1U) {
            TEST_ASSERT(grammar_parse_advance(fx->parse, fx->buf, 1) == STATUS_OK);
        }
    }
}

static void run_seed(const GrammarArgs* args, uint64_t seed, bool valid_mode) {
    Rng rng = { .state = seed * 0x9E3779B97F4A7C15ULL + 1U };
    GFx fx = { 0 };
    gfx_init(&fx, args, "[\n  1,\n  \"a\",\n  {\"k\": null},\n0\n]\n");
    TreeCheck mode = valid_mode ? TREE_CHECK_VALID : TREE_CHECK_LENIENT;
    UndoId base = valid_mode ? undo_tree_current(buffer_undo_tree(fx.buf)) : UNDO_NULL;
    for (uint32_t op = 0; op < FUZZ_OPS; op += 1U) {
        if (valid_mode) {
            valid_op_or_history(&rng, &fx, base);
        } else {
            garbage_op(&rng, &fx);
        }
        if (fx.parse->tree != nullptr) {
            TEST_ASSERT(fx.parse->mirror_valid);
            gfx_check_edited_points(&fx);
        }
        if (op % FULL_CHECK_EVERY == 0) {
            (void)gfx_check_tree(&fx, mode);
            check_spans(&fx, &rng);
        }
    }
    (void)gfx_check_tree(&fx, mode);
    check_spans(&fx, &rng);
    while (guarded_history(&fx, base, false)) {
        if (rng_below(&rng, 8U) == 0) {
            (void)gfx_check_tree(&fx, mode);
        }
    }
    (void)gfx_check_tree(&fx, mode);
    while (gfx_history(&fx, true)) {
        if (rng_below(&rng, 8U) == 0) {
            (void)gfx_check_tree(&fx, mode);
        }
    }
    (void)gfx_check_tree(&fx, mode);
    gfx_destroy(&fx);
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: fuzz_grammar <grammar module> <highlights.scm>\n");
        return 2;
    }
    grammar_runtime_init();
    GrammarArgs args = { .module_path = argv[1], .highlights_path = argv[2] };
    for (uint32_t seed = 1; seed <= VALID_SEEDS + GARBAGE_SEEDS; seed += 1U) {
        bool valid_mode = seed <= VALID_SEEDS;
        run_seed(&args, seed, valid_mode);
        fprintf(stdout, "PASS %s seed %u\n", valid_mode ? "valid" : "garbage", seed);
    }
    return 0;
}
