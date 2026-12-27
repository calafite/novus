/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "syntax/lex.h"

#include <assert.h>

typedef struct Buffer Buffer;

constexpr u64 SYNTAX_CLEAN = UINT64_MAX;
constexpr u64 SYNTAX_LINES_UNLIMITED = UINT64_MAX;

typedef struct {
    u64 start;
    u64 end;
    TokenKind kind;
} SyntaxSpan;

typedef struct {
    u64 max_lines;
    u64 deadline_ns;
} SyntaxBudget;

typedef struct {
    ExecStatus status;
    const SyntaxSpan* spans;
    u64 count;
} HighlightCollectResult;

typedef struct {
    void (*want)(void* context, u64 bound);
    void (*want_all)(void* context);
    bool (*has_work)(const void* context);
    bool (*is_clean)(const void* context);
    ExecStatus (*advance)(void* context, const Buffer* buffer, SyntaxBudget budget);
    HighlightCollectResult (*collect)(void* context, const Buffer* buffer, ByteRange range);
    void (*reset)(void* context);
} HighlightProviderVtable;

typedef struct {
    const HighlightProviderVtable* vtable;
    void* context;
} HighlightProvider;

/**
 * return true when a highlight provider carries a non-null vtable.
 *
 * @param provider highlight provider handle to inspect
 * @return true when provider is bound to a vtable
 */
[[nodiscard]] static inline bool highlight_provider_is_valid(HighlightProvider provider) {
    return provider.vtable != nullptr;
}

/**
 * request that lines starting before bound become exact.
 *
 * @param provider valid highlight provider handle
 * @param bound exclusive byte offset upper bound to highlight
 */
static inline void highlight_provider_want(HighlightProvider provider, u64 bound) {
    assert(provider.vtable != nullptr && provider.vtable->want != nullptr);
    provider.vtable->want(provider.context, bound);
}

/**
 * request that the entire buffer become exact.
 *
 * @param provider valid highlight provider handle
 */
static inline void highlight_provider_want_all(HighlightProvider provider) {
    assert(provider.vtable != nullptr && provider.vtable->want_all != nullptr);
    provider.vtable->want_all(provider.context);
}

/**
 * report whether the highlight provider has pending incremental work.
 *
 * @param provider valid highlight provider handle
 * @return true when work remains for the requested range
 */
[[nodiscard]] static inline bool highlight_provider_has_work(HighlightProvider provider) {
    assert(provider.vtable != nullptr && provider.vtable->has_work != nullptr);
    return provider.vtable->has_work(provider.context);
}

/**
 * report whether all tracked state in the highlight provider is clean.
 *
 * @param provider valid highlight provider handle
 * @return true when no dirty lines remain
 */
[[nodiscard]] static inline bool highlight_provider_is_clean(HighlightProvider provider) {
    assert(provider.vtable != nullptr && provider.vtable->is_clean != nullptr);
    return provider.vtable->is_clean(provider.context);
}

/**
 * advance incremental highlighting by at most one budgeted step.
 *
 * @param provider valid highlight provider handle
 * @param buffer non-null buffer supplying source bytes
 * @param budget line and monotonic deadline limits for this step
 * @return execution status from the underlying provider
 */
[[nodiscard]] static inline ExecStatus highlight_provider_advance(
    HighlightProvider provider,
    const Buffer* buffer,
    SyntaxBudget budget
) {
    assert(provider.vtable != nullptr && provider.vtable->advance != nullptr);
    return provider.vtable->advance(provider.context, buffer, budget);
}

/**
 * collect styled spans covering the requested byte range.
 *
 * @param provider valid highlight provider handle
 * @param buffer non-null buffer supplying source bytes
 * @param range half-open byte range to collect spans for
 * @return status together with borrowed span slice valid until the next provider call
 */
[[nodiscard]] static inline HighlightCollectResult highlight_provider_collect(
    HighlightProvider provider,
    const Buffer* buffer,
    ByteRange range
) {
    assert(provider.vtable != nullptr && provider.vtable->collect != nullptr);
    return provider.vtable->collect(provider.context, buffer, range);
}

/**
 * discard cached highlight state so the next pass starts from byte zero.
 *
 * @param provider valid highlight provider handle
 */
static inline void highlight_provider_reset(HighlightProvider provider) {
    assert(provider.vtable != nullptr && provider.vtable->reset != nullptr);
    provider.vtable->reset(provider.context);
}
