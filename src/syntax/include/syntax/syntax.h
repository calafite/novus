/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/highlight_provider.h"
#include "syntax/lex.h"

constexpr u64 SYNTAX_CHECKPOINT_LINES = 64;
constexpr u64 SYNTAX_LOOKBACK_LINES = 512;
constexpr u64 SYNTAX_SHEBANG_MAX = 128;

typedef struct SyntaxCache SyntaxCache;

typedef struct {
    u64 top;
    u64 bound;
} SyntaxRangeSpec;

/**
 * allocate an opaque per-buffer syntax cache backed by allocator.
 *
 * @param allocator valid allocator owning the cache and all backing buffers
 * @param kind initial lexer kind
 * @param out_cache non-null output receiving the created cache handle
 * @return execution status; STATUS_OK on success, or an allocation or argument error
 */
[[nodiscard]] ExecStatus syntax_cache_create(
    Allocator allocator,
    LexerKind kind,
    SyntaxCache** out_cache
);

/**
 * release a syntax cache and all internal buffers.
 *
 * safely ignores a null pointer.
 *
 * @param cache syntax cache handle to destroy, or null for a no-op
 */
void syntax_cache_destroy(SyntaxCache* cache);

/**
 * drop all interned states and checkpoints so lexing restarts from byte zero.
 *
 * @param cache non-null syntax cache handle
 */
void syntax_cache_reset(SyntaxCache* cache);

/**
 * switch the cache lexer kind and reset all cached state.
 *
 * @param cache non-null syntax cache handle
 * @param kind new lexer kind to use
 */
void syntax_cache_set_kind(SyntaxCache* cache, LexerKind kind);

/**
 * return the active lexer kind configured on cache.
 *
 * @param cache non-null syntax cache handle
 * @return configured lexer kind
 */
[[nodiscard]] LexerKind syntax_cache_kind(const SyntaxCache* cache);

/**
 * return the cumulative number of lines lexed by cache during advance steps.
 *
 * @param cache non-null syntax cache handle
 * @return total lines lexed so far
 */
[[nodiscard]] u64 syntax_cache_lines_lexed(const SyntaxCache* cache);

/**
 * bind a non-owning buffer pointer used when receiving BufferObserver notifications.
 *
 * detach any registered observer before destroying cache or buffer.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-owning buffer pointer, or null to unbind
 */
void syntax_cache_bind_buffer(SyntaxCache* cache, const Buffer* buffer);

/**
 * adapt cache to the generic HighlightProvider interface.
 *
 * @param cache non-null syntax cache handle remaining live while provider is used
 * @return highlight provider view bound to cache
 */
[[nodiscard]] HighlightProvider syntax_cache_as_provider(SyntaxCache* cache);

/**
 * adapt cache to BufferObserver, binding buffer for subsequent change callbacks.
 *
 * detach the observer before destroying either cache or buffer.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-owning buffer pointer paired with cache
 * @return buffer observer view forwarding buffer edits and undo steps to cache
 */
[[nodiscard]] BufferObserver syntax_cache_as_observer(SyntaxCache* cache, const Buffer* buffer);

/**
 * detect a lexer for path using up to SYNTAX_SHEBANG_MAX bytes from the first line of buffer.
 *
 * @param buffer non-null buffer to inspect
 * @param path file path or basename slice
 * @return detected lexer kind
 */
[[nodiscard]] LexerKind syntax_detect(const Buffer* buffer, ByteSlice path);

/**
 * shift checkpoints and lower the dirty mark after a forward change set.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-null buffer reflecting the post-change contents
 * @param changes non-null change set applied to buffer
 * @return execution status; STATUS_OK on success, or an error from buffer inspection
 */
[[nodiscard]] ExecStatus syntax_on_changes(
    SyntaxCache* cache,
    const Buffer* buffer,
    const ChangeSet* changes
);

/**
 * shift checkpoints and lower the dirty mark after an undo or redo step sequence.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-null buffer reflecting the post-history contents
 * @param steps undo step array, may be null when count is zero
 * @param count number of entries in steps
 * @return execution status; STATUS_OK on success, or an error from buffer inspection
 */
[[nodiscard]] ExecStatus syntax_on_undo_steps(
    SyntaxCache* cache,
    const Buffer* buffer,
    const UndoStep* steps,
    u64 count
);

/**
 * request that every line starting before bound become exact without lowering the demand.
 *
 * @param cache non-null syntax cache handle
 * @param bound exclusive byte offset upper bound
 */
void syntax_want(SyntaxCache* cache, u64 bound);

/**
 * request that every line in the buffer become exact.
 *
 * @param cache non-null syntax cache handle
 */
void syntax_want_all(SyntaxCache* cache);

/**
 * report whether incremental lexing has remaining work before the requested bound.
 *
 * @param cache non-null syntax cache handle
 * @return true when cache is not plain and dirty precedes want
 */
[[nodiscard]] bool syntax_has_work(const SyntaxCache* cache);

/**
 * report whether all checkpoints and lines are exact.
 *
 * @param cache non-null syntax cache handle
 * @return true when dirty equals SYNTAX_CLEAN
 */
[[nodiscard]] bool syntax_is_clean(const SyntaxCache* cache);

/**
 * perform one budgeted incremental lexing step from the nearest exact checkpoint toward want.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-null buffer supplying source bytes
 * @param budget line and monotonic deadline limits
 * @return execution status; STATUS_OK on success, or an allocation or buffer read error
 */
[[nodiscard]] ExecStatus syntax_advance(
    SyntaxCache* cache,
    const Buffer* buffer,
    SyntaxBudget budget
);

/**
 * collect styled spans for lines starting in [range.top, range.bound).
 *
 * returned span memory stays valid until the next mutating call on cache.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-null buffer supplying source bytes
 * @param range start line byte offset and exclusive upper bound
 * @param out_spans non-null output receiving pointer to borrowed span array
 * @param out_count non-null output receiving number of spans emitted
 * @return execution status; STATUS_OK on success, or an allocation or buffer read error
 */
[[nodiscard]] ExecStatus syntax_collect(
    SyntaxCache* cache,
    const Buffer* buffer,
    SyntaxRangeSpec range,
    const SyntaxSpan** out_spans,
    u64* out_count
);
