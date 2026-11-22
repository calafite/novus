#pragma once

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "syntax/syntax.h"

#include <stdint.h>

typedef struct TSTree TSTree;
typedef struct TSQueryCursor TSQueryCursor;

constexpr uint32_t GHL_INTERVAL_MAX = 1U << 18;
constexpr uint32_t GHL_TEXT_MAX = 1024;

/*
 * Resolves a capture name to a token kind by its longest dotted prefix: "function.method"
 * tries itself, then "function". Names that start with an underscore, and names without a
 * mapping, are inactive and never style anything. "punctuation" maps to plain text, so it
 * styles nothing; "none" is active and resets whatever an earlier pattern set.
 */
CaptureMap ghl_capture_map(ByteSlice name);

/* Scratch owned by the buffer's parse state so collecting allocates nothing per frame. */
typedef struct {
    HeapBuf intervals;
    HeapBuf heap;
    HeapBuf text_a;
    HeapBuf text_b;
    HeapBuf out;
} GhlScratch;

void ghl_scratch_init(GhlScratch* sc);
void ghl_scratch_destroy(GhlScratch* sc);

/*
 * Runs the query over the bytes [top, bound) of tree and flattens the captures into sorted,
 * non-empty, non-overlapping spans, none starting or ending inside a UTF-8 sequence. Where
 * captures overlap, the one from the later pattern wins (later capture within a pattern on a
 * tie); a span that is nested in a winning one is therefore hidden, and a winning span cuts
 * the span beneath it into the pieces on either side. The spans stay valid until the next call.
 */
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
);
