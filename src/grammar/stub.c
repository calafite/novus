/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */

#include "grammar/grammar.h"
#include "grammar/highlight.h"
#include "grammar/parse.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

bool grammar_supported(void) {
    return false;
}

void grammar_runtime_init(void) {
}

void grammar_query_destroy(GrammarQuery* hl) {
    assert(hl != nullptr);
    *hl = (GrammarQuery){ 0 };
}

[[nodiscard]] ExecStatus grammar_load_library(
    GrammarRegistry* reg,
    GrammarId id,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* rep
) {
    (void)reg;
    (void)id;
    (void)scratch;
    (void)path;
    *rep = (GrammarReport){ .error = GRAMMAR_ERR_UNSUPPORTED };
    return STATUS_ERR_INVALID;
}

[[nodiscard]] ExecStatus grammar_load_highlights(
    GrammarRegistry* reg,
    GrammarId id,
    ByteSlice source,
    GrammarReport* rep
) {
    (void)reg;
    (void)id;
    (void)source;
    *rep = (GrammarReport){ .error = GRAMMAR_ERR_UNSUPPORTED };
    return STATUS_ERR_INVALID;
}

void gparse_init(GrammarParse* p) {
    assert(p != nullptr);
    *p = (GrammarParse){ 0 };
}

void gparse_destroy(GrammarParse* p) {
    (void)p;
}

[[nodiscard]] ExecStatus gparse_attach(GrammarParse* p, const GrammarRegistry* reg, GrammarId id) {
    (void)p;
    (void)reg;
    return grammar_id_is_null(id) ? STATUS_OK : STATUS_ERR_INVALID;
}

void gparse_reset(GrammarParse* p) {
    (void)p;
}

bool gparse_active(const GrammarParse* p) {
    (void)p;
    return false;
}

bool gparse_has_work(const GrammarParse* p) {
    (void)p;
    return false;
}

const TSTree* gparse_tree(const GrammarParse* p) {
    (void)p;
    return nullptr;
}

[[nodiscard]] ExecStatus gparse_on_changes(
    GrammarParse* p,
    const Buffer* buf,
    const ChangeSet* changes
) {
    (void)p;
    (void)buf;
    (void)changes;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gparse_on_undo_steps(
    GrammarParse* p,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
) {
    (void)p;
    (void)buf;
    (void)steps;
    (void)count;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gparse_advance(GrammarParse* p, const Buffer* buf, uint64_t deadline_ns) {
    (void)p;
    (void)buf;
    (void)deadline_ns;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gparse_collect(
    GrammarParse* p,
    const GrammarRegistry* reg,
    const Buffer* buf,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** out_spans,
    uint64_t* out_count
) {
    (void)p;
    (void)reg;
    (void)buf;
    (void)top;
    (void)bound;
    *out_spans = nullptr;
    *out_count = 0;
    return STATUS_OK;
}
