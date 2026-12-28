/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#include "syntax/syntax.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"
#include "syntax/highlight_provider.h"
#include "syntax/lex.h"
#include "syntax_internal.h"

#include <assert.h>

constexpr u64 READ_WINDOW = 32768;
constexpr u64 DEADLINE_CHECK_MASK = 15;
constexpr u32 UTF8_BACKOFF_MAX = 3;

struct SyntaxCache {
    Allocator allocator;
    LexerKind kind;
    StateTable* states;
    ByteBuffer* checkpoints;
    ByteBuffer* collected;
    ByteBuffer* line_buf;
    ByteBuffer* span_buf;
    ByteBuffer* window;
    const Buffer* bound_buffer;
    u64 dirty;
    u64 want;
    u64 lines_lexed;
};

typedef struct {
    SyntaxCache* cache;
    const Buffer* buffer;
    u64 total;
    u64 win_base;
    u64 win_len;
    u64 pos;
    bool done;
} LineReader;

typedef struct {
    u64 start;
    u64 full_len;
    u32 lex_len;
} LineInfo;

typedef struct {
    const Change* items;
    const u64* new_starts;
    u64 count;
    bool inverse;
} StepView;

typedef struct {
    u64 entry_byte;
    u64 next_idx;
    u64 dirty_at_entry;
    u64 since_cp;
    u64 fresh_lines;
    LineState state;
} AdvanceCursor;

/**
 * return a mutable pointer to the checkpoint array inside cache.
 *
 * @param cache non-null syntax cache handle
 * @return mutable checkpoint pointer, or null when empty
 */
[[nodiscard]] static SyntaxCheckpoint* cps_of(SyntaxCache* cache) {
    return reinterpret_cast(SyntaxCheckpoint*, byte_buffer_mutable_data(cache->checkpoints));
}

/**
 * return a read-only pointer to the checkpoint array inside cache.
 *
 * @param cache non-null syntax cache handle
 * @return const checkpoint pointer, or null when empty
 */
[[nodiscard]] static const SyntaxCheckpoint* cps_const(const SyntaxCache* cache) {
    return reinterpret_cast(const SyntaxCheckpoint*, byte_buffer_data(cache->checkpoints));
}

/**
 * return the number of stored checkpoints in cache.
 *
 * @param cache non-null syntax cache handle
 * @return count of checkpoint records
 */
[[nodiscard]] static u64 cp_count(const SyntaxCache* cache) {
    return byte_buffer_length(cache->checkpoints) / static_cast(u64, sizeof(SyntaxCheckpoint));
}

/**
 * resize the checkpoint buffer to hold count entries.
 *
 * @param cache non-null syntax cache handle
 * @param count desired number of checkpoint entries
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus cp_resize(SyntaxCache* cache, u64 count) {
    return byte_buffer_resize(
        cache->checkpoints, count * static_cast(u64, sizeof(SyntaxCheckpoint))
    );
}

/**
 * return the index of the first checkpoint whose byte offset exceeds key.
 *
 * @param cache non-null syntax cache handle
 * @param key byte offset search key
 * @return insertion index in [0, cp_count(cache)]
 */
[[nodiscard]] static u64 cp_upper(const SyntaxCache* cache, u64 key) {
    const SyntaxCheckpoint* items = cps_const(cache);
    u64 lo = 0;
    u64 hi = cp_count(cache);
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2U;
        if (items[mid].byte <= key) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/**
 * return the nearest checkpoint at or before key, defaulting to byte zero.
 *
 * @param cache non-null syntax cache handle
 * @param key byte offset search key
 * @return floor checkpoint record
 */
[[nodiscard]] static SyntaxCheckpoint cp_floor(const SyntaxCache* cache, u64 key) {
    u64 upper = cp_upper(cache, key);
    if (upper == 0) {
        return (SyntaxCheckpoint){ .byte = 0, .state = LINE_STATE_DEFAULT, .flags = 0 };
    }
    return cps_const(cache)[upper - 1U];
}

/**
 * insert checkpoint at index while preserving sorted order.
 *
 * @param cache non-null syntax cache handle
 * @param index insertion slot in [0, cp_count(cache)]
 * @param checkpoint record to insert
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus cp_insert(
    SyntaxCache* cache,
    u64 index,
    SyntaxCheckpoint checkpoint
) {
    u64 count = cp_count(cache);
    assert(index <= count);
    TRY(cp_resize(cache, count + 1U));
    SyntaxCheckpoint* items = cps_of(cache);
    core_memmove(
        &items[index + 1U], &items[index], (count - index) * static_cast(u64, sizeof(*items))
    );
    items[index] = checkpoint;
    return STATUS_OK;
}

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
) {
    if (out_cache == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_cache = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    SyntaxCache* cache = nullptr;
    TRY(allocator_new(allocator, SyntaxCache, &cache));
    cache->allocator = allocator;
    cache->kind = kind;
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(syntax_state_table_create(allocator, &cache->states));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &cache->checkpoints));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &cache->collected));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &cache->line_buf));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &cache->span_buf));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &cache->window));
    syntax_cache_reset(cache);
    *out_cache = cache;
    return STATUS_OK;

cleanup:
    syntax_cache_destroy(cache);
    return status;
}

/**
 * release a syntax cache and all internal buffers.
 *
 * @param cache syntax cache handle to destroy, or null for a no-op
 */
void syntax_cache_destroy(SyntaxCache* cache) {
    if (cache == nullptr) {
        return;
    }
    Allocator allocator = cache->allocator;
    syntax_state_table_destroy(cache->states);
    byte_buffer_destroy(cache->checkpoints);
    byte_buffer_destroy(cache->collected);
    byte_buffer_destroy(cache->line_buf);
    byte_buffer_destroy(cache->span_buf);
    byte_buffer_destroy(cache->window);
    allocator_delete(allocator, SyntaxCache, cache);
}

/**
 * drop all interned states and checkpoints so lexing restarts from byte zero.
 *
 * @param cache non-null syntax cache handle
 */
void syntax_cache_reset(SyntaxCache* cache) {
    assert(cache != nullptr);
    state_table_clear(cache->states);
    byte_buffer_clear(cache->checkpoints);
    byte_buffer_clear(cache->collected);
    if (cache->kind == LEXER_PLAIN) {
        cache->dirty = SYNTAX_CLEAN;
    } else {
        cache->dirty = 0;
    }
    cache->want = 0;
}

/**
 * switch the cache lexer kind and reset all cached state.
 *
 * @param cache non-null syntax cache handle
 * @param kind new lexer kind to use
 */
void syntax_cache_set_kind(SyntaxCache* cache, LexerKind kind) {
    assert(cache != nullptr);
    cache->kind = kind;
    syntax_cache_reset(cache);
}

/**
 * return the active lexer kind configured on cache.
 *
 * @param cache non-null syntax cache handle
 * @return configured lexer kind
 */
[[nodiscard]] LexerKind syntax_cache_kind(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->kind;
}

/**
 * return the cumulative number of lines lexed by cache during advance steps.
 *
 * @param cache non-null syntax cache handle
 * @return total lines lexed so far
 */
[[nodiscard]] u64 syntax_cache_lines_lexed(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->lines_lexed;
}

/**
 * bind a non-owning buffer pointer used when receiving BufferObserver notifications.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-owning buffer pointer, or null to unbind
 */
void syntax_cache_bind_buffer(SyntaxCache* cache, const Buffer* buffer) {
    assert(cache != nullptr);
    cache->bound_buffer = buffer;
}

/**
 * return a read-only view of the interned state table owned by cache.
 *
 * @param cache non-null syntax cache handle
 * @return pointer to the cache's internal state table
 */
[[nodiscard]] const StateTable* syntax_cache_state_table(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->states;
}

/**
 * return the current dirty byte offset or SYNTAX_CLEAN when exact.
 *
 * @param cache non-null syntax cache handle
 * @return dirty line start byte offset, or SYNTAX_CLEAN
 */
[[nodiscard]] u64 syntax_cache_dirty(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->dirty;
}

/**
 * return the number of stored checkpoints in cache.
 *
 * @param cache non-null syntax cache handle
 * @return count of checkpoint records
 */
[[nodiscard]] u64 syntax_cache_checkpoint_count(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cp_count(cache);
}

/**
 * return the checkpoint stored at index.
 *
 * @param cache non-null syntax cache handle
 * @param index zero-based index less than syntax_cache_checkpoint_count(cache)
 * @return copy of the checkpoint record
 */
[[nodiscard]] SyntaxCheckpoint syntax_cache_checkpoint_at(const SyntaxCache* cache, u64 index) {
    assert(cache != nullptr);
    assert(index < cp_count(cache));
    return cps_const(cache)[index];
}

/**
 * forward provider want calls to syntax_want.
 *
 * @param context syntax cache pointer stored inside HighlightProvider
 * @param bound exclusive byte offset upper bound
 */
static void provider_want(void* context, u64 bound) {
    syntax_want(static_cast(SyntaxCache*, context), bound);
}

/**
 * forward provider want_all calls to syntax_want_all.
 *
 * @param context syntax cache pointer stored inside HighlightProvider
 */
static void provider_want_all(void* context) {
    syntax_want_all(static_cast(SyntaxCache*, context));
}

/**
 * forward provider has_work calls to syntax_has_work.
 *
 * @param context const syntax cache pointer stored inside HighlightProvider
 * @return true when incremental work remains
 */
[[nodiscard]] static bool provider_has_work(const void* context) {
    return syntax_has_work(static_cast(const SyntaxCache*, context));
}

/**
 * forward provider is_clean calls to syntax_is_clean.
 *
 * @param context const syntax cache pointer stored inside HighlightProvider
 * @return true when all lines are exact
 */
[[nodiscard]] static bool provider_is_clean(const void* context) {
    return syntax_is_clean(static_cast(const SyntaxCache*, context));
}

/**
 * forward provider advance calls to syntax_advance.
 *
 * @param context syntax cache pointer stored inside HighlightProvider
 * @param buffer non-null buffer supplying source bytes
 * @param budget line and monotonic deadline limits
 * @return execution status from syntax_advance
 */
[[nodiscard]] static ExecStatus provider_advance(
    void* context,
    const Buffer* buffer,
    SyntaxBudget budget
) {
    return syntax_advance(static_cast(SyntaxCache*, context), buffer, budget);
}

/**
 * forward provider collect calls to syntax_collect.
 *
 * @param context syntax cache pointer stored inside HighlightProvider
 * @param buffer non-null buffer supplying source bytes
 * @param range half-open byte range to collect spans for
 * @return status and borrowed span slice
 */
[[nodiscard]] static HighlightCollectResult provider_collect(
    void* context,
    const Buffer* buffer,
    ByteRange range
) {
    SyntaxRangeSpec spec = { .top = range.start.raw, .bound = range.end.raw };
    const SyntaxSpan* spans = nullptr;
    u64 count = 0;
    ExecStatus status =
        syntax_collect(static_cast(SyntaxCache*, context), buffer, spec, &spans, &count);
    return (HighlightCollectResult){ .status = status, .spans = spans, .count = count };
}

/**
 * forward provider reset calls to syntax_cache_reset.
 *
 * @param context syntax cache pointer stored inside HighlightProvider
 */
static void provider_reset(void* context) {
    syntax_cache_reset(static_cast(SyntaxCache*, context));
}

static const HighlightProviderVtable SYNTAX_PROVIDER_VTABLE = {
    .want = provider_want,
    .want_all = provider_want_all,
    .has_work = provider_has_work,
    .is_clean = provider_is_clean,
    .advance = provider_advance,
    .collect = provider_collect,
    .reset = provider_reset,
};

/**
 * adapt cache to the generic HighlightProvider interface.
 *
 * @param cache non-null syntax cache handle remaining live while provider is used
 * @return highlight provider view bound to cache
 */
[[nodiscard]] HighlightProvider syntax_cache_as_provider(SyntaxCache* cache) {
    assert(cache != nullptr);
    return (HighlightProvider){ .vtable = &SYNTAX_PROVIDER_VTABLE, .context = cache };
}

/**
 * forward buffer change notifications to syntax_on_changes using the bound buffer.
 *
 * @param context syntax cache pointer stored inside BufferObserver
 * @param changes non-null change set applied to the bound buffer
 */
static void observer_on_changes(void* context, const ChangeSet* changes) {
    SyntaxCache* cache = static_cast(SyntaxCache*, context);
    if (cache->bound_buffer == nullptr) {
        return;
    }
    static_cast(void, syntax_on_changes(cache, cache->bound_buffer, changes));
}

/**
 * forward buffer undo notifications to syntax_on_undo_steps using the bound buffer.
 *
 * @param context syntax cache pointer stored inside BufferObserver
 * @param steps undo step sequence applied to the bound buffer
 * @param count number of entries in steps
 */
static void observer_on_undo_steps(void* context, const UndoStep* steps, u64 count) {
    SyntaxCache* cache = static_cast(SyntaxCache*, context);
    if (cache->bound_buffer == nullptr) {
        return;
    }
    static_cast(void, syntax_on_undo_steps(cache, cache->bound_buffer, steps, count));
}

static const BufferObserverVtable SYNTAX_OBSERVER_VTABLE = {
    .on_changes = observer_on_changes,
    .on_undo_steps = observer_on_undo_steps,
    .on_saved = nullptr,
};

/**
 * adapt cache to BufferObserver, binding buffer for subsequent change callbacks.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-owning buffer pointer paired with cache
 * @return buffer observer view forwarding buffer edits and undo steps to cache
 */
[[nodiscard]] BufferObserver syntax_cache_as_observer(SyntaxCache* cache, const Buffer* buffer) {
    assert(cache != nullptr);
    cache->bound_buffer = buffer;
    return (BufferObserver){ .vtable = &SYNTAX_OBSERVER_VTABLE, .context = cache };
}

/**
 * detect a lexer for path using up to SYNTAX_SHEBANG_MAX bytes from the first line of buffer.
 *
 * @param buffer non-null buffer to inspect
 * @param path file path or basename slice
 * @return detected lexer kind
 */
[[nodiscard]] LexerKind syntax_detect(const Buffer* buffer, ByteSlice path) {
    assert(buffer != nullptr);
    u8 head[SYNTAX_SHEBANG_MAX];
    u64 length = min_u64(buffer_total_bytes(buffer), SYNTAX_SHEBANG_MAX);
    if (length == 0 || buffer_read(buffer, 0, length, head) != STATUS_OK) {
        return lexer_detect(path, slice_empty());
    }
    u64 end = 0;
    while (end < length && head[end] != '\n') {
        end += 1U;
    }
    return lexer_detect(path, slice_from_parts(head, end));
}

/**
 * request that every line starting before bound become exact without lowering the demand.
 *
 * @param cache non-null syntax cache handle
 * @param bound exclusive byte offset upper bound
 */
void syntax_want(SyntaxCache* cache, u64 bound) {
    assert(cache != nullptr);
    cache->want = max_u64(cache->want, bound);
}

/**
 * request that every line in the buffer become exact.
 *
 * @param cache non-null syntax cache handle
 */
void syntax_want_all(SyntaxCache* cache) {
    assert(cache != nullptr);
    cache->want = SYNTAX_CLEAN;
}

/**
 * report whether incremental lexing has remaining work before the requested bound.
 *
 * @param cache non-null syntax cache handle
 * @return true when cache is not plain and dirty precedes want
 */
[[nodiscard]] bool syntax_has_work(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->kind != LEXER_PLAIN && cache->dirty != SYNTAX_CLEAN && cache->dirty < cache->want;
}

/**
 * report whether all checkpoints and lines are exact.
 *
 * @param cache non-null syntax cache handle
 * @return true when dirty equals SYNTAX_CLEAN
 */
[[nodiscard]] bool syntax_is_clean(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->dirty == SYNTAX_CLEAN;
}

/**
 * return the pre-step start offset for change entry index.
 *
 * @param view change step view with direction flag
 * @param index zero-based change entry index
 * @return pre-step byte offset
 */
[[nodiscard]] static u64 step_old_pos(const StepView* view, u64 index) {
    if (view->inverse) {
        return view->new_starts[index];
    }
    return view->items[index].pos;
}

/**
 * return the pre-step replaced length for change entry index.
 *
 * @param view change step view with direction flag
 * @param index zero-based change entry index
 * @return pre-step byte length
 */
[[nodiscard]] static u64 step_old_len(const StepView* view, u64 index) {
    if (view->inverse) {
        return view->items[index].inserted_len;
    }
    return view->items[index].deleted_len;
}

/**
 * return the post-step start offset for change entry index.
 *
 * @param view change step view with direction flag
 * @param index zero-based change entry index
 * @return post-step byte offset
 */
[[nodiscard]] static u64 step_new_pos(const StepView* view, u64 index) {
    if (view->inverse) {
        return view->items[index].pos;
    }
    return view->new_starts[index];
}

/**
 * return the post-step inserted length for change entry index.
 *
 * @param view change step view with direction flag
 * @param index zero-based change entry index
 * @return post-step byte length
 */
[[nodiscard]] static u64 step_new_len(const StepView* view, u64 index) {
    if (view->inverse) {
        return view->items[index].deleted_len;
    }
    return view->items[index].inserted_len;
}

/**
 * remap checkpoints and update dirty and want bounds across one change step.
 *
 * @param cache non-null syntax cache handle
 * @param changes non-null change set describing the step
 * @param inverse true when applying the step backward for undo
 */
static void apply_step(SyntaxCache* cache, const ChangeSet* changes, bool inverse) {
    StepView view = {
        .items = change_set_items(changes),
        .new_starts = change_set_new_starts(changes),
        .count = change_set_count(changes),
        .inverse = inverse,
    };
    if (view.count == 0) {
        return;
    }
    u64 last = view.count - 1U;
    u64 first = step_old_pos(&view, 0);
    u64 last_end = step_old_pos(&view, last) + step_old_len(&view, last);
    u64 new_last_end = step_new_pos(&view, last) + step_new_len(&view, last);
    u64 dirty_old = cache->dirty;
    bool was_clean = dirty_old == SYNTAX_CLEAN;
    SyntaxCheckpoint* items = cps_of(cache);
    u64 count = cp_count(cache);
    u64 kept = 0;
    for (u64 index = 0; index < count; index += 1U) {
        SyntaxCheckpoint checkpoint = items[index];
        bool exact = checkpoint.byte <= dirty_old;
        if (checkpoint.byte <= first) {
            if (!exact) {
                continue;
            }
        } else if (checkpoint.byte < last_end) {
            continue;
        } else {
            if (exact && !was_clean) {
                continue;
            }
            if (checkpoint.byte == last_end) {
                checkpoint.flags |= SYNTAX_CP_VERIFY;
            }
            checkpoint.byte = new_last_end + (checkpoint.byte - last_end);
        }
        if (kept > 0 && items[kept - 1U].byte >= checkpoint.byte) {
            continue;
        }
        items[kept] = checkpoint;
        kept += 1U;
    }
    static_cast(void, cp_resize(cache, kept));
    cache->dirty = min_u64(dirty_old, first);
    if (was_clean) {
        cache->want = SYNTAX_CLEAN;
    } else if (cache->want != SYNTAX_CLEAN) {
        if (inverse) {
            cache->want = change_map_pos_inverse(changes, cache->want, ASSOC_AFTER);
        } else {
            cache->want = change_map_pos(changes, cache->want, ASSOC_AFTER);
        }
    }
}

/**
 * drop out-of-range or unaligned checkpoints and snap dirty back to its line start.
 *
 * @param cache non-null syntax cache handle
 * @param buffer non-null buffer reflecting post-edit contents
 * @return execution status; STATUS_OK on success, or a buffer read or lookup error
 */
[[nodiscard]] static ExecStatus finalize_edit(SyntaxCache* cache, const Buffer* buffer) {
    u64 total = buffer_total_bytes(buffer);
    SyntaxCheckpoint* items = cps_of(cache);
    u64 count = cp_count(cache);
    u64 kept = 0;
    for (u64 index = 0; index < count; index += 1U) {
        SyntaxCheckpoint checkpoint = items[index];
        if (checkpoint.byte > total) {
            continue;
        }
        if ((checkpoint.flags & SYNTAX_CP_VERIFY) != 0) {
            u8 prev = 0;
            TRY(buffer_read(buffer, checkpoint.byte - 1U, 1, &prev));
            if (prev != '\n') {
                continue;
            }
            checkpoint.flags &= ~SYNTAX_CP_VERIFY;
        }
        items[kept] = checkpoint;
        kept += 1U;
    }
    TRY(cp_resize(cache, kept));
    if (cache->dirty != SYNTAX_CLEAN && cache->dirty > 0) {
        u64 line = 0;
        u64 line_start = 0;
        TRY(buffer_byte_to_line(buffer, min_u64(cache->dirty, total), &line, &line_start));
        cache->dirty = line_start;
    }
    return STATUS_OK;
}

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
) {
    assert(cache != nullptr);
    assert(buffer != nullptr);
    assert(changes != nullptr);
    if (cache->kind == LEXER_PLAIN || change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    apply_step(cache, changes, false);
    return finalize_edit(cache, buffer);
}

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
) {
    assert(cache != nullptr);
    assert(buffer != nullptr);
    assert(steps != nullptr || count == 0);
    if (cache->kind == LEXER_PLAIN || count == 0) {
        return STATUS_OK;
    }
    for (u64 index = 0; index < count; index += 1U) {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buffer), steps[index].node_id);
        apply_step(cache, undo_node_changes(node), steps[index].is_inverse);
    }
    return finalize_edit(cache, buffer);
}

/**
 * ensure line, token span, and read window scratch buffers are allocated.
 *
 * @param cache non-null syntax cache handle
 * @return execution status; STATUS_OK on success, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] static ExecStatus ensure_scratch(SyntaxCache* cache) {
    TRY(byte_buffer_reserve(cache->line_buf, static_cast(u64, LEX_LINE_MAX) + 1U));
    TRY(byte_buffer_resize(
        cache->span_buf, static_cast(u64, LEX_SPANS_MAX) * static_cast(u64, sizeof(TokenSpan))
    ));
    return byte_buffer_resize(cache->window, READ_WINDOW);
}

/**
 * initialize a sequential buffered line reader positioned at start.
 *
 * @param reader non-null line reader to initialize
 * @param cache non-null cache supplying scratch buffers
 * @param buffer non-null source buffer
 * @param start starting byte offset within buffer
 */
static void reader_init(LineReader* reader, SyntaxCache* cache, const Buffer* buffer, u64 start) {
    *reader = (LineReader){
        .cache = cache,
        .buffer = buffer,
        .total = buffer_total_bytes(buffer),
        .pos = start,
    };
}

/**
 * fill the read window starting at from.
 *
 * @param reader non-null line reader
 * @param from starting byte offset inside the buffer
 * @return execution status; STATUS_OK on success, or a buffer read error
 */
[[nodiscard]] static ExecStatus reader_refill(LineReader* reader, u64 from) {
    u64 length = min_u64(READ_WINDOW, reader->total - from);
    TRY(buffer_read(reader->buffer, from, length, byte_buffer_mutable_data(reader->cache->window)));
    reader->win_base = from;
    reader->win_len = length;
    return STATUS_OK;
}

/**
 * append up to the line buffer cap from chunk into line_buf.
 *
 * @param line_buf non-null scratch line buffer
 * @param chunk source byte chunk
 * @param take number of bytes available from chunk
 * @return execution status; STATUS_OK on success, or an append error
 */
[[nodiscard]] static ExecStatus line_keep(ByteBuffer* line_buf, const u8* chunk, u64 take) {
    u64 room = static_cast(u64, LEX_LINE_MAX) + 1U - byte_buffer_length(line_buf);
    u64 copy = min_u64(take, room);
    if (copy == 0) {
        return STATUS_OK;
    }
    return byte_buffer_append(line_buf, slice_from_parts(chunk, copy));
}

/**
 * compute the UTF-8-aligned prefix length passed to the lexer for a line.
 *
 * @param line_buf scratch buffer holding the line prefix
 * @param full_len full byte length of the line excluding LF
 * @return byte length bounded by LEX_LINE_MAX on a code point boundary
 */
[[nodiscard]] static u32 lex_len_of(const ByteBuffer* line_buf, u64 full_len) {
    if (full_len <= LEX_LINE_MAX) {
        return narrow_u32(full_len);
    }
    const u8* bytes = byte_buffer_data(line_buf);
    u32 length = LEX_LINE_MAX;
    for (u32 back = 0; back < UTF8_BACKOFF_MAX && length > 0; back += 1U) {
        if ((bytes[length] & 0xC0U) != 0x80U) {
            break;
        }
        length -= 1U;
    }
    return length;
}

/**
 * read the next line from reader into cache->line_buf and populate info.
 *
 * @param reader non-null line reader
 * @param info non-null output describing the line offsets and lexed length
 * @return execution status; STATUS_OK on success, or a buffer read or scratch error
 */
[[nodiscard]] static ExecStatus reader_next(LineReader* reader, LineInfo* info) {
    ByteBuffer* line_buf = reader->cache->line_buf;
    byte_buffer_clear(line_buf);
    u64 scan = reader->pos;
    bool found_lf = false;
    while (scan < reader->total && !found_lf) {
        if (scan < reader->win_base || scan >= reader->win_base + reader->win_len) {
            TRY(reader_refill(reader, scan));
        }
        u64 avail = reader->win_base + reader->win_len - scan;
        const u8* chunk = byte_buffer_data(reader->cache->window) + (scan - reader->win_base);
        u64 take = avail;
        u64 index = 0;
        if (slice_find_byte(slice_from_parts(chunk, avail), '\n', &index)) {
            take = index;
            found_lf = true;
        }
        TRY(line_keep(line_buf, chunk, take));
        scan += take;
    }
    info->start = reader->pos;
    info->full_len = scan - reader->pos;
    info->lex_len = lex_len_of(line_buf, info->full_len);
    if (found_lf) {
        reader->pos = scan + 1U;
    } else {
        reader->pos = scan;
        reader->done = true;
    }
    return STATUS_OK;
}

/**
 * read and lex the next line from reader into out.
 *
 * @param cache non-null syntax cache handle
 * @param reader non-null line reader
 * @param incoming lexer state at the start of the line
 * @param info non-null output receiving line metadata
 * @param out non-null output receiving token spans and outgoing state
 * @return execution status; STATUS_OK on success, or a read or lex error
 */
[[nodiscard]] static ExecStatus lex_next(
    SyntaxCache* cache,
    LineReader* reader,
    LineState incoming,
    LineInfo* info,
    LexOut* out
) {
    TRY(reader_next(reader, info));
    TokenSpan* span_mem = reinterpret_cast(TokenSpan*, byte_buffer_mutable_data(cache->span_buf));
    *out = (LexOut){ .spans = span_mem, .cap = LEX_SPANS_MAX };
    ByteSlice line = slice_from_parts(byte_buffer_data(cache->line_buf), info->lex_len);
    return lex_line(cache->kind, cache->states, incoming, line, out);
}

/**
 * clamp checkpoints and dirty offset to total buffer bytes.
 *
 * @param cache non-null syntax cache handle
 * @param total current buffer byte length
 */
static void clamp_to_buffer(SyntaxCache* cache, u64 total) {
    u64 count = cp_count(cache);
    while (count > 0 && cps_const(cache)[count - 1U].byte > total) {
        count -= 1U;
    }
    static_cast(void, cp_resize(cache, count));
    if (cache->dirty != SYNTAX_CLEAN) {
        cache->dirty = min_u64(cache->dirty, total);
    }
}

/**
 * report whether the incremental advance budget has been exhausted.
 *
 * @param budget line and monotonic deadline limits
 * @param fresh_lines count of newly lexed lines in this advance call
 * @return true when at least one fresh line was lexed and a cap was reached
 */
[[nodiscard]] static bool budget_spent(SyntaxBudget budget, u64 fresh_lines) {
    if (fresh_lines == 0) {
        return false;
    }
    if (fresh_lines >= budget.max_lines) {
        return true;
    }
    return budget.deadline_ns != 0 && (fresh_lines & DEADLINE_CHECK_MASK) == 0
           && fs_monotonic_ns() >= budget.deadline_ns;
}

/**
 * reconcile checkpoint state, record new checkpoints, and check advance stop conditions.
 *
 * @param cache non-null syntax cache handle
 * @param cursor mutable advance cursor state
 * @param line_start byte offset of the upcoming line
 * @param budget line and monotonic deadline limits
 * @param should_stop non-null output set when the advance loop must return STATUS_OK
 * @return execution status; STATUS_OK on success, or an allocation error while inserting a
 * checkpoint
 */
[[nodiscard]] static ExecStatus advance_checkpoint_step(
    SyntaxCache* cache,
    AdvanceCursor* cursor,
    u64 line_start,
    SyntaxBudget budget,
    bool* should_stop
) {
    *should_stop = false;
    while (cursor->next_idx < cp_count(cache)) {
        if (cps_const(cache)[cursor->next_idx].byte >= line_start) {
            break;
        }
        cursor->next_idx += 1U;
    }
    bool at_cp =
        cursor->next_idx < cp_count(cache) && cps_const(cache)[cursor->next_idx].byte == line_start;
    if (at_cp) {
        SyntaxCheckpoint* checkpoint = &cps_of(cache)[cursor->next_idx];
        if (line_start <= cache->dirty) {
            cursor->since_cp = 0;
        } else if (line_state_eq(checkpoint->state, cursor->state)) {
            cache->dirty = SYNTAX_CLEAN;
            *should_stop = true;
            return STATUS_OK;
        } else {
            checkpoint->state = cursor->state;
            checkpoint->flags = 0;
            cache->dirty = line_start;
            cursor->since_cp = 0;
        }
        cursor->next_idx += 1U;
    }
    bool stop = line_start >= cache->want || budget_spent(budget, cursor->fresh_lines);
    bool save = !at_cp && line_start > cache->dirty
                && (cursor->since_cp >= SYNTAX_CHECKPOINT_LINES || stop);
    if (save) {
        SyntaxCheckpoint checkpoint = { .byte = line_start, .state = cursor->state, .flags = 0 };
        TRY(cp_insert(cache, cursor->next_idx, checkpoint));
        cursor->next_idx += 1U;
        cache->dirty = line_start;
        cursor->since_cp = 0;
    }
    *should_stop = stop;
    return STATUS_OK;
}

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
) {
    assert(cache != nullptr);
    assert(buffer != nullptr);
    if (!syntax_has_work(cache)) {
        return STATUS_OK;
    }
    clamp_to_buffer(cache, buffer_total_bytes(buffer));
    TRY(ensure_scratch(cache));
    SyntaxCheckpoint entry = cp_floor(cache, cache->dirty);
    AdvanceCursor cursor = {
        .entry_byte = entry.byte,
        .next_idx = cp_upper(cache, entry.byte),
        .dirty_at_entry = cache->dirty,
        .state = entry.state,
    };
    LineReader reader = { 0 };
    reader_init(&reader, cache, buffer, entry.byte);
    for (;;) {
        u64 line_start = reader.pos;
        if (line_start > cursor.entry_byte) {
            bool should_stop = false;
            TRY(advance_checkpoint_step(cache, &cursor, line_start, budget, &should_stop));
            if (should_stop) {
                return STATUS_OK;
            }
        }
        if (line_start >= cursor.dirty_at_entry) {
            cursor.fresh_lines += 1U;
        }
        LexOut out = { 0 };
        LineInfo info = { 0 };
        TRY(lex_next(cache, &reader, cursor.state, &info, &out));
        cursor.state = out.state;
        cache->lines_lexed += 1U;
        cursor.since_cp += 1U;
        if (reader.done) {
            cache->dirty = SYNTAX_CLEAN;
            return STATUS_OK;
        }
    }
}

/**
 * count the number of line breaks between byte offsets from and to.
 *
 * @param buffer non-null source buffer
 * @param from starting byte offset
 * @param to ending byte offset at or after from
 * @param out_lines non-null output receiving line delta
 * @return execution status; STATUS_OK on success, or a buffer lookup error
 */
[[nodiscard]] static ExecStatus lines_between(
    const Buffer* buffer,
    u64 from,
    u64 to,
    u64* out_lines
) {
    u64 from_line = 0;
    u64 to_line = 0;
    TRY(buffer_byte_to_line(buffer, from, &from_line, nullptr));
    TRY(buffer_byte_to_line(buffer, to, &to_line, nullptr));
    *out_lines = to_line - from_line;
    return STATUS_OK;
}

/**
 * convert line-relative token spans into buffer-relative SyntaxSpan entries in cache->collected.
 *
 * @param cache non-null syntax cache handle
 * @param line_start byte offset of the lexed line
 * @param out non-null lex output containing line-relative token spans
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus append_spans(
    SyntaxCache* cache,
    u64 line_start,
    const LexOut* out
) {
    for (u32 index = 0; index < out->count; index += 1U) {
        SyntaxSpan span = {
            .start = line_start + out->spans[index].start,
            .end = line_start + out->spans[index].end,
            .kind = out->spans[index].kind,
        };
        ByteSlice span_slice =
            slice_from_parts(reinterpret_cast(const u8*, &span), static_cast(u64, sizeof(span)));
        TRY(byte_buffer_append(cache->collected, span_slice));
    }
    return STATUS_OK;
}

/**
 * collect styled spans for lines starting in [range.top, range.bound).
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
) {
    assert(cache != nullptr);
    assert(buffer != nullptr);
    assert(out_spans != nullptr);
    assert(out_count != nullptr);
    byte_buffer_clear(cache->collected);
    *out_spans = nullptr;
    *out_count = 0;
    u64 total = buffer_total_bytes(buffer);
    if (cache->kind == LEXER_PLAIN) {
        return STATUS_OK;
    }
    if (range.top > total || range.bound <= range.top) {
        return STATUS_OK;
    }
    SyntaxCheckpoint entry = cp_floor(cache, range.top);
    u64 gap = 0;
    TRY(lines_between(buffer, min_u64(entry.byte, total), range.top, &gap));
    if (gap > SYNTAX_LOOKBACK_LINES) {
        return STATUS_OK;
    }
    TRY(ensure_scratch(cache));
    LineReader reader = { 0 };
    reader_init(&reader, cache, buffer, min_u64(entry.byte, total));
    LineState state = entry.state;
    while (reader.pos < range.bound) {
        LexOut out = { 0 };
        LineInfo info = { 0 };
        TRY(lex_next(cache, &reader, state, &info, &out));
        state = out.state;
        if (info.start >= range.top) {
            TRY(append_spans(cache, info.start, &out));
        }
        if (reader.done) {
            break;
        }
    }
    *out_spans = reinterpret_cast(const SyntaxSpan*, byte_buffer_data(cache->collected));
    *out_count = byte_buffer_length(cache->collected) / static_cast(u64, sizeof(SyntaxSpan));
    return STATUS_OK;
}
