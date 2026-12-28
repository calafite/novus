/*
 * author: Walter Linhares
 * created: 2026-11-16
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "state_table.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "syntax_internal.h"
#include "test_harness.h"

#include <stdio.h>

typedef struct {
    u64 start;
    u8 rec_len;
    u8 rec[STATE_RECORD_MAX];
} RefLine;

typedef struct {
    ByteBuffer* lines;
    ByteBuffer* spans;
} RefLex;

typedef struct {
    Buffer* buf;
    SyntaxCache* cache;
    ByteBuffer* steps;
} SynFx;

static inline const RefLine* ref_lines(const RefLex* ref) {
    return reinterpret_cast(const RefLine*, byte_buffer_data(ref->lines));
}

static inline u64 ref_line_count(const RefLex* ref) {
    return byte_buffer_length(ref->lines) / static_cast(u64, sizeof(RefLine));
}

static inline const SyntaxSpan* ref_spans(const RefLex* ref) {
    return reinterpret_cast(const SyntaxSpan*, byte_buffer_data(ref->spans));
}

static inline u64 ref_span_count(const RefLex* ref) {
    return byte_buffer_length(ref->spans) / static_cast(u64, sizeof(SyntaxSpan));
}

static inline void ref_destroy(RefLex* ref) {
    byte_buffer_destroy(ref->lines);
    ref->lines = nullptr;
    byte_buffer_destroy(ref->spans);
    ref->spans = nullptr;
}

static inline u64 ref_cut_len(const u8* line, u64 len) {
    if (len <= LEX_LINE_MAX) {
        return len;
    }
    u64 cut = LEX_LINE_MAX;
    for (u32 back = 0; back < 3U && cut > 0; back += 1U) {
        if ((line[cut] & 0xC0U) != 0x80U) {
            break;
        }
        cut -= 1U;
    }
    return cut;
}

static inline void ref_lex(LexerKind kind, const u8* text, u64 len, RefLex* out) {
    out->lines = nullptr;
    out->spans = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &out->lines) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &out->spans) == STATUS_OK);
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(allocator_heap(), &table) == STATUS_OK);
    TokenSpan token_spans[LEX_SPANS_MAX];
    LineState state = LINE_STATE_DEFAULT;
    u64 pos = 0;
    for (;;) {
        u64 end = pos;
        while (end < len && text[end] != '\n') {
            end += 1U;
        }
        RefLine rec_line = { .start = pos };
        ByteSlice rec = state_table_get(table, state);
        rec_line.rec_len = narrow_u8(rec.len);
        core_memcpy(rec_line.rec, rec.ptr, rec.len);
        TEST_ASSERT(
            byte_buffer_append(
                out->lines,
                slice_from_parts(reinterpret_cast(const u8*, &rec_line), sizeof(rec_line))
            )
            == STATUS_OK
        );
        u64 lex_len = ref_cut_len(text + pos, end - pos);
        LexOut lex = { .spans = token_spans, .cap = LEX_SPANS_MAX };
        TEST_ASSERT(
            lex_line(kind, table, state, slice_from_parts(text + pos, lex_len), &lex) == STATUS_OK
        );
        for (u32 i = 0; i < lex.count; i += 1U) {
            SyntaxSpan span = {
                .start = pos + lex.spans[i].start,
                .end = pos + lex.spans[i].end,
                .kind = lex.spans[i].kind,
            };
            TEST_ASSERT(
                byte_buffer_append(
                    out->spans, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
                )
                == STATUS_OK
            );
        }
        state = lex.state;
        if (end >= len) {
            break;
        }
        pos = end + 1U;
    }
    syntax_state_table_destroy(table);
}

static inline void syn_fx_init(SynFx* fx, LexerKind kind, const char* text) {
    *fx = (SynFx){ 0 };
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &fx->buf) == STATUS_OK);
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = src }, nullptr) == STATUS_OK
        );
    }
    TEST_ASSERT(syntax_cache_create(allocator_heap(), kind, &fx->cache) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &fx->steps) == STATUS_OK);
}

static inline void syn_fx_destroy(SynFx* fx) {
    byte_buffer_destroy(fx->steps);
    fx->steps = nullptr;
    syntax_cache_destroy(fx->cache);
    fx->cache = nullptr;
    buffer_destroy(fx->buf);
}

static inline void syn_finish(SynFx* fx) {
    syntax_want_all(fx->cache);
    SyntaxBudget unlimited = { .max_lines = SYNTAX_LINES_UNLIMITED, .deadline_ns = 0 };
    while (!syntax_is_clean(fx->cache)) {
        TEST_ASSERT(syntax_advance(fx->cache, fx->buf, unlimited) == STATUS_OK);
    }
}

typedef struct {
    u64 pos;
    u64 del;
    ByteSlice ins;
} SynEdit;

static inline void syn_apply_multi(SynFx* fx, const SynEdit* edits, u64 count) {
    TEST_ASSERT(buffer_begin_edit(fx->buf, slice_empty()) == STATUS_OK);
    for (u64 i = 0; i < count; i += 1U) {
        const SynEdit* edit = &edits[i];
        TEST_ASSERT(
            buffer_edit_replace(
                fx->buf,
                (BufferReplaceSpec){
                    .offset = edit->pos,
                    .delete_length = edit->del,
                    .text = edit->ins,
                }
            )
                .status
            == STATUS_OK
        );
    }
    UndoId id = UNDO_NULL;
    TEST_ASSERT(buffer_commit_edit(fx->buf, slice_empty(), &id) == STATUS_OK);
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(fx->buf), id);
    TEST_ASSERT(syntax_on_changes(fx->cache, fx->buf, undo_node_changes(node)) == STATUS_OK);
}

static inline void syn_apply(SynFx* fx, u64 pos, u64 del, const char* ins) {
    SynEdit edit = { .pos = pos, .del = del, .ins = slice_from_cstr(ins) };
    syn_apply_multi(fx, &edit, 1);
}

static inline bool syn_history(SynFx* fx, bool redo) {
    ExecStatus st = redo ? buffer_redo(fx->buf, fx->steps) : buffer_undo(fx->buf, fx->steps);
    if (st == STATUS_ERR_NOT_FOUND) {
        return false;
    }
    TEST_ASSERT(st == STATUS_OK);
    TEST_ASSERT(
        syntax_on_undo_steps(
            fx->cache, fx->buf, reinterpret_cast(const UndoStep*, byte_buffer_data(fx->steps)),
            byte_buffer_length(fx->steps) / static_cast(u64, sizeof(UndoStep))
        )
        == STATUS_OK
    );
    return true;
}

static inline void syn_read_all(const SynFx* fx, ByteBuffer* out) {
    u64 total = buffer_total_bytes(fx->buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(fx->buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

static inline const RefLine* ref_find_line(const RefLex* ref, u64 start) {
    const RefLine* lines = ref_lines(ref);
    u64 lo = 0;
    u64 hi = ref_line_count(ref);
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2U;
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
    u64 count = syntax_cache_checkpoint_count(fx->cache);
    u64 dirty = syntax_cache_dirty(fx->cache);
    const StateTable* states = syntax_cache_state_table(fx->cache);
    for (u64 i = 0; i < count; i += 1U) {
        SyntaxCheckpoint cp = syntax_cache_checkpoint_at(fx->cache, i);
        if (i > 0) {
            SyntaxCheckpoint prev = syntax_cache_checkpoint_at(fx->cache, i - 1U);
            TEST_ASSERT(prev.byte < cp.byte);
        }
        const RefLine* line = ref_find_line(ref, cp.byte);
        TEST_ASSERT(line != nullptr);
        if (cp.byte > dirty) {
            continue;
        }
        ByteSlice have = state_table_get(states, cp.state);
        TEST_ASSERT(slice_eq(have, slice_from_parts(line->rec, line->rec_len)));
    }
}

static inline void syn_check_window(SynFx* fx, const RefLex* ref, u64 top, u64 bound) {
    const SyntaxSpan* got = nullptr;
    u64 got_count = 0;
    SyntaxRangeSpec range = { .top = top, .bound = bound };
    TEST_ASSERT(syntax_collect(fx->cache, fx->buf, range, &got, &got_count) == STATUS_OK);
    const SyntaxSpan* want = ref_spans(ref);
    u64 want_count = ref_span_count(ref);
    u64 gi = 0;
    for (u64 wi = 0; wi < want_count; wi += 1U) {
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

static inline void syn_check_against_reference(SynFx* fx, u64 window_stride) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    syn_read_all(fx, text);
    u64 text_len = byte_buffer_length(text);
    RefLex ref = { 0 };
    ref_lex(syntax_cache_kind(fx->cache), byte_buffer_data(text), text_len, &ref);
    syn_check_exact_checkpoints(fx, &ref);
    u64 lines = ref_line_count(&ref);
    for (u64 i = 0; i < lines; i += window_stride) {
        u64 top = ref_lines(&ref)[i].start;
        u64 end_idx = i + 40U < lines ? i + 40U : lines;
        u64 bound = end_idx < lines ? ref_lines(&ref)[end_idx].start : text_len + 1U;
        syn_check_window(fx, &ref, top, bound);
    }
    ref_destroy(&ref);
    byte_buffer_destroy(text);
}

static inline void syn_check_clean(SynFx* fx, u64 window_stride) {
    syn_finish(fx);
    TEST_ASSERT(syntax_is_clean(fx->cache));
    syn_check_against_reference(fx, window_stride);
}
