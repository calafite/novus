/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#include "grammar/highlight.h"

#include "buffer/buffer.h"
#include "buffer/piece_tree.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "regex/regex.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"

#include <assert.h>
#include <stdint.h>
#include <tree_sitter/api.h>

typedef struct {
    const char* name;
    TokenKind kind;
    bool active;
} CaptureName;

static const CaptureName CAPTURE_NAMES[] = {
    { "comment", TOKEN_COMMENT, true },
    { "string", TOKEN_STRING, true },
    { "character", TOKEN_STRING, true },
    { "number", TOKEN_NUMBER, true },
    { "float", TOKEN_NUMBER, true },
    { "constant", TOKEN_CONSTANT, true },
    { "constant.numeric", TOKEN_NUMBER, true },
    { "boolean", TOKEN_CONSTANT, true },
    { "keyword", TOKEN_KEYWORD, true },
    { "conditional", TOKEN_KEYWORD, true },
    { "repeat", TOKEN_KEYWORD, true },
    { "include", TOKEN_KEYWORD, true },
    { "exception", TOKEN_KEYWORD, true },
    { "storage", TOKEN_KEYWORD, true },
    { "define", TOKEN_KEYWORD, true },
    { "preproc", TOKEN_KEYWORD, true },
    { "tag", TOKEN_KEYWORD, true },
    { "type", TOKEN_TYPE, true },
    { "constructor", TOKEN_TYPE, true },
    { "namespace", TOKEN_TYPE, true },
    { "module", TOKEN_TYPE, true },
    { "function", TOKEN_FUNCTION, true },
    { "method", TOKEN_FUNCTION, true },
    { "macro", TOKEN_FUNCTION, true },
    { "variable", TOKEN_VARIABLE, true },
    { "parameter", TOKEN_VARIABLE, true },
    { "property", TOKEN_PROPERTY, true },
    { "field", TOKEN_PROPERTY, true },
    { "attribute", TOKEN_PROPERTY, true },
    { "label", TOKEN_CONSTANT, true },
    { "operator", TOKEN_OPERATOR, true },
    { "punctuation", TOKEN_PLAIN, false },
    { "markup.heading", TOKEN_HEADING, true },
    { "markup.italic", TOKEN_EMPHASIS, true },
    { "markup.bold", TOKEN_STRONG, true },
    { "markup.link", TOKEN_LINK, true },
    { "markup.raw", TOKEN_CODE, true },
    { "diff.plus", TOKEN_DIFF_ADD, true },
    { "diff.minus", TOKEN_DIFF_DEL, true },
    { "diff.delta", TOKEN_DIFF_HUNK, true },
    { "none", TOKEN_PLAIN, true },
};

constexpr uint32_t CAPTURE_NAME_COUNT =
    (uint32_t)(sizeof(CAPTURE_NAMES) / sizeof(CAPTURE_NAMES[0]));

constexpr uint64_t RANK_CAPTURE_BITS = 6;

typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t rank;
    TokenKind kind;
} Interval;

static_assert(sizeof(Interval) == 32);

CaptureMap ghl_capture_map(ByteSlice name) {
    CaptureMap none = { .kind = TOKEN_PLAIN, .active = false };
    if (name.len == 0 || name.ptr[0] == '_') {
        return none;
    }
    uint64_t len = name.len;
    for (;;) {
        ByteSlice head = slice_take(name, len);
        for (uint32_t i = 0; i < CAPTURE_NAME_COUNT; i += 1U) {
            if (slice_eq(head, slice_from_cstr(CAPTURE_NAMES[i].name))) {
                return (CaptureMap){ .kind = CAPTURE_NAMES[i].kind,
                                     .active = CAPTURE_NAMES[i].active };
            }
        }
        uint64_t dot = len;
        while (dot > 0 && name.ptr[dot - 1U] != '.') {
            dot -= 1U;
        }
        if (dot <= 1U) {
            return none;
        }
        len = dot - 1U;
    }
}

void ghl_scratch_init(GhlScratch* sc) {
    assert(sc != nullptr);
    heap_buf_init(&sc->intervals);
    heap_buf_init(&sc->heap);
    heap_buf_init(&sc->text_a);
    heap_buf_init(&sc->text_b);
    heap_buf_init(&sc->out);
}

void ghl_scratch_destroy(GhlScratch* sc) {
    assert(sc != nullptr);
    heap_buf_destroy(&sc->intervals);
    heap_buf_destroy(&sc->heap);
    heap_buf_destroy(&sc->text_a);
    heap_buf_destroy(&sc->text_b);
    heap_buf_destroy(&sc->out);
}

typedef struct {
    GhlScratch* sc;
    const GrammarQuery* hl;
    const Buffer* buf;
    uint64_t top;
    uint64_t bound;
} Ctx;

static ExecStatus read_text(const Ctx* c, HeapBuf* dst, uint64_t start, uint64_t end) {
    ExecStatus st = heap_buf_resize(dst, end - start);
    if (st != STATUS_OK) {
        return st;
    }
    return buffer_read(c->buf, start, end - start, dst->data);
}

static const StrRef* str_at(const Ctx* c, uint32_t index) {
    return &((const StrRef*)c->hl->strs.data)[index];
}

static ByteSlice str_slice(const Ctx* c, uint32_t index) {
    const StrRef* ref = str_at(c, index);
    return slice_from_parts(c->hl->pool.data + ref->off, ref->len);
}

static ExecStatus node_equals(const Ctx* c, TSNode node, ByteSlice text, bool* out) {
    uint64_t start = ts_node_start_byte(node);
    uint64_t len = ts_node_end_byte(node) - start;
    *out = false;
    if (len != text.len) {
        return STATUS_OK;
    }
    if (len == 0) {
        *out = true;
        return STATUS_OK;
    }
    if (len > GHL_TEXT_MAX) {
        return STATUS_OK;
    }
    ExecStatus st = read_text(c, &c->sc->text_a, start, start + len);
    if (st != STATUS_OK) {
        return st;
    }
    *out = slice_eq(slice_from_parts(c->sc->text_a.data, len), text);
    return STATUS_OK;
}

static ExecStatus nodes_equal(const Ctx* c, TSNode a, TSNode b, bool* out) {
    uint64_t a_start = ts_node_start_byte(a);
    uint64_t b_start = ts_node_start_byte(b);
    uint64_t len = ts_node_end_byte(a) - a_start;
    *out = false;
    if (len != ts_node_end_byte(b) - b_start || len > GHL_TEXT_MAX) {
        return STATUS_OK;
    }
    if (len == 0) {
        *out = true;
        return STATUS_OK;
    }
    ExecStatus st = read_text(c, &c->sc->text_a, a_start, a_start + len);
    if (st != STATUS_OK) {
        return st;
    }
    st = read_text(c, &c->sc->text_b, b_start, b_start + len);
    if (st != STATUS_OK) {
        return st;
    }
    *out = slice_eq(
        slice_from_parts(c->sc->text_a.data, len), slice_from_parts(c->sc->text_b.data, len)
    );
    return STATUS_OK;
}

static ExecStatus regex_holds(const Ctx* c, const PredRec* rec, TSNode node, bool* out) {
    uint64_t start = ts_node_start_byte(node);
    uint64_t end = ts_node_end_byte(node);
    const Regex* re = ((const Regex* const*)c->hl->regexes.data)[rec->rhs_first];
    TextSource text = buffer_text_source(c->buf);
    RegexMatch found = { 0 };
    bool tail_only = rec->anchor_end && !rec->anchor_start;
    ExecStatus st = tail_only
                        ? regex_find_prev(
                              allocator_heap(), re, text,
                              (RegexRangeSpec){ .from_offset = end, .bound_offset = start }, &found
                          )
                        : regex_find_next(
                              allocator_heap(), re, text,
                              (RegexRangeSpec){ .from_offset = start, .bound_offset = end }, &found
                          );
    *out = false;
    if (st == STATUS_ERR_NOT_FOUND) {
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    RegexSpan whole = found.group[0];
    *out = (!rec->anchor_start || whole.start == start) && (!rec->anchor_end || whole.end == end);
    return STATUS_OK;
}

static ExecStatus node_holds(const Ctx* c, const PredRec* rec, TSNode node, bool* out) {
    bool hit = false;
    ExecStatus st = STATUS_OK;
    switch (rec->kind) {
    case PRED_EQ:
    case PRED_NOT_EQ:
        st = node_equals(c, node, str_slice(c, rec->rhs_first), &hit);
        break;
    case PRED_MATCH:
    case PRED_NOT_MATCH:
        st = regex_holds(c, rec, node, &hit);
        break;
    case PRED_ANY_OF:
    case PRED_NOT_ANY_OF:
        for (uint32_t i = 0; i < rec->rhs_count && !hit && st == STATUS_OK; i += 1U) {
            st = node_equals(c, node, str_slice(c, rec->rhs_first + i), &hit);
        }
        break;
    }
    bool negated =
        rec->kind == PRED_NOT_EQ || rec->kind == PRED_NOT_MATCH || rec->kind == PRED_NOT_ANY_OF;
    *out = hit != negated;
    return st;
}

static bool first_capture(const TSQueryMatch* match, uint32_t id, TSNode* out) {
    for (uint16_t i = 0; i < match->capture_count; i += 1U) {
        if (match->captures[i].index == id) {
            *out = match->captures[i].node;
            return true;
        }
    }
    return false;
}

static ExecStatus pred_holds(
    const Ctx* c,
    const PredRec* rec,
    const TSQueryMatch* match,
    bool* out
) {
    *out = true;
    if (rec->rhs_capture != GRAMMAR_NONE_INDEX) {
        TSNode left = { 0 };
        TSNode right = { 0 };
        if (!first_capture(match, rec->capture, &left)
            || !first_capture(match, rec->rhs_capture, &right)) {
            return STATUS_OK;
        }
        bool same = false;
        ExecStatus st = nodes_equal(c, left, right, &same);
        *out = same != (rec->kind == PRED_NOT_EQ);
        return st;
    }
    for (uint16_t i = 0; i < match->capture_count; i += 1U) {
        if (match->captures[i].index != rec->capture) {
            continue;
        }
        bool ok = false;
        ExecStatus st = node_holds(c, rec, match->captures[i].node, &ok);
        if (st != STATUS_OK || !ok) {
            *out = false;
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus match_passes(const Ctx* c, const TSQueryMatch* match, bool* out) {
    const PatternPreds* pattern =
        &((const PatternPreds*)c->hl->patterns.data)[match->pattern_index];
    *out = false;
    if (pattern->disabled) {
        return STATUS_OK;
    }
    const PredRec* recs = (const PredRec*)c->hl->preds.data;
    for (uint32_t i = 0; i < pattern->count; i += 1U) {
        bool ok = false;
        ExecStatus st = pred_holds(c, &recs[pattern->first + i], match, &ok);
        if (st != STATUS_OK || !ok) {
            return st;
        }
    }
    *out = true;
    return STATUS_OK;
}

static ExecStatus push_interval(
    Ctx* c,
    TSNode node,
    uint32_t pattern,
    uint16_t order,
    CaptureMap map
) {
    uint64_t start = max_u64(ts_node_start_byte(node), c->top);
    uint64_t end = min_u64(ts_node_end_byte(node), c->bound);
    if (start >= end) {
        return STATUS_OK;
    }
    start =
        piece_tree_snap_codepoint_floor(buffer_pieces(c->buf), buffer_active_root(c->buf), start);
    end = piece_tree_snap_codepoint_ceil(buffer_pieces(c->buf), buffer_active_root(c->buf), end);
    Interval iv = {
        .start = start,
        .end = end,
        .rank = ((uint64_t)pattern << RANK_CAPTURE_BITS)
                | min_u64(order, (1ULL << RANK_CAPTURE_BITS) - 1U),
        .kind = map.kind,
    };
    return heap_buf_append(&c->sc->intervals, &iv, sizeof(iv));
}

static uint64_t interval_count(const GhlScratch* sc) {
    return sc->intervals.len / (uint64_t)sizeof(Interval);
}

static ExecStatus gather(Ctx* c, TSQueryCursor* cursor) {
    TSQueryMatch match = { 0 };
    while (interval_count(c->sc) < GHL_INTERVAL_MAX && ts_query_cursor_next_match(cursor, &match)) {
        bool ok = false;
        ExecStatus st = match_passes(c, &match, &ok);
        if (st != STATUS_OK) {
            return st;
        }
        if (!ok) {
            continue;
        }
        const CaptureMap* maps = (const CaptureMap*)c->hl->captures.data;
        for (uint16_t i = 0; i < match.capture_count; i += 1U) {
            CaptureMap map = maps[match.captures[i].index];
            if (!map.active) {
                continue;
            }
            st = push_interval(c, match.captures[i].node, match.pattern_index, i, map);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static bool interval_before(const Interval* a, const Interval* b) {
    return a->start != b->start ? a->start < b->start : a->rank < b->rank;
}

static void sift_intervals(Interval* items, uint64_t root, uint64_t end) {
    for (;;) {
        uint64_t child = root * 2U + 1U;
        if (child >= end) {
            return;
        }
        if (child + 1U < end && interval_before(&items[child], &items[child + 1U])) {
            child += 1U;
        }
        if (!interval_before(&items[root], &items[child])) {
            return;
        }
        Interval tmp = items[root];
        items[root] = items[child];
        items[child] = tmp;
        root = child;
    }
}

static void sort_intervals(Interval* items, uint64_t count) {
    for (uint64_t i = count / 2U; i > 0; i -= 1U) {
        sift_intervals(items, i - 1U, count);
    }
    for (uint64_t end = count; end > 1U; end -= 1U) {
        Interval tmp = items[0];
        items[0] = items[end - 1U];
        items[end - 1U] = tmp;
        sift_intervals(items, 0, end - 1U);
    }
}

static uint32_t* heap_items(GhlScratch* sc) {
    return (uint32_t*)sc->heap.data;
}

static void heap_push(GhlScratch* sc, const Interval* ivs, uint64_t* size, uint32_t idx) {
    uint32_t* h = heap_items(sc);
    uint64_t pos = *size;
    *size += 1U;
    while (pos > 0) {
        uint64_t parent = (pos - 1U) / 2U;
        if (ivs[h[parent]].rank >= ivs[idx].rank) {
            break;
        }
        h[pos] = h[parent];
        pos = parent;
    }
    h[pos] = idx;
}

static void heap_pop(GhlScratch* sc, const Interval* ivs, uint64_t* size) {
    uint32_t* h = heap_items(sc);
    *size -= 1U;
    if (*size == 0) {
        return;
    }
    uint32_t last = h[*size];
    uint64_t pos = 0;
    for (;;) {
        uint64_t child = pos * 2U + 1U;
        if (child >= *size) {
            break;
        }
        if (child + 1U < *size && ivs[h[child]].rank < ivs[h[child + 1U]].rank) {
            child += 1U;
        }
        if (ivs[h[child]].rank <= ivs[last].rank) {
            break;
        }
        h[pos] = h[child];
        pos = child;
    }
    h[pos] = last;
}

static ExecStatus emit_span(GhlScratch* sc, uint64_t start, uint64_t end, TokenKind kind) {
    if (sc->out.len >= sizeof(SyntaxSpan)) {
        SyntaxSpan* last = (SyntaxSpan*)(sc->out.data + sc->out.len - sizeof(SyntaxSpan));
        if (last->end == start && last->kind == kind) {
            last->end = end;
            return STATUS_OK;
        }
    }
    SyntaxSpan span = { .start = start, .end = end, .kind = kind };
    return heap_buf_append(&sc->out, &span, sizeof(span));
}

static ExecStatus flatten(GhlScratch* sc) {
    uint64_t count = interval_count(sc);
    Interval* ivs = (Interval*)sc->intervals.data;
    sort_intervals(ivs, count);
    ExecStatus st = heap_buf_resize(&sc->heap, count * (uint64_t)sizeof(uint32_t));
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t size = 0;
    uint64_t next = 0;
    uint64_t pos = 0;
    for (;;) {
        if (size == 0) {
            if (next >= count) {
                return STATUS_OK;
            }
            pos = max_u64(pos, ivs[next].start);
        }
        while (next < count && ivs[next].start <= pos) {
            heap_push(sc, ivs, &size, u32_from_u64(next));
            next += 1U;
        }
        while (size > 0 && ivs[heap_items(sc)[0]].end <= pos) {
            heap_pop(sc, ivs, &size);
        }
        if (size == 0) {
            continue;
        }
        const Interval* top = &ivs[heap_items(sc)[0]];
        uint64_t stop = next < count ? min_u64(top->end, ivs[next].start) : top->end;
        st = emit_span(sc, pos, stop, top->kind);
        if (st != STATUS_OK) {
            return st;
        }
        pos = stop;
    }
}

[[nodiscard]] ExecStatus ghl_collect(
    GhlScratch* sc,
    const GrammarQuery* hl,
    TSQueryCursor* cursor,
    const TSTree* tree,
    const Buffer* buf,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** out_spans,
    uint64_t* out_count
) {
    assert(sc != nullptr);
    assert(hl != nullptr);
    *out_spans = nullptr;
    *out_count = 0;
    sc->intervals.len = 0;
    sc->out.len = 0;
    if (hl->query == nullptr || tree == nullptr || bound <= top || bound > UINT32_MAX) {
        return STATUS_OK;
    }
    ts_query_cursor_set_byte_range(cursor, u32_from_u64(top), u32_from_u64(bound));
    ts_query_cursor_exec(cursor, hl->query, ts_tree_root_node(tree));
    Ctx ctx = { .sc = sc, .hl = hl, .buf = buf, .top = top, .bound = bound };
    ExecStatus st = gather(&ctx, cursor);
    if (st != STATUS_OK) {
        return st;
    }
    st = flatten(sc);
    if (st != STATUS_OK) {
        return st;
    }
    *out_spans = (const SyntaxSpan*)sc->out.data;
    *out_count = sc->out.len / (uint64_t)sizeof(SyntaxSpan);
    return STATUS_OK;
}
