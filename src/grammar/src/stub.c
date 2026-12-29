/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-28
 */
#include "grammar/grammar.h"
#include "grammar/highlight.h"
#include "grammar/parse.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar_internal.h"
#include "syntax/highlight_provider.h"
#include "syntax/lex.h"

#include <assert.h>

/**
 * report whether Tree-sitter grammar loading and parsing are compiled into this build.
 *
 * @return false when Tree-sitter support is disabled
 */
[[nodiscard]] bool grammar_supported(void) {
    return false;
}

/**
 * install Tree-sitter allocator hooks; no-op when disabled.
 */
void grammar_runtime_init(void) {
}

/**
 * release query state; clears the struct when Tree-sitter is disabled.
 *
 * @param query grammar query handle, or null for a no-op
 */
void grammar_query_destroy(GrammarQuery* query) {
    if (query == nullptr) {
        return;
    }
    *query = (GrammarQuery){ 0 };
}

/**
 * reject grammar library loading when Tree-sitter is disabled.
 *
 * @param registry unused grammar registry handle
 * @param id unused grammar identifier
 * @param scratch unused scratch arena
 * @param path unused library path
 * @param report output report populated with GRAMMAR_ERR_UNSUPPORTED
 * @return execution status; STATUS_ERR_INVALID
 */
[[nodiscard]] ExecStatus grammar_load_library(
    GrammarRegistry* registry,
    GrammarId id,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* report
) {
    static_cast(void, registry);
    static_cast(void, id);
    static_cast(void, scratch);
    static_cast(void, path);
    assert(report != nullptr);
    *report = (GrammarReport){ .error = GRAMMAR_ERR_UNSUPPORTED };
    return STATUS_ERR_INVALID;
}

/**
 * reject highlights query compilation when Tree-sitter is disabled.
 *
 * @param registry unused grammar registry handle
 * @param id unused grammar identifier
 * @param source unused query source
 * @param report output report populated with GRAMMAR_ERR_UNSUPPORTED
 * @return execution status; STATUS_ERR_INVALID
 */
[[nodiscard]] ExecStatus grammar_load_highlights(
    GrammarRegistry* registry,
    GrammarId id,
    ByteSlice source,
    GrammarReport* report
) {
    static_cast(void, registry);
    static_cast(void, id);
    static_cast(void, source);
    assert(report != nullptr);
    *report = (GrammarReport){ .error = GRAMMAR_ERR_UNSUPPORTED };
    return STATUS_ERR_INVALID;
}

/**
 * return an inactive capture mapping when Tree-sitter is disabled.
 *
 * @param name unused capture name slice
 * @return plain inactive capture mapping
 */
[[nodiscard]] CaptureMap ghl_capture_map(ByteSlice name) {
    static_cast(void, name);
    return (CaptureMap){ .kind = TOKEN_PLAIN, .active = false };
}

/**
 * allocate an inert parse handle backed by allocator when Tree-sitter is disabled.
 *
 * @param allocator valid allocator owning the stub handle
 * @param out_parse non-null output receiving the created handle
 * @return execution status; STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_create(Allocator allocator, GrammarParse** out_parse) {
    if (out_parse == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_parse = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    GrammarParse* parse = nullptr;
    TRY(allocator_new(allocator, GrammarParse, &parse));
    parse->allocator = allocator;
    *out_parse = parse;
    return STATUS_OK;
}

/**
 * release an inert parse handle created by grammar_parse_create.
 *
 * @param parse parse handle to destroy, or null for a no-op
 */
void grammar_parse_destroy(GrammarParse* parse) {
    if (parse == nullptr) {
        return;
    }
    allocator_delete(parse->allocator, GrammarParse, parse);
}

/**
 * allow detaching and reject attaching grammars when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param registry unused grammar registry handle
 * @param id grammar identifier to attach or GRAMMAR_NULL to detach
 * @return execution status; STATUS_OK when id is null, otherwise STATUS_ERR_INVALID
 */
[[nodiscard]] ExecStatus grammar_parse_attach(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    GrammarId id
) {
    static_cast(void, parse);
    static_cast(void, registry);
    if (grammar_id_is_null(id)) {
        return STATUS_OK;
    }
    return STATUS_ERR_INVALID;
}

/**
 * ignore registry and buffer binding when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param registry unused grammar registry handle
 * @param buffer unused buffer handle
 */
void grammar_parse_bind(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    const Buffer* buffer
) {
    static_cast(void, parse);
    static_cast(void, registry);
    static_cast(void, buffer);
}

/**
 * ignore reset requests when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 */
void grammar_parse_reset(GrammarParse* parse) {
    static_cast(void, parse);
}

/**
 * return GRAMMAR_NULL when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @return null grammar identifier GRAMMAR_NULL
 */
[[nodiscard]] GrammarId grammar_parse_lang(const GrammarParse* parse) {
    static_cast(void, parse);
    return GRAMMAR_NULL;
}

/**
 * report inactive state when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @return false
 */
[[nodiscard]] bool grammar_parse_is_active(const GrammarParse* parse) {
    static_cast(void, parse);
    return false;
}

/**
 * report no pending work when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @return false
 */
[[nodiscard]] bool grammar_parse_has_work(const GrammarParse* parse) {
    static_cast(void, parse);
    return false;
}

/**
 * report no syntax tree when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @return false
 */
[[nodiscard]] bool grammar_parse_has_tree(const GrammarParse* parse) {
    static_cast(void, parse);
    return false;
}

/**
 * report no halted parse when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @return false
 */
[[nodiscard]] bool grammar_parse_in_progress(const GrammarParse* parse) {
    static_cast(void, parse);
    return false;
}

/**
 * ignore change notifications when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param buffer unused buffer handle
 * @param changes unused change set
 * @return execution status; STATUS_OK
 */
[[nodiscard]] ExecStatus grammar_parse_on_changes(
    GrammarParse* parse,
    const Buffer* buffer,
    const ChangeSet* changes
) {
    static_cast(void, parse);
    static_cast(void, buffer);
    static_cast(void, changes);
    return STATUS_OK;
}

/**
 * ignore undo step notifications when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param buffer unused buffer handle
 * @param steps unused undo steps array
 * @param count unused step count
 * @return execution status; STATUS_OK
 */
[[nodiscard]] ExecStatus grammar_parse_on_undo(
    GrammarParse* parse,
    const Buffer* buffer,
    const UndoStep* steps,
    u64 count
) {
    static_cast(void, parse);
    static_cast(void, buffer);
    static_cast(void, steps);
    static_cast(void, count);
    return STATUS_OK;
}

/**
 * perform no parsing work when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param buffer unused buffer handle
 * @param deadline_ns unused monotonic deadline
 * @return execution status; STATUS_OK
 */
[[nodiscard]] ExecStatus grammar_parse_advance(
    GrammarParse* parse,
    const Buffer* buffer,
    u64 deadline_ns
) {
    static_cast(void, parse);
    static_cast(void, buffer);
    static_cast(void, deadline_ns);
    return STATUS_OK;
}

/**
 * return an empty span slice when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param registry unused grammar registry handle
 * @param buffer unused buffer handle
 * @param range unused byte range
 * @param out_spans non-null output cleared to empty
 * @return execution status; STATUS_OK
 */
[[nodiscard]] ExecStatus grammar_parse_collect(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    const Buffer* buffer,
    ByteRange range,
    GrammarSpanList* out_spans
) {
    static_cast(void, parse);
    static_cast(void, registry);
    static_cast(void, buffer);
    static_cast(void, range);
    assert(out_spans != nullptr);
    *out_spans = (GrammarSpanList){ 0 };
    return STATUS_OK;
}

/**
 * ignore demand bounds when Tree-sitter is disabled.
 *
 * @param context unused provider context
 * @param bound unused upper bound
 */
static void stub_want(void* context, u64 bound) {
    static_cast(void, context);
    static_cast(void, bound);
}

/**
 * ignore full-document demand when Tree-sitter is disabled.
 *
 * @param context unused provider context
 */
static void stub_want_all(void* context) {
    static_cast(void, context);
}

/**
 * report no work when Tree-sitter is disabled.
 *
 * @param context unused provider context
 * @return false
 */
[[nodiscard]] static bool stub_has_work(const void* context) {
    static_cast(void, context);
    return false;
}

/**
 * report clean state when Tree-sitter is disabled.
 *
 * @param context unused provider context
 * @return true
 */
[[nodiscard]] static bool stub_is_clean(const void* context) {
    static_cast(void, context);
    return true;
}

/**
 * perform no advance step when Tree-sitter is disabled.
 *
 * @param context unused provider context
 * @param buffer unused buffer handle
 * @param budget unused syntax budget
 * @return execution status; STATUS_OK
 */
[[nodiscard]] static ExecStatus stub_advance(
    void* context,
    const Buffer* buffer,
    SyntaxBudget budget
) {
    static_cast(void, context);
    static_cast(void, buffer);
    static_cast(void, budget);
    return STATUS_OK;
}

/**
 * return an empty collect result when Tree-sitter is disabled.
 *
 * @param context unused provider context
 * @param buffer unused buffer handle
 * @param range unused byte range
 * @return empty STATUS_OK collect result
 */
[[nodiscard]] static HighlightCollectResult stub_collect(
    void* context,
    const Buffer* buffer,
    ByteRange range
) {
    static_cast(void, context);
    static_cast(void, buffer);
    static_cast(void, range);
    return (HighlightCollectResult){ .status = STATUS_OK };
}

/**
 * ignore reset requests when Tree-sitter is disabled.
 *
 * @param context unused provider context
 */
static void stub_reset(void* context) {
    static_cast(void, context);
}

static const HighlightProviderVtable STUB_PROVIDER_VTABLE = {
    .want = stub_want,
    .want_all = stub_want_all,
    .has_work = stub_has_work,
    .is_clean = stub_is_clean,
    .advance = stub_advance,
    .collect = stub_collect,
    .reset = stub_reset,
};

/**
 * return an inert HighlightProvider view when Tree-sitter is disabled.
 *
 * @param parse non-null parse handle
 * @return inert highlight provider view
 */
[[nodiscard]] HighlightProvider grammar_parse_as_provider(GrammarParse* parse) {
    assert(parse != nullptr);
    return (HighlightProvider){ .vtable = &STUB_PROVIDER_VTABLE, .context = parse };
}

/**
 * ignore buffer change notifications when Tree-sitter is disabled.
 *
 * @param context unused observer context
 * @param changes unused change set
 */
static void stub_on_changes(void* context, const ChangeSet* changes) {
    static_cast(void, context);
    static_cast(void, changes);
}

/**
 * ignore buffer undo notifications when Tree-sitter is disabled.
 *
 * @param context unused observer context
 * @param steps unused undo steps array
 * @param count unused step count
 */
static void stub_on_undo_steps(void* context, const UndoStep* steps, u64 count) {
    static_cast(void, context);
    static_cast(void, steps);
    static_cast(void, count);
}

static const BufferObserverVtable STUB_OBSERVER_VTABLE = {
    .on_changes = stub_on_changes,
    .on_undo_steps = stub_on_undo_steps,
    .on_saved = nullptr,
};

/**
 * return an inert BufferObserver view when Tree-sitter is disabled.
 *
 * @param parse non-null parse handle
 * @return inert buffer observer view
 */
[[nodiscard]] BufferObserver grammar_parse_as_observer(GrammarParse* parse) {
    assert(parse != nullptr);
    return (BufferObserver){ .vtable = &STUB_OBSERVER_VTABLE, .context = parse };
}

/**
 * report no enclosing AST node when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param range unused byte range
 * @param out_range non-null output cleared to zero
 * @return false
 */
[[nodiscard]] bool grammar_parse_node_enclosing(
    const GrammarParse* parse,
    ByteRange range,
    ByteRange* out_range
) {
    static_cast(void, parse);
    static_cast(void, range);
    assert(out_range != nullptr);
    *out_range = (ByteRange){ 0 };
    return false;
}

/**
 * report no child AST node when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param range unused byte range
 * @param out_range non-null output cleared to zero
 * @return false
 */
[[nodiscard]] bool grammar_parse_node_child(
    const GrammarParse* parse,
    ByteRange range,
    ByteRange* out_range
) {
    static_cast(void, parse);
    static_cast(void, range);
    assert(out_range != nullptr);
    *out_range = (ByteRange){ 0 };
    return false;
}

/**
 * report no AST text object match when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param offset unused byte offset
 * @param kind unused object kind
 * @param around unused around flag
 * @param out_range non-null output cleared to zero
 * @return false
 */
[[nodiscard]] bool grammar_parse_textobject(
    const GrammarParse* parse,
    u64 offset,
    GrammarObjKind kind,
    bool around,
    ByteRange* out_range
) {
    static_cast(void, parse);
    static_cast(void, offset);
    static_cast(void, kind);
    static_cast(void, around);
    assert(out_range != nullptr);
    *out_range = (ByteRange){ 0 };
    return false;
}

/**
 * report no next or previous AST node when Tree-sitter is disabled.
 *
 * @param parse unused parse handle
 * @param offset unused byte offset
 * @param kind unused object kind
 * @param forward unused direction flag
 * @param out_range non-null output cleared to zero
 * @return false
 */
[[nodiscard]] bool grammar_parse_next_node(
    const GrammarParse* parse,
    u64 offset,
    GrammarObjKind kind,
    bool forward,
    ByteRange* out_range
) {
    static_cast(void, parse);
    static_cast(void, offset);
    static_cast(void, kind);
    static_cast(void, forward);
    assert(out_range != nullptr);
    *out_range = (ByteRange){ 0 };
    return false;
}
