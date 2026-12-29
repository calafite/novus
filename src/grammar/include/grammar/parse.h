/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-28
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
 * identifies a language-independent syntax node category for structural
 * text objects and motions.
 */
typedef enum : u8 {
    GRAMMAR_OBJ_FUNCTION = 0,
    GRAMMAR_OBJ_CLASS,
    GRAMMAR_OBJ_PARAMETER,
    GRAMMAR_OBJ_COMMENT,
    GRAMMAR_OBJ_BLOCK,
} GrammarObjKind;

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
[[nodiscard]] ExecStatus grammar_parse_on_undo(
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

/**
 * find the smallest named AST node strictly larger than range.
 *
 * clamps range to tree bounds and zeroes out_range when no enclosing node exists.
 *
 * @param parse non-null parse handle
 * @param range byte range to expand
 * @param out_range non-null output receiving the enclosing range
 * @return true when a strictly larger named enclosing node was found
 */
[[nodiscard]] bool grammar_parse_node_enclosing(
    const GrammarParse* parse,
    ByteRange range,
    ByteRange* out_range
);

/**
 * find the first named child node strictly inside range.
 *
 * clamps range to tree bounds and zeroes out_range at leaf nodes or when no tree exists.
 *
 * @param parse non-null parse handle
 * @param range byte range to shrink
 * @param out_range non-null output receiving the child range
 * @return true when a strictly smaller named child node was found
 */
[[nodiscard]] bool grammar_parse_node_child(
    const GrammarParse* parse,
    ByteRange range,
    ByteRange* out_range
);

/**
 * locate the nearest enclosing AST text object of kind containing offset.
 *
 * strips matching outer delimiter tokens or selects the body field when around is false.
 *
 * @param parse non-null parse handle
 * @param offset byte offset within the parsed document
 * @param kind structural object category to match
 * @param around true for the full node range, false for its interior range
 * @param out_range non-null output receiving the matched range
 * @return true when a matching enclosing node was found
 */
[[nodiscard]] bool grammar_parse_textobject(
    const GrammarParse* parse,
    u64 offset,
    GrammarObjKind kind,
    bool around,
    ByteRange* out_range
);

/**
 * find the next or previous named AST node of kind relative to offset.
 *
 * traverses the syntax tree iteratively without recursion.
 *
 * @param parse non-null parse handle
 * @param offset reference byte offset within the parsed document
 * @param kind structural object category to match
 * @param forward true to search strictly after offset, false to search strictly before
 * @param out_range non-null output receiving the matched range
 * @return true when a matching node was found
 */
[[nodiscard]] bool grammar_parse_next_node(
    const GrammarParse* parse,
    u64 offset,
    GrammarObjKind kind,
    bool forward,
    ByteRange* out_range
);
