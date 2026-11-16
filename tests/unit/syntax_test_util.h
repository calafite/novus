#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/state_table.h"
#include "syntax/syntax.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint64_t start;
    uint8_t rec_len;
    uint8_t rec[STATE_RECORD_MAX];
} RefLine;

typedef struct {
    HeapBuf lines;
    HeapBuf spans;
} RefLex;

typedef struct {
    Buffer buf;
    SyntaxCache cache;
    HeapBuf steps;
} SynFx;

static inline const RefLine* ref_lines(const RefLex* ref) {
    return (const RefLine*)ref->lines.data;
}

static inline uint64_t ref_line_count(const RefLex* ref) {
    return ref->lines.len / (uint64_t)sizeof(RefLine);
}

static inline const SyntaxSpan* ref_spans(const RefLex* ref) {
    return (const SyntaxSpan*)ref->spans.data;
}

static inline uint64_t ref_span_count(const RefLex* ref) {
    return ref->spans.len / (uint64_t)sizeof(SyntaxSpan);
}

static inline void ref_destroy(RefLex* ref) {
    heap_buf_destroy(&ref->lines);
    heap_buf_destroy(&ref->spans);
}

static inline uint64_t ref_cut_len(const uint8_t* line, uint64_t len) {
    if (len <= LEX_LINE_MAX) {
        return len;
    }
    uint64_t cut = LEX_LINE_MAX;
    for (uint32_t back = 0; back < 3U && cut > 0; back += 1U) {
        if ((line[cut] & 0xC0U) != 0x80U) {
            break;
        }
        cut -= 1U;
    }
    return cut;
}

static inline void ref_lex(LexerKind kind, const uint8_t* text, uint64_t len, RefLex* out) {
    heap_buf_init(&out->lines);
    heap_buf_init(&out->spans);
    StateTable table = { 0 };
    state_table_init(&table);
    TokenSpan token_spans[LEX_SPANS_MAX];
    LineState state = LINE_STATE_DEFAULT;
    uint64_t pos = 0;
    for (;;) {
        uint64_t end = pos;
        while (end < len && text[end] != '\n') {
            end += 1U;
        }
        RefLine rec_line = { .start = pos };
        ByteSlice rec = state_table_get(&table, state);
        rec_line.rec_len = u8_from_u64(rec.len);
        core_memcpy(rec_line.rec, rec.ptr, rec.len);
        TEST_ASSERT(heap_buf_append(&out->lines, &rec_line, sizeof(rec_line)) == STATUS_OK);
        uint64_t lex_len = ref_cut_len(text + pos, end - pos);
        LexOut lex = { .spans = token_spans, .cap = LEX_SPANS_MAX };
        TEST_ASSERT(
            lex_line(kind, &table, state, slice_from_parts(text + pos, lex_len), &lex) == STATUS_OK
        );
        for (uint32_t i = 0; i < lex.count; i += 1U) {
            SyntaxSpan span = {
                .start = pos + lex.spans[i].start,
                .end = pos + lex.spans[i].end,
                .kind = lex.spans[i].kind,
            };
            TEST_ASSERT(heap_buf_append(&out->spans, &span, sizeof(span)) == STATUS_OK);
        }
        state = lex.state;
        if (end >= len) {
            break;
        }
        pos = end + 1U;
    }
    state_table_destroy(&table);
}

static inline void syn_fx_init(SynFx* fx, LexerKind kind, const char* text) {
    *fx = (SynFx){ 0 };
    TEST_ASSERT(buffer_init_empty(&fx->buf) == STATUS_OK);
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(&fx->buf, 0, 0, src, slice_empty(), slice_empty(), nullptr)
            == STATUS_OK
        );
    }
    syntax_cache_init(&fx->cache, kind);
    heap_buf_init(&fx->steps);
}

static inline void syn_fx_destroy(SynFx* fx) {
    heap_buf_destroy(&fx->steps);
    syntax_cache_destroy(&fx->cache);
    buffer_destroy(&fx->buf);
}

static inline void syn_finish(SynFx* fx) {
    syntax_want_all(&fx->cache);
    SyntaxBudget unlimited = { .max_lines = SYNTAX_LINES_UNLIMITED, .deadline_ns = 0 };
    while (!syntax_is_clean(&fx->cache)) {
        TEST_ASSERT(syntax_advance(&fx->cache, &fx->buf, unlimited) == STATUS_OK);
    }
}

typedef struct {
    uint64_t pos;
    uint64_t del;
    ByteSlice ins;
} SynEdit;

static inline void syn_apply_multi(SynFx* fx, const SynEdit* edits, uint64_t count) {
    TEST_ASSERT(buffer_begin_edit(&fx->buf, slice_empty()) == STATUS_OK);
    for (uint64_t i = 0; i < count; i += 1U) {
        const SynEdit* edit = &edits[i];
        TEST_ASSERT(
            buffer_edit_replace(&fx->buf, edit->pos, edit->del, edit->ins, nullptr, nullptr)
            == STATUS_OK
        );
    }
    UndoId id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(&fx->buf, slice_empty(), &id) == STATUS_OK);
    ChangeSet changes = { 0 };
    change_set_init(&changes);
    const UndoNode* node = undo_tree_get_const(&fx->buf.undo, id);
    TEST_ASSERT(change_set_clone(&node->changes, &changes) == STATUS_OK);
    TEST_ASSERT(syntax_on_changes(&fx->cache, &fx->buf, &changes) == STATUS_OK);
    change_set_destroy(&changes);
}

static inline void syn_apply(SynFx* fx, uint64_t pos, uint64_t del, const char* ins) {
    SynEdit edit = { .pos = pos, .del = del, .ins = slice_from_cstr(ins) };
    syn_apply_multi(fx, &edit, 1);
}

static inline bool syn_history(SynFx* fx, bool redo) {
    ExecStatus st = redo ? buffer_redo(&fx->buf, &fx->steps) : buffer_undo(&fx->buf, &fx->steps);
    if (st == STATUS_ERR_NOT_FOUND) {
        return false;
    }
    TEST_ASSERT(st == STATUS_OK);
    TEST_ASSERT(
        syntax_on_undo_steps(
            &fx->cache, &fx->buf, (const UndoStep*)fx->steps.data,
            fx->steps.len / (uint64_t)sizeof(UndoStep)
        ) == STATUS_OK
    );
    return true;
}

static inline void syn_read_all(const SynFx* fx, HeapBuf* out) {
    heap_buf_init(out);
    uint64_t total = buffer_total_bytes(&fx->buf);
    TEST_ASSERT(heap_buf_resize(out, total) == STATUS_OK);
    TEST_ASSERT(buffer_read(&fx->buf, 0, total, out->data) == STATUS_OK);
}

static inline const RefLine* ref_find_line(const RefLex* ref, uint64_t start) {
    const RefLine* lines = ref_lines(ref);
    uint64_t lo = 0;
    uint64_t hi = ref_line_count(ref);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (lines[mid].start < start) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    if (lo < ref_line_count(ref) && lines[lo].start == start) {
        return &lines[lo];
    }
    return nullptr;
}

static inline void syn_check_exact_checkpoints(const SynFx* fx, const RefLex* ref) {
    const SyntaxCheckpoint* cps = (const SyntaxCheckpoint*)fx->cache.checkpoints.data;
    uint64_t count = fx->cache.checkpoints.len / (uint64_t)sizeof(SyntaxCheckpoint);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (i > 0) {
            TEST_ASSERT(cps[i - 1U].byte < cps[i].byte);
        }
        const RefLine* line = ref_find_line(ref, cps[i].byte);
        TEST_ASSERT(line != nullptr);
        if (cps[i].byte > fx->cache.dirty) {
            continue;
        }
        ByteSlice have = state_table_get(&fx->cache.states, cps[i].state);
        TEST_ASSERT(slice_eq(have, slice_from_parts(line->rec, line->rec_len)));
    }
}

static inline void syn_check_window(SynFx* fx, const RefLex* ref, uint64_t top, uint64_t bound) {
    const SyntaxSpan* got = nullptr;
    uint64_t got_count = 0;
    TEST_ASSERT(syntax_collect(&fx->cache, &fx->buf, top, bound, &got, &got_count) == STATUS_OK);
    const SyntaxSpan* want = ref_spans(ref);
    uint64_t want_count = ref_span_count(ref);
    uint64_t gi = 0;
    for (uint64_t wi = 0; wi < want_count; wi += 1U) {
        if (want[wi].start < top || want[wi].start >= bound) {
            continue;
        }
        TEST_ASSERT(gi < got_count);
        TEST_ASSERT(got[gi].start == want[wi].start);
        TEST_ASSERT(got[gi].end == want[wi].end);
        TEST_ASSERT(got[gi].kind == want[wi].kind);
        gi += 1U;
    }
    TEST_ASSERT(gi == got_count);
}

static inline void syn_check_against_reference(SynFx* fx, uint64_t window_stride) {
    HeapBuf text = { 0 };
    syn_read_all(fx, &text);
    RefLex ref = { 0 };
    ref_lex(fx->cache.kind, text.data, text.len, &ref);
    syn_check_exact_checkpoints(fx, &ref);
    uint64_t lines = ref_line_count(&ref);
    for (uint64_t i = 0; i < lines; i += window_stride) {
        uint64_t top = ref_lines(&ref)[i].start;
        uint64_t end_idx = i + 40U < lines ? i + 40U : lines;
        uint64_t bound = end_idx < lines ? ref_lines(&ref)[end_idx].start : text.len + 1U;
        syn_check_window(fx, &ref, top, bound);
    }
    ref_destroy(&ref);
    heap_buf_destroy(&text);
}

static inline void syn_check_clean(SynFx* fx, uint64_t window_stride) {
    syn_finish(fx);
    TEST_ASSERT(syntax_is_clean(&fx->cache));
    syn_check_against_reference(fx, window_stride);
}
