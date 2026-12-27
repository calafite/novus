/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "syntax/highlight_provider.h"

typedef struct GrammarParse GrammarParse;

constexpr u64 GPARSE_MAX_BYTES = UINT32_MAX - 1U;

typedef struct {
    const SyntaxSpan* spans;
    u64 count;
} GrammarSpanList;

/**
 * allocate an opaque per-buffer Tree-sitter parse state backed by allocator.
 *
 * leaves out_parse set to null on error.
 *
 * @param allocator valid allocator owning the parse state and internal scratch buffers
 * @param out_parse non-null output receiving the created parse handle
 * @return STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_create(Allocator allocator, GrammarParse** out_parse);

/**
 * release a parse state, its parser, tree, query cursor, and scratch buffers.
 *
 * safely ignores a null pointer.
 *
 * @param parse parse handle to destroy, or null for a no-op
 */
void grammar_parse_destroy(GrammarParse* parse);

/**
 * attach a loaded language from registry to parse, or detach when id is GRAMMAR_NULL.
 *
 * remembers registry for subsequent HighlightProvider collect calls until detached or rebound.
 *
 * @param parse non-null parse handle
 * @param registry grammar registry owning id, nullable when detaching with GRAMMAR_NULL
 * @param id loaded grammar identifier to attach, or GRAMMAR_NULL to detach
 * @return STATUS_OK on success, STATUS_ERR_INVALID if unsupported by parser, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus grammar_parse_attach(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    GrammarId id
);

/**
 * bind non-owning registry and buffer references used by HighlightProvider and BufferObserver.
 *
 * detach any registered observer before destroying parse, registry, or buffer.
 *
 * @param parse non-null parse handle
 * @param registry non-owning grammar registry pointer, or null to unbind
 * @param buffer non-owning buffer pointer, or null to unbind
 */
void grammar_parse_bind(GrammarParse* parse, const GrammarRegistry* registry, const Buffer* buffer);

/**
 * drop the current syntax tree so the next advance performs a full parse.
 *
 * @param parse non-null parse handle
 */
void grammar_parse_reset(GrammarParse* parse);

/**
 * return the currently attached grammar identifier, or GRAMMAR_NULL when inactive.
 *
 * @param parse non-null parse handle
 * @return attached grammar identifier
 */
[[nodiscard]] GrammarId grammar_parse_lang(const GrammarParse* parse);

/**
 * report whether a language is currently attached to parse.
 *
 * @param parse non-null parse handle
 * @return true when parse has a non-null attached grammar
 */
[[nodiscard]] bool grammar_parse_is_active(const GrammarParse* parse);

/**
 * report whether parse requires an advance step to refresh its syntax tree.
 *
 * @param parse non-null parse handle
 * @return true when active and the syntax tree is missing or stale
 */
[[nodiscard]] bool grammar_parse_has_work(const GrammarParse* parse);

/**
 * report whether parse currently holds a built syntax tree.
 *
 * @param parse non-null parse handle
 * @return true when a syntax tree exists
 */
[[nodiscard]] bool grammar_parse_has_tree(const GrammarParse* parse);

/**
 * report whether parse currently holds a halted incremental parse awaiting resumption.
 *
 * @param parse non-null parse handle
 * @return true when an advance halted before completion
 */
[[nodiscard]] bool grammar_parse_in_progress(const GrammarParse* parse);

/**
 * translate a committed change set reflected by buffer into incremental tree edits.
 *
 * drops the tree for a full re-parse on any offset mismatch or allocation error.
 *
 * @param parse non-null parse handle
 * @param buffer non-null buffer reflecting post-change contents
 * @param changes non-null change set applied to buffer
 * @return STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_on_changes(
    GrammarParse* parse,
    const Buffer* buffer,
    const ChangeSet* changes
);

/**
 * translate undo or redo steps reflected by buffer into incremental tree edits.
 *
 * drops the tree for a full re-parse when multiple steps are supplied at once or on mismatch.
 *
 * @param parse non-null parse handle
 * @param buffer non-null buffer reflecting post-history contents
 * @param steps undo step array, nullable only when count is zero
 * @param count number of entries in steps
 * @return STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_on_undo_steps(
    GrammarParse* parse,
    const Buffer* buffer,
    const UndoStep* steps,
    u64 count
);

/**
 * run one budgeted parsing step against buffer, halting once deadline_ns is reached.
 *
 * @param parse non-null parse handle
 * @param buffer non-null buffer supplying source bytes through TextSource
 * @param deadline_ns monotonic deadline in nanoseconds, or zero for unbounded work
 * @return STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_advance(
    GrammarParse* parse,
    const Buffer* buffer,
    u64 deadline_ns
);

/**
 * collect flattened highlight spans over range from the current syntax tree.
 *
 * span memory remains valid until the next collect call on parse.
 *
 * @param parse non-null parse handle
 * @param registry non-null grammar registry owning the attached language
 * @param buffer non-null buffer supplying source bytes through TextSource
 * @param range half-open byte range to highlight
 * @param out_spans non-null output receiving borrowed span slice and count
 * @return STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_collect(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    const Buffer* buffer,
    ByteRange range,
    GrammarSpanList* out_spans
);

/**
 * adapt parse to the generic HighlightProvider interface.
 *
 * @param parse non-null parse handle remaining live while provider is used
 * @return highlight provider view bound to parse
 */
[[nodiscard]] HighlightProvider grammar_parse_as_provider(GrammarParse* parse);

/**
 * adapt parse to the BufferObserver interface using bound registry and buffer references.
 *
 * call grammar_parse_bind before registering the observer on a buffer.
 *
 * @param parse non-null parse handle remaining live while observer is registered
 * @return buffer observer view bound to parse
 */
[[nodiscard]] BufferObserver grammar_parse_as_observer(GrammarParse* parse);
