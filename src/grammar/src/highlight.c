/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-28
 */
#include "grammar/highlight.h"

#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar_internal.h"
#include "regex/regex.h"
#include "syntax/highlight_provider.h"
#include "syntax/lex.h"

#include <assert.h>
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

static constexpr u32 CAPTURE_NAME_COUNT =
    static_cast(u32, sizeof(CAPTURE_NAMES) / sizeof(CAPTURE_NAMES[0]));

static constexpr u64 RANK_CAPTURE_BITS = 6;

typedef struct {
    u64 start;
    u64 end;
    u64 rank;
    TokenKind kind;
} Interval;

static_assert(sizeof(Interval) == 32);

typedef struct {
    GhlScratch* scratch;
    const GrammarQuery* query;
    TextSource source;
    u64 top;
    u64 bound;
} CollectCtx;

/**
 * resolve a Tree-sitter capture name to a token kind by its longest dotted prefix.
 *
 * @param name capture name slice without the leading at sign
 * @return mapped token kind and active flag
 */
[[nodiscard]] CaptureMap ghl_capture_map(ByteSlice name) {
    CaptureMap none = { .kind = TOKEN_PLAIN, .active = false };
    if (name.len == 0 || name.ptr[0] == '_') {
        return none;
    }
    u64 length = name.len;
    for (;;) {
        ByteSlice head = slice_take(name, length);
        for (u32 index = 0; index < CAPTURE_NAME_COUNT; index += 1U) {
            if (slice_eq(head, slice_from_cstr(CAPTURE_NAMES[index].name))) {
                return (CaptureMap){
                    .kind = CAPTURE_NAMES[index].kind,
                    .active = CAPTURE_NAMES[index].active,
                };
            }
        }
        u64 dot = length;
        while (dot > 0 && name.ptr[dot - 1U] != '.') {
            dot -= 1U;
        }
        if (dot <= 1U) {
            return none;
        }
        length = dot - 1U;
    }
}

/**
 * allocate scratch storage reused across highlight collection calls.
 *
 * @param allocator valid allocator owning the scratch handle and backing buffers
 * @param out_scratch non-null output receiving the created scratch handle
 * @return execution status; STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus ghl_scratch_create(Allocator allocator, GhlScratch** out_scratch) {
    if (out_scratch == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_scratch = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    GhlScratch* scratch = nullptr;
    TRY(allocator_new(allocator, GhlScratch, &scratch));
    scratch->allocator = allocator;
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &scratch->intervals));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &scratch->heap));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &scratch->text_a));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &scratch->text_b));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &scratch->out));
    *out_scratch = scratch;
    return STATUS_OK;

cleanup:
    ghl_scratch_destroy(scratch);
    return status;
}

/**
 * release scratch storage allocated by ghl_scratch_create.
 *
 * @param scratch scratch handle to destroy, or null for a no-op
 */
void ghl_scratch_destroy(GhlScratch* scratch) {
    if (scratch == nullptr) {
        return;
    }
    Allocator allocator = scratch->allocator;
    byte_buffer_destroy(scratch->intervals);
    byte_buffer_destroy(scratch->heap);
    byte_buffer_destroy(scratch->text_a);
    byte_buffer_destroy(scratch->text_b);
    byte_buffer_destroy(scratch->out);
    allocator_delete(allocator, GhlScratch, scratch);
}

/**
 * read bytes [start, end) from the context TextSource into dest.
 *
 * @param context collection context supplying the TextSource
 * @param dest scratch byte buffer resized to hold the read range
 * @param start inclusive starting byte offset
 * @param end exclusive ending byte offset
 * @return execution status; STATUS_OK on success, or an allocation or read error
 */
[[nodiscard]] static ExecStatus read_text(
    const CollectCtx* context,
    ByteBuffer* dest,
    u64 start,
    u64 end
) {
    u64 length = end - start;
    TRY(byte_buffer_resize(dest, length));
    return text_source_read_bytes(
        context->source, byte_offset(start), length, byte_buffer_mutable_data(dest)
    );
}

/**
 * return the stored literal operand slice at index.
 *
 * @param context collection context holding the compiled query
 * @param index table index in the string reference array
 * @return borrowed slice viewing the literal bytes in the query pool
 */
[[nodiscard]] static ByteSlice str_slice(const CollectCtx* context, u32 index) {
    const StrRef* refs = reinterpret_cast(const StrRef*, byte_buffer_data(context->query->strs));
    const StrRef* ref = &refs[index];
    return slice_from_parts(byte_buffer_data(context->query->pool) + ref->off, ref->len);
}

/**
 * compare the source text of node with an expected literal slice.
 *
 * @param context collection context
 * @param node syntax node whose bytes are compared
 * @param text expected literal byte slice
 * @param out_equal output receiving true on exact byte equality
 * @return execution status; STATUS_OK on success, or an allocation or read error
 */
[[nodiscard]] static ExecStatus node_equals(
    const CollectCtx* context,
    TSNode node,
    ByteSlice text,
    bool* out_equal
) {
    u64 start = ts_node_start_byte(node);
    u64 length = ts_node_end_byte(node) - start;
    *out_equal = false;
    if (length != text.len) {
        return STATUS_OK;
    }
    if (length == 0) {
        *out_equal = true;
        return STATUS_OK;
    }
    if (length > GHL_TEXT_MAX) {
        return STATUS_OK;
    }
    TRY(read_text(context, context->scratch->text_a, start, start + length));
    *out_equal = slice_eq(byte_buffer_slice(context->scratch->text_a), text);
    return STATUS_OK;
}

/**
 * compare the source text of two syntax nodes for exact byte equality.
 *
 * @param context collection context
 * @param left first syntax node
 * @param right second syntax node
 * @param out_equal output receiving true when both nodes contain identical bytes
 * @return execution status; STATUS_OK on success, or an allocation or read error
 */
[[nodiscard]] static ExecStatus nodes_equal(
    const CollectCtx* context,
    TSNode left,
    TSNode right,
    bool* out_equal
) {
    u64 left_start = ts_node_start_byte(left);
    u64 right_start = ts_node_start_byte(right);
    u64 length = ts_node_end_byte(left) - left_start;
    *out_equal = false;
    if (length != ts_node_end_byte(right) - right_start || length > GHL_TEXT_MAX) {
        return STATUS_OK;
    }
    if (length == 0) {
        *out_equal = true;
        return STATUS_OK;
    }
    TRY(read_text(context, context->scratch->text_a, left_start, left_start + length));
    TRY(read_text(context, context->scratch->text_b, right_start, right_start + length));
    *out_equal = slice_eq(
        byte_buffer_slice(context->scratch->text_a), byte_buffer_slice(context->scratch->text_b)
    );
    return STATUS_OK;
}

/**
 * evaluate a compiled regex predicate against a syntax node range.
 *
 * @param context collection context
 * @param rec predicate record referencing the compiled regex and anchor flags
 * @param node syntax node whose bytes are tested
 * @param out_match output receiving true when the predicate holds
 * @return execution status; STATUS_OK on success, or a regex execution error
 */
[[nodiscard]] static ExecStatus regex_holds(
    const CollectCtx* context,
    const PredRec* rec,
    TSNode node,
    bool* out_match
) {
    u64 start = ts_node_start_byte(node);
    u64 end = ts_node_end_byte(node);
    const Regex* const* regexes =
        reinterpret_cast(const Regex* const*, byte_buffer_data(context->query->regexes));
    const Regex* regex = regexes[rec->rhs_first];
    RegexMatch found = { 0 };
    const bool tail_only = rec->anchor_end && !rec->anchor_start;
    const RegexRangeSpec range = { .from_offset = start, .bound_offset = end };
    ExecStatus status = STATUS_OK;
    if (tail_only) {
        const RegexRangeSpec rev = { .from_offset = end, .bound_offset = start };
        status = regex_find_prev(context->scratch->allocator, regex, context->source, rev, &found);
    } else {
        status =
            regex_find_next(context->scratch->allocator, regex, context->source, range, &found);
    }
    *out_match = false;
    if (status == STATUS_ERR_NOT_FOUND) {
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    RegexSpan whole = found.group[0];
    *out_match =
        (!rec->anchor_start || whole.start == start) && (!rec->anchor_end || whole.end == end);
    return STATUS_OK;
}

/**
 * evaluate one literal, regex, or set-membership predicate against node.
 *
 * @param context collection context
 * @param rec predicate record to test
 * @param node captured syntax node
 * @param out_ok output receiving the predicate truth value
 * @return execution status; STATUS_OK on success, or a read or regex error
 */
[[nodiscard]] static ExecStatus node_holds(
    const CollectCtx* context,
    const PredRec* rec,
    TSNode node,
    bool* out_ok
) {
    bool hit = false;
    switch (rec->kind) {
    case PRED_EQ:
    case PRED_NOT_EQ:
        TRY(node_equals(context, node, str_slice(context, rec->rhs_first), &hit));
        break;
    case PRED_MATCH:
    case PRED_NOT_MATCH:
        TRY(regex_holds(context, rec, node, &hit));
        break;
    case PRED_ANY_OF:
    case PRED_NOT_ANY_OF:
        for (u32 index = 0; index < rec->rhs_count && !hit; index += 1U) {
            TRY(node_equals(context, node, str_slice(context, rec->rhs_first + index), &hit));
        }
        break;
    }
    bool negated =
        rec->kind == PRED_NOT_EQ || rec->kind == PRED_NOT_MATCH || rec->kind == PRED_NOT_ANY_OF;
    *out_ok = hit != negated;
    return STATUS_OK;
}

/**
 * find the first captured node matching capture_id within match.
 *
 * @param match tree-sitter query match record
 * @param capture_id target capture index
 * @param out_node output receiving the matching node when found
 * @return true when a capture with capture_id exists
 */
[[nodiscard]] static bool first_capture(
    const TSQueryMatch* match,
    u32 capture_id,
    TSNode* out_node
) {
    for (u16 index = 0; index < match->capture_count; index += 1U) {
        if (match->captures[index].index == capture_id) {
            *out_node = match->captures[index].node;
            return true;
        }
    }
    return false;
}

/**
 * evaluate one predicate record against all relevant captures in match.
 *
 * @param context collection context
 * @param rec predicate record to test
 * @param match tree-sitter query match record
 * @param out_ok output receiving true when the predicate passes
 * @return execution status; STATUS_OK on success, or a read or regex error
 */
[[nodiscard]] static ExecStatus pred_holds(
    const CollectCtx* context,
    const PredRec* rec,
    const TSQueryMatch* match,
    bool* out_ok
) {
    *out_ok = true;
    if (rec->rhs_capture != GRAMMAR_NONE_INDEX) {
        TSNode left = { 0 };
        TSNode right = { 0 };
        if (!first_capture(match, rec->capture, &left)) {
            return STATUS_OK;
        }
        if (!first_capture(match, rec->rhs_capture, &right)) {
            return STATUS_OK;
        }
        bool same = false;
        TRY(nodes_equal(context, left, right, &same));
        *out_ok = same != (rec->kind == PRED_NOT_EQ);
        return STATUS_OK;
    }
    for (u16 index = 0; index < match->capture_count; index += 1U) {
        if (match->captures[index].index != rec->capture) {
            continue;
        }
        bool ok = false;
        TRY(node_holds(context, rec, match->captures[index].node, &ok));
        if (!ok) {
            *out_ok = false;
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * report whether a match satisfies every predicate on its pattern.
 *
 * @param context collection context
 * @param match tree-sitter query match record
 * @param out_ok output receiving true when the pattern is enabled and all predicates pass
 * @return execution status; STATUS_OK on success, or a read or regex error
 */
[[nodiscard]] static ExecStatus match_passes(
    const CollectCtx* context,
    const TSQueryMatch* match,
    bool* out_ok
) {
    const PatternPreds* patterns =
        reinterpret_cast(const PatternPreds*, byte_buffer_data(context->query->patterns));
    const PatternPreds* pattern = &patterns[match->pattern_index];
    *out_ok = false;
    if (pattern->disabled) {
        return STATUS_OK;
    }
    const PredRec* recs = reinterpret_cast(const PredRec*, byte_buffer_data(context->query->preds));
    for (u32 index = 0; index < pattern->count; index += 1U) {
        bool ok = false;
        TRY(pred_holds(context, &recs[pattern->first + index], match, &ok));
        if (!ok) {
            return STATUS_OK;
        }
    }
    *out_ok = true;
    return STATUS_OK;
}

/**
 * clamp a captured node to the collection range, snap to UTF-8 boundaries, and append it.
 *
 * @param context collection context
 * @param node captured syntax node
 * @param rank precedence rank encoding pattern index and capture order
 * @param kind resolved token kind for the capture
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus push_interval(
    CollectCtx* context,
    TSNode node,
    u64 rank,
    TokenKind kind
) {
    u64 start = max_u64(ts_node_start_byte(node), context->top);
    u64 end = min_u64(ts_node_end_byte(node), context->bound);
    if (start >= end) {
        return STATUS_OK;
    }
    start = text_source_snap_floor(context->source, byte_offset(start)).raw;
    end = text_source_snap_ceil(context->source, byte_offset(end)).raw;
    Interval interval = {
        .start = start,
        .end = end,
        .rank = rank,
        .kind = kind,
    };
    return byte_buffer_append(
        context->scratch->intervals,
        slice_from_parts(reinterpret_cast(const u8*, &interval), sizeof(interval))
    );
}

/**
 * return the number of intervals gathered into scratch.
 *
 * @param scratch non-null highlight scratch handle
 * @return gathered interval count
 */
[[nodiscard]] static u64 interval_count(const GhlScratch* scratch) {
    return byte_buffer_length(scratch->intervals) / static_cast(u64, sizeof(Interval));
}

/**
 * iterate query cursor matches, filter by predicates, and collect active intervals.
 *
 * @param context collection context
 * @param cursor tree-sitter query cursor positioned over the target range
 * @return execution status; STATUS_OK on success, or an allocation or read error
 */
[[nodiscard]] static ExecStatus gather(CollectCtx* context, TSQueryCursor* cursor) {
    TSQueryMatch match = { 0 };
    const CaptureMap* maps =
        reinterpret_cast(const CaptureMap*, byte_buffer_data(context->query->captures));
    while (interval_count(context->scratch) < GHL_INTERVAL_MAX) {
        if (!ts_query_cursor_next_match(cursor, &match)) {
            break;
        }
        bool ok = false;
        TRY(match_passes(context, &match, &ok));
        if (!ok) {
            continue;
        }
        for (u16 index = 0; index < match.capture_count; index += 1U) {
            CaptureMap map = maps[match.captures[index].index];
            if (!map.active) {
                continue;
            }
            u64 rank = (static_cast(u64, match.pattern_index) << RANK_CAPTURE_BITS)
                       | min_u64(index, (1ULL << RANK_CAPTURE_BITS) - 1U);
            TRY(push_interval(context, match.captures[index].node, rank, map.kind));
        }
    }
    return STATUS_OK;
}

/**
 * order intervals by starting byte offset and then ascending precedence rank.
 *
 * @param left first interval pointer
 * @param right second interval pointer
 * @return true when left precedes right
 */
[[nodiscard]] static bool interval_before(const Interval* left, const Interval* right) {
    if (left->start != right->start) {
        return left->start < right->start;
    }
    return left->rank < right->rank;
}

/**
 * restore the max-heap property rooted at root within items[0..end).
 *
 * @param items interval array
 * @param root index to sift down
 * @param end exclusive heap boundary
 */
static void sift_intervals(Interval* items, u64 root, u64 end) {
    for (;;) {
        u64 child = root * 2U + 1U;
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

/**
 * sort gathered intervals in place using iterative heapsort.
 *
 * @param items interval array to sort
 * @param count number of entries in items
 */
static void sort_intervals(Interval* items, u64 count) {
    for (u64 index = count / 2U; index > 0; index -= 1U) {
        sift_intervals(items, index - 1U, count);
    }
    for (u64 end = count; end > 1U; end -= 1U) {
        Interval tmp = items[0];
        items[0] = items[end - 1U];
        items[end - 1U] = tmp;
        sift_intervals(items, 0, end - 1U);
    }
}

/**
 * return a mutable pointer to the active interval index max-heap.
 *
 * @param scratch non-null highlight scratch handle
 * @return mutable heap index pointer
 */
[[nodiscard]] static u32* heap_items(GhlScratch* scratch) {
    return reinterpret_cast(u32*, byte_buffer_mutable_data(scratch->heap));
}

/**
 * push an interval index onto the rank-ordered max-heap.
 *
 * @param scratch non-null highlight scratch handle
 * @param intervals interval array backing heap ranks
 * @param size mutable current heap element count
 * @param interval_index interval index to insert
 */
static void heap_push(
    GhlScratch* scratch,
    const Interval* intervals,
    u64* size,
    u32 interval_index
) {
    u32* heap = heap_items(scratch);
    u64 pos = *size;
    *size += 1U;
    while (pos > 0) {
        u64 parent = (pos - 1U) / 2U;
        if (intervals[heap[parent]].rank >= intervals[interval_index].rank) {
            break;
        }
        heap[pos] = heap[parent];
        pos = parent;
    }
    heap[pos] = interval_index;
}

/**
 * pop the highest-ranked interval index from the max-heap.
 *
 * @param scratch non-null highlight scratch handle
 * @param intervals interval array backing heap ranks
 * @param size mutable current heap element count
 */
static void heap_pop(GhlScratch* scratch, const Interval* intervals, u64* size) {
    u32* heap = heap_items(scratch);
    *size -= 1U;
    if (*size == 0) {
        return;
    }
    u32 last = heap[*size];
    u64 pos = 0;
    for (;;) {
        u64 child = pos * 2U + 1U;
        if (child >= *size) {
            break;
        }
        if (child + 1U < *size && intervals[heap[child]].rank < intervals[heap[child + 1U]].rank) {
            child += 1U;
        }
        if (intervals[heap[child]].rank <= intervals[last].rank) {
            break;
        }
        heap[pos] = heap[child];
        pos = child;
    }
    heap[pos] = last;
}

/**
 * append a flattened span to scratch->out, coalescing adjacent spans of the same kind.
 *
 * @param scratch non-null highlight scratch handle
 * @param start inclusive starting byte offset
 * @param end exclusive ending byte offset
 * @param kind token kind covering [start, end)
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus emit_span(GhlScratch* scratch, u64 start, u64 end, TokenKind kind) {
    u64 length = byte_buffer_length(scratch->out);
    if (length >= static_cast(u64, sizeof(SyntaxSpan))) {
        SyntaxSpan* last = reinterpret_cast(
            SyntaxSpan*, byte_buffer_mutable_data(scratch->out) + length - sizeof(SyntaxSpan)
        );
        if (last->end == start && last->kind == kind) {
            last->end = end;
            return STATUS_OK;
        }
    }
    SyntaxSpan span = { .start = start, .end = end, .kind = kind };
    return byte_buffer_append(
        scratch->out, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
    );
}

/**
 * sweep sorted intervals into non-overlapping highest-rank spans.
 *
 * @param scratch non-null highlight scratch handle holding gathered intervals
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus flatten(GhlScratch* scratch) {
    u64 count = interval_count(scratch);
    Interval* intervals = reinterpret_cast(Interval*, byte_buffer_mutable_data(scratch->intervals));
    sort_intervals(intervals, count);
    TRY(byte_buffer_resize(scratch->heap, count * static_cast(u64, sizeof(u32))));
    u64 size = 0;
    u64 next = 0;
    u64 pos = 0;
    for (;;) {
        if (size == 0) {
            if (next >= count) {
                return STATUS_OK;
            }
            pos = max_u64(pos, intervals[next].start);
        }
        while (next < count && intervals[next].start <= pos) {
            heap_push(scratch, intervals, &size, narrow_u32(next));
            next += 1U;
        }
        while (size > 0 && intervals[heap_items(scratch)[0]].end <= pos) {
            heap_pop(scratch, intervals, &size);
        }
        if (size == 0) {
            continue;
        }
        const Interval* top = &intervals[heap_items(scratch)[0]];
        u64 stop = top->end;
        if (next < count) {
            stop = min_u64(top->end, intervals[next].start);
        }
        TRY(emit_span(scratch, pos, stop, top->kind));
        pos = stop;
    }
}

/**
 * run a highlight query over spec.range and emit flattened UTF-8-safe spans.
 *
 * @param spec query, tree, text source, scratch buffers, and byte range
 * @param out_spans non-null output receiving borrowed span slice and count
 * @return execution status; STATUS_OK on success, or an allocation or text source error
 */
[[nodiscard]] ExecStatus ghl_collect(GhlCollectSpec spec, GrammarSpanList* out_spans) {
    assert(spec.scratch != nullptr);
    assert(spec.query != nullptr);
    assert(out_spans != nullptr);
    *out_spans = (GrammarSpanList){ 0 };
    byte_buffer_clear(spec.scratch->intervals);
    byte_buffer_clear(spec.scratch->out);
    u64 top = spec.range.start.raw;
    u64 bound = spec.range.end.raw;
    if (spec.query->query == nullptr || spec.tree == nullptr) {
        return STATUS_OK;
    }
    if (bound <= top || bound > UINT32_MAX) {
        return STATUS_OK;
    }
    ts_query_cursor_set_byte_range(spec.cursor, narrow_u32(top), narrow_u32(bound));
    ts_query_cursor_exec(spec.cursor, spec.query->query, ts_tree_root_node(spec.tree));
    CollectCtx ctx = {
        .scratch = spec.scratch,
        .query = spec.query,
        .source = spec.source,
        .top = top,
        .bound = bound,
    };
    TRY(gather(&ctx, spec.cursor));
    TRY(flatten(spec.scratch));
    out_spans->spans = reinterpret_cast(const SyntaxSpan*, byte_buffer_data(spec.scratch->out));
    out_spans->count = byte_buffer_length(spec.scratch->out) / static_cast(u64, sizeof(SyntaxSpan));
    return STATUS_OK;
}
