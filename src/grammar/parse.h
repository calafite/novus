#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/piece_tree.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar/highlight.h"
#include "syntax/syntax.h"

#include <stdint.h>

typedef struct TSParser TSParser;
typedef struct TSTree TSTree;
typedef struct TSQueryCursor TSQueryCursor;

/* Tree-sitter measures positions in 32 bits; a larger buffer is simply left unhighlighted. */
constexpr uint64_t GPARSE_MAX_BYTES = UINT32_MAX - 1U;

/*
 * Per-buffer tree-sitter state, shared by every view of the buffer. While a language is
 * attached the tree always describes text_len bytes of the buffer's text as of the last edit
 * hook, and lines mirrors that text's line starts (the offset of every line after the first)
 * so edit points can be taken in pre-edit coordinates after the buffer already changed.
 * Invariant: tree != nullptr implies mirror_valid. needs_parse means the tree is stale or
 * missing; in_progress means the parser holds a halted parse over the current text that the
 * next advance resumes. The input fields are only meaningful inside gparse_advance.
 */
typedef struct {
    TSParser* parser;
    TSTree* tree;
    TSQueryCursor* cursor;
    GrammarId lang;
    HeapBuf lines;
    HeapBuf lines_next;
    HeapBuf edits;
    HeapBuf newlines;
    GhlScratch hl;
    uint64_t text_len;
    const Buffer* input_buf;
    PieceCursor input_cur;
    ByteSlice input_chunk;
    uint64_t input_chunk_start;
    uint64_t input_total;
    uint64_t deadline_ns;
    bool needs_parse;
    bool in_progress;
    bool mirror_valid;
} GrammarParse;

void gparse_init(GrammarParse* p);
void gparse_destroy(GrammarParse* p);

/* GRAMMAR_NULL detaches. The language must be loaded and outlive the attachment. */
[[nodiscard]] ExecStatus gparse_attach(GrammarParse* p, const GrammarRegistry* reg, GrammarId id);

/* Drops the tree for text that changed outside the edit hooks (a reload). */
void gparse_reset(GrammarParse* p);

bool gparse_active(const GrammarParse* p);
bool gparse_has_work(const GrammarParse* p);
const TSTree* gparse_tree(const GrammarParse* p);

/*
 * Translate a committed change set, or a chain of undo steps, that buf now reflects into
 * tree edits. Any inconsistency (a missed hook) drops the tree for a full re-parse.
 */
[[nodiscard]] ExecStatus gparse_on_changes(
    GrammarParse* p,
    const Buffer* buf,
    const ChangeSet* changes
);
[[nodiscard]] ExecStatus gparse_on_undo_steps(
    GrammarParse* p,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
);

/*
 * One budgeted step of the re-parse. deadline_ns is an fs_monotonic_ns value (0 for none); the
 * parse halts shortly after it and the next call resumes it with the same input and old tree.
 */
[[nodiscard]] ExecStatus gparse_advance(GrammarParse* p, const Buffer* buf, uint64_t deadline_ns);

/* Spans of [top, bound) from the current, possibly stale, tree; see ghl_collect. */
[[nodiscard]] ExecStatus gparse_collect(
    GrammarParse* p,
    const GrammarRegistry* reg,
    const Buffer* buf,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** out_spans,
    uint64_t* out_count
);
