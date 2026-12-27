/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#include "syntax/syntax.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/state_table.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t READ_WINDOW = 32768;
constexpr uint64_t DEADLINE_CHECK_MASK = 15;
constexpr uint32_t UTF8_BACKOFF_MAX = 3;

typedef struct {
    SyntaxCache* cache;
    const Buffer* buf;
    uint64_t total;
    uint64_t win_base;
    uint64_t win_len;
    uint64_t pos;
    bool done;
} LineReader;

typedef struct {
    uint64_t start;
    uint64_t full_len;
    uint32_t lex_len;
} LineInfo;

typedef struct {
    const Change* items;
    const uint64_t* new_starts;
    uint64_t count;
    bool inverse;
} StepView;

static SyntaxCheckpoint* cps_of(SyntaxCache* cache) {
    return (SyntaxCheckpoint*)cache->checkpoints.data;
}

static uint64_t cp_count(const SyntaxCache* cache) {
    return cache->checkpoints.len / (uint64_t)sizeof(SyntaxCheckpoint);
}

static uint64_t cp_upper(const SyntaxCache* cache, uint64_t key) {
    const SyntaxCheckpoint* items = (const SyntaxCheckpoint*)cache->checkpoints.data;
    uint64_t lo = 0;
    uint64_t hi = cp_count(cache);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (items[mid].byte <= key) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static SyntaxCheckpoint cp_floor(const SyntaxCache* cache, uint64_t key) {
    uint64_t upper = cp_upper(cache, key);
    if (upper == 0) {
        return (SyntaxCheckpoint){ .byte = 0, .state = LINE_STATE_DEFAULT, .flags = 0 };
    }
    return ((const SyntaxCheckpoint*)cache->checkpoints.data)[upper - 1U];
}

static ExecStatus cp_insert(SyntaxCache* cache, uint64_t idx, SyntaxCheckpoint cp) {
    uint64_t count = cp_count(cache);
    assert(idx <= count);
    ExecStatus st =
        heap_buf_resize(&cache->checkpoints, (count + 1U) * (uint64_t)sizeof(SyntaxCheckpoint));
    if (st != STATUS_OK) {
        return st;
    }
    SyntaxCheckpoint* items = cps_of(cache);
    core_memmove(&items[idx + 1U], &items[idx], (count - idx) * (uint64_t)sizeof(*items));
    items[idx] = cp;
    return STATUS_OK;
}

void syntax_cache_init(SyntaxCache* cache, LexerKind kind) {
    assert(cache != nullptr);
    *cache = (SyntaxCache){ .kind = kind };
    state_table_init(&cache->states);
    heap_buf_init(&cache->checkpoints);
    heap_buf_init(&cache->collected);
    heap_buf_init(&cache->line_buf);
    heap_buf_init(&cache->span_buf);
    heap_buf_init(&cache->window);
    syntax_cache_reset(cache);
}

void syntax_cache_destroy(SyntaxCache* cache) {
    assert(cache != nullptr);
    state_table_destroy(&cache->states);
    heap_buf_destroy(&cache->checkpoints);
    heap_buf_destroy(&cache->collected);
    heap_buf_destroy(&cache->line_buf);
    heap_buf_destroy(&cache->span_buf);
    heap_buf_destroy(&cache->window);
}

void syntax_cache_reset(SyntaxCache* cache) {
    assert(cache != nullptr);
    state_table_clear(&cache->states);
    cache->checkpoints.len = 0;
    cache->collected.len = 0;
    cache->dirty = cache->kind == LEXER_PLAIN ? SYNTAX_CLEAN : 0;
    cache->want = 0;
}

void syntax_cache_set_kind(SyntaxCache* cache, LexerKind kind) {
    assert(cache != nullptr);
    cache->kind = kind;
    syntax_cache_reset(cache);
}

LexerKind syntax_detect(const Buffer* buf, ByteSlice path) {
    assert(buf != nullptr);
    uint8_t head[SYNTAX_SHEBANG_MAX];
    uint64_t len = min_u64(buffer_total_bytes(buf), SYNTAX_SHEBANG_MAX);
    if (len == 0 || buffer_read(buf, 0, len, head) != STATUS_OK) {
        return lexer_detect(path, slice_empty());
    }
    uint64_t end = 0;
    while (end < len && head[end] != '\n') {
        end += 1U;
    }
    return lexer_detect(path, slice_from_parts(head, end));
}

void syntax_want(SyntaxCache* cache, uint64_t bound) {
    assert(cache != nullptr);
    cache->want = max_u64(cache->want, bound);
}

void syntax_want_all(SyntaxCache* cache) {
    assert(cache != nullptr);
    cache->want = SYNTAX_CLEAN;
}

bool syntax_has_work(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->kind != LEXER_PLAIN && cache->dirty != SYNTAX_CLEAN && cache->dirty < cache->want;
}

bool syntax_is_clean(const SyntaxCache* cache) {
    assert(cache != nullptr);
    return cache->dirty == SYNTAX_CLEAN;
}

static uint64_t step_old_pos(const StepView* v, uint64_t i) {
    return v->inverse ? v->new_starts[i] : v->items[i].pos;
}

static uint64_t step_old_len(const StepView* v, uint64_t i) {
    return v->inverse ? v->items[i].inserted_len : v->items[i].deleted_len;
}

static uint64_t step_new_pos(const StepView* v, uint64_t i) {
    return v->inverse ? v->items[i].pos : v->new_starts[i];
}

static uint64_t step_new_len(const StepView* v, uint64_t i) {
    return v->inverse ? v->items[i].deleted_len : v->items[i].inserted_len;
}

static void apply_step(SyntaxCache* cache, const ChangeSet* changes, bool inverse) {
    StepView v = {
        .items = change_set_items(changes),
        .new_starts = change_set_new_starts(changes),
        .count = change_set_count(changes),
        .inverse = inverse,
    };
    if (v.count == 0) {
        return;
    }
    uint64_t last = v.count - 1U;
    uint64_t first = step_old_pos(&v, 0);
    uint64_t last_end = step_old_pos(&v, last) + step_old_len(&v, last);
    uint64_t new_last_end = step_new_pos(&v, last) + step_new_len(&v, last);
    uint64_t dirty_old = cache->dirty;
    bool was_clean = dirty_old == SYNTAX_CLEAN;
    SyntaxCheckpoint* items = cps_of(cache);
    uint64_t count = cp_count(cache);
    uint64_t kept = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        SyntaxCheckpoint cp = items[i];
        bool exact = cp.byte <= dirty_old;
        if (cp.byte <= first) {
            if (!exact) {
                continue;
            }
        } else if (cp.byte < last_end) {
            continue;
        } else {
            if (exact && !was_clean) {
                continue;
            }
            if (cp.byte == last_end) {
                cp.flags |= SYNTAX_CP_VERIFY;
            }
            cp.byte = new_last_end + (cp.byte - last_end);
        }
        if (kept > 0 && items[kept - 1U].byte >= cp.byte) {
            continue;
        }
        items[kept] = cp;
        kept += 1U;
    }
    cache->checkpoints.len = kept * (uint64_t)sizeof(SyntaxCheckpoint);
    cache->dirty = min_u64(dirty_old, first);
    if (was_clean) {
        cache->want = SYNTAX_CLEAN;
    } else if (cache->want != SYNTAX_CLEAN) {
        cache->want = inverse ? change_map_pos_inverse(changes, cache->want, ASSOC_AFTER)
                              : change_map_pos(changes, cache->want, ASSOC_AFTER);
    }
}

static ExecStatus finalize_edit(SyntaxCache* cache, const Buffer* buf) {
    uint64_t total = buffer_total_bytes(buf);
    SyntaxCheckpoint* items = cps_of(cache);
    uint64_t count = cp_count(cache);
    uint64_t kept = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        SyntaxCheckpoint cp = items[i];
        if (cp.byte > total) {
            continue;
        }
        if ((cp.flags & SYNTAX_CP_VERIFY) != 0) {
            uint8_t prev = 0;
            ExecStatus st = buffer_read(buf, cp.byte - 1U, 1, &prev);
            if (st != STATUS_OK) {
                return st;
            }
            if (prev != '\n') {
                continue;
            }
            cp.flags &= ~SYNTAX_CP_VERIFY;
        }
        items[kept] = cp;
        kept += 1U;
    }
    cache->checkpoints.len = kept * (uint64_t)sizeof(SyntaxCheckpoint);
    if (cache->dirty != SYNTAX_CLEAN && cache->dirty > 0) {
        uint64_t line = 0;
        uint64_t line_start = 0;
        ExecStatus st = buffer_byte_to_line(buf, min_u64(cache->dirty, total), &line, &line_start);
        if (st != STATUS_OK) {
            return st;
        }
        cache->dirty = line_start;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus syntax_on_changes(
    SyntaxCache* cache,
    const Buffer* buf,
    const ChangeSet* changes
) {
    assert(cache != nullptr);
    assert(buf != nullptr);
    assert(changes != nullptr);
    if (cache->kind == LEXER_PLAIN || change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    apply_step(cache, changes, false);
    return finalize_edit(cache, buf);
}

[[nodiscard]] ExecStatus syntax_on_undo_steps(
    SyntaxCache* cache,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
) {
    assert(cache != nullptr);
    assert(buf != nullptr);
    assert(steps != nullptr || count == 0);
    if (cache->kind == LEXER_PLAIN || count == 0) {
        return STATUS_OK;
    }
    for (uint64_t i = 0; i < count; i += 1U) {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), steps[i].node_id);
        apply_step(cache, undo_node_changes(node), steps[i].is_inverse);
    }
    return finalize_edit(cache, buf);
}

static ExecStatus ensure_scratch(SyntaxCache* cache) {
    ExecStatus st = heap_buf_reserve(&cache->line_buf, (uint64_t)LEX_LINE_MAX + 1U);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_resize(&cache->span_buf, (uint64_t)LEX_SPANS_MAX * sizeof(TokenSpan));
    if (st != STATUS_OK) {
        return st;
    }
    return heap_buf_resize(&cache->window, READ_WINDOW);
}

static void reader_init(LineReader* r, SyntaxCache* cache, const Buffer* buf, uint64_t start) {
    *r = (LineReader){
        .cache = cache,
        .buf = buf,
        .total = buffer_total_bytes(buf),
        .pos = start,
    };
}

static ExecStatus reader_refill(LineReader* r, uint64_t from) {
    uint64_t len = min_u64(READ_WINDOW, r->total - from);
    ExecStatus st = buffer_read(r->buf, from, len, r->cache->window.data);
    if (st != STATUS_OK) {
        return st;
    }
    r->win_base = from;
    r->win_len = len;
    return STATUS_OK;
}

static void line_keep(HeapBuf* line, const uint8_t* chunk, uint64_t take) {
    uint64_t room = (uint64_t)LEX_LINE_MAX + 1U - line->len;
    uint64_t copy = min_u64(take, room);
    core_memcpy(line->data + line->len, chunk, copy);
    line->len += copy;
}

static uint32_t lex_len_of(const HeapBuf* line, uint64_t full_len) {
    if (full_len <= LEX_LINE_MAX) {
        return u32_from_u64(full_len);
    }
    uint32_t len = LEX_LINE_MAX;
    for (uint32_t back = 0; back < UTF8_BACKOFF_MAX && len > 0; back += 1U) {
        if ((line->data[len] & 0xC0U) != 0x80U) {
            break;
        }
        len -= 1U;
    }
    return len;
}

static ExecStatus reader_next(LineReader* r, LineInfo* info) {
    HeapBuf* line = &r->cache->line_buf;
    line->len = 0;
    uint64_t scan = r->pos;
    bool found_lf = false;
    while (scan < r->total && !found_lf) {
        if (scan < r->win_base || scan >= r->win_base + r->win_len) {
            ExecStatus st = reader_refill(r, scan);
            if (st != STATUS_OK) {
                return st;
            }
        }
        uint64_t avail = r->win_base + r->win_len - scan;
        const uint8_t* chunk = r->cache->window.data + (scan - r->win_base);
        uint64_t take = avail;
        uint64_t idx = 0;
        if (slice_find_byte(slice_from_parts(chunk, avail), '\n', &idx)) {
            take = idx;
            found_lf = true;
        }
        line_keep(line, chunk, take);
        scan += take;
    }
    info->start = r->pos;
    info->full_len = scan - r->pos;
    info->lex_len = lex_len_of(line, info->full_len);
    if (found_lf) {
        r->pos = scan + 1U;
    } else {
        r->pos = scan;
        r->done = true;
    }
    return STATUS_OK;
}

static ExecStatus lex_next(
    SyntaxCache* cache,
    LineReader* r,
    LineState in,
    LineInfo* info,
    LexOut* out
) {
    ExecStatus st = reader_next(r, info);
    if (st != STATUS_OK) {
        return st;
    }
    *out = (LexOut){ .spans = (TokenSpan*)cache->span_buf.data, .cap = LEX_SPANS_MAX };
    return lex_line(
        cache->kind, &cache->states, in, slice_from_parts(cache->line_buf.data, info->lex_len), out
    );
}

static void clamp_to_buffer(SyntaxCache* cache, uint64_t total) {
    uint64_t count = cp_count(cache);
    while (count > 0 && cps_of(cache)[count - 1U].byte > total) {
        count -= 1U;
    }
    cache->checkpoints.len = count * (uint64_t)sizeof(SyntaxCheckpoint);
    if (cache->dirty != SYNTAX_CLEAN) {
        cache->dirty = min_u64(cache->dirty, total);
    }
}

static bool budget_spent(SyntaxBudget budget, uint64_t fresh_lines) {
    if (fresh_lines == 0) {
        return false;
    }
    if (fresh_lines >= budget.max_lines) {
        return true;
    }
    return budget.deadline_ns != 0 && (fresh_lines & DEADLINE_CHECK_MASK) == 0
           && fs_monotonic_ns() >= budget.deadline_ns;
}

[[nodiscard]] ExecStatus syntax_advance(
    SyntaxCache* cache,
    const Buffer* buf,
    SyntaxBudget budget
) {
    assert(cache != nullptr);
    assert(buf != nullptr);
    if (!syntax_has_work(cache)) {
        return STATUS_OK;
    }
    clamp_to_buffer(cache, buffer_total_bytes(buf));
    ExecStatus st = ensure_scratch(cache);
    if (st != STATUS_OK) {
        return st;
    }
    SyntaxCheckpoint entry = cp_floor(cache, cache->dirty);
    uint64_t next_idx = cp_upper(cache, entry.byte);
    uint64_t dirty_at_entry = cache->dirty;
    LineReader reader = { 0 };
    reader_init(&reader, cache, buf, entry.byte);
    LineState state = entry.state;
    uint64_t since_cp = 0;
    uint64_t fresh_lines = 0;
    for (;;) {
        uint64_t line_start = reader.pos;
        if (line_start > entry.byte) {
            while (next_idx < cp_count(cache) && cps_of(cache)[next_idx].byte < line_start) {
                next_idx += 1U;
            }
            bool at_cp = next_idx < cp_count(cache) && cps_of(cache)[next_idx].byte == line_start;
            if (at_cp) {
                SyntaxCheckpoint* cp = &cps_of(cache)[next_idx];
                if (line_start <= cache->dirty) {
                    since_cp = 0;
                } else if (line_state_eq(cp->state, state)) {
                    cache->dirty = SYNTAX_CLEAN;
                    return STATUS_OK;
                } else {
                    cp->state = state;
                    cp->flags = 0;
                    cache->dirty = line_start;
                    since_cp = 0;
                }
                next_idx += 1U;
            }
            bool stop = line_start >= cache->want || budget_spent(budget, fresh_lines);
            bool save = !at_cp && line_start > cache->dirty
                        && (since_cp >= SYNTAX_CHECKPOINT_LINES || stop);
            if (save) {
                SyntaxCheckpoint cp = { .byte = line_start, .state = state, .flags = 0 };
                st = cp_insert(cache, next_idx, cp);
                if (st != STATUS_OK) {
                    return st;
                }
                next_idx += 1U;
                cache->dirty = line_start;
                since_cp = 0;
            }
            if (stop) {
                return STATUS_OK;
            }
        }
        if (line_start >= dirty_at_entry) {
            fresh_lines += 1U;
        }
        LexOut out = { 0 };
        LineInfo info = { 0 };
        st = lex_next(cache, &reader, state, &info, &out);
        if (st != STATUS_OK) {
            return st;
        }
        state = out.state;
        cache->lines_lexed += 1U;
        since_cp += 1U;
        if (reader.done) {
            cache->dirty = SYNTAX_CLEAN;
            return STATUS_OK;
        }
    }
}

static ExecStatus lines_between(
    const Buffer* buf,
    uint64_t from,
    uint64_t to,
    uint64_t* out_lines
) {
    uint64_t from_line = 0;
    uint64_t to_line = 0;
    ExecStatus st = buffer_byte_to_line(buf, from, &from_line, nullptr);
    if (st != STATUS_OK) {
        return st;
    }
    st = buffer_byte_to_line(buf, to, &to_line, nullptr);
    if (st != STATUS_OK) {
        return st;
    }
    *out_lines = to_line - from_line;
    return STATUS_OK;
}

static ExecStatus append_spans(SyntaxCache* cache, uint64_t line_start, const LexOut* out) {
    for (uint32_t i = 0; i < out->count; i += 1U) {
        SyntaxSpan span = {
            .start = line_start + out->spans[i].start,
            .end = line_start + out->spans[i].end,
            .kind = out->spans[i].kind,
        };
        ExecStatus st = heap_buf_append(&cache->collected, &span, sizeof(span));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus syntax_collect(
    SyntaxCache* cache,
    const Buffer* buf,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** out_spans,
    uint64_t* out_count
) {
    assert(cache != nullptr);
    assert(buf != nullptr);
    assert(out_spans != nullptr);
    assert(out_count != nullptr);
    cache->collected.len = 0;
    *out_spans = nullptr;
    *out_count = 0;
    uint64_t total = buffer_total_bytes(buf);
    if (cache->kind == LEXER_PLAIN || top > total || bound <= top) {
        return STATUS_OK;
    }
    SyntaxCheckpoint entry = cp_floor(cache, top);
    uint64_t gap = 0;
    ExecStatus st = lines_between(buf, min_u64(entry.byte, total), top, &gap);
    if (st != STATUS_OK || gap > SYNTAX_LOOKBACK_LINES) {
        return st;
    }
    st = ensure_scratch(cache);
    if (st != STATUS_OK) {
        return st;
    }
    LineReader reader = { 0 };
    reader_init(&reader, cache, buf, min_u64(entry.byte, total));
    LineState state = entry.state;
    while (reader.pos < bound) {
        LexOut out = { 0 };
        LineInfo info = { 0 };
        st = lex_next(cache, &reader, state, &info, &out);
        if (st != STATUS_OK) {
            return st;
        }
        state = out.state;
        if (info.start >= top) {
            st = append_spans(cache, info.start, &out);
            if (st != STATUS_OK) {
                return st;
            }
        }
        if (reader.done) {
            break;
        }
    }
    *out_spans = (const SyntaxSpan*)cache->collected.data;
    *out_count = cache->collected.len / (uint64_t)sizeof(SyntaxSpan);
    return STATUS_OK;
}
