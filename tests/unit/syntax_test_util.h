/*
 * author: Walter Linhares
 * created: 2026-11-16
 * modified: 2026-12-29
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

/**
 * return the array of recorded reference line entries.
 *
 * @param ref reference lex result
 * @return pointer to the first reference line entry
 */
static inline const RefLine* ref_lines(const RefLex* ref) {
    return reinterpret_cast(const RefLine*, byte_buffer_data(ref->lines));
}

/**
 * return the number of lines stored in a reference lex result.
 *
 * @param ref reference lex result
 * @return line count
 */
static inline u64 ref_line_count(const RefLex* ref) {
    return byte_buffer_length(ref->lines) / static_cast(u64, sizeof(RefLine));
}

/**
 * return the array of recorded reference syntax spans.
 *
 * @param ref reference lex result
 * @return pointer to the first syntax span
 */
static inline const SyntaxSpan* ref_spans(const RefLex* ref) {
    return reinterpret_cast(const SyntaxSpan*, byte_buffer_data(ref->spans));
}

/**
 * return the number of syntax spans stored in a reference lex result.
 *
 * @param ref reference lex result
 * @return span count
 */
static inline u64 ref_span_count(const RefLex* ref) {
    return byte_buffer_length(ref->spans) / static_cast(u64, sizeof(SyntaxSpan));
}

/**
 * destroy buffers owned by a reference lex result.
 *
 * @param ref reference lex result to release
 */
static inline void ref_destroy(RefLex* ref) {
    byte_buffer_destroy(ref->lines);
    ref->lines = nullptr;
    byte_buffer_destroy(ref->spans);
    ref->spans = nullptr;
}

/**
 * clamp a line length to LEX_LINE_MAX without splitting a UTF-8 codepoint.
 *
 * @param line line byte pointer
 * @param length total line length in bytes
 * @return clamped UTF-8-safe length
 */
static inline u64 ref_cut_len(const u8* line, u64 length) {
    if (length <= LEX_LINE_MAX) {
        return length;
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

/**
 * lex an entire flat byte buffer line by line into a reference snapshot.
 *
 * @param kind lexer kind to invoke
 * @param text flat document bytes
 * @param length document length in bytes
 * @param out destination reference lex result
 */
static inline void ref_lex(LexerKind kind, const u8* text, u64 length, RefLex* out) {
    out->lines = nullptr;
    out->spans = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &out->lines) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &out->spans) == STATUS_OK);
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(test_allocator(), &table) == STATUS_OK);
    TokenSpan token_spans[LEX_SPANS_MAX];
    LineState state = LINE_STATE_DEFAULT;
    u64 pos = 0;
    for (;;) {
        u64 end = pos;
        while (end < length && text[end] != '\n') {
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
        if (end >= length) {
            break;
        }
        pos = end + 1U;
    }
    syntax_state_table_destroy(table);
}

/**
 * initialize an incremental syntax fixture with the given lexer and text.
 *
 * @param fx fixture to initialize
 * @param kind lexer kind to attach
 * @param text initial null-terminated buffer content
 */
static inline void syn_fx_init(SynFx* fx, LexerKind kind, const char* text) {
    *fx = (SynFx){ 0 };
    TEST_ASSERT(buffer_create_empty(test_allocator(), &fx->buf) == STATUS_OK);
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = src }, nullptr) == STATUS_OK
        );
    }
    TEST_ASSERT(syntax_cache_create(test_allocator(), kind, &fx->cache) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fx->steps) == STATUS_OK);
}

/**
 * destroy resources owned by an incremental syntax fixture.
 *
 * @param fx fixture to tear down
 */
static inline void syn_fx_destroy(SynFx* fx) {
    byte_buffer_destroy(fx->steps);
    fx->steps = nullptr;
    syntax_cache_destroy(fx->cache);
    fx->cache = nullptr;
    buffer_destroy(fx->buf);
}

/**
 * advance the syntax cache until the entire document is clean.
 *
 * @param fx syntax fixture to finish lexing
 */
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

/**
 * apply a batch of edits as one undo transaction and notify the syntax cache.
 *
 * @param fx syntax fixture to edit
 * @param edits array of replacement edits
 * @param count number of entries in edits
 */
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

/**
 * apply a single replacement edit and notify the syntax cache.
 *
 * @param fx syntax fixture to edit
 * @param offset starting byte offset in the buffer
 * @param del number of bytes to delete
 * @param ins null-terminated replacement text
 */
static inline void syn_apply(SynFx* fx, u64 offset, u64 del, const char* ins) {
    SynEdit edit = { .pos = offset, .del = del, .ins = slice_from_cstr(ins) };
    syn_apply_multi(fx, &edit, 1);
}

/**
 * undo or redo one buffer transaction and notify the syntax cache.
 *
 * @param fx syntax fixture to step
 * @param redo true to redo, false to undo
 * @return true when history moved, false when at the end of history
 */
static inline bool syn_history(SynFx* fx, bool redo) {
    ExecStatus st = STATUS_OK;
    if (redo) {
        st = buffer_redo(fx->buf, fx->steps);
    } else {
        st = buffer_undo(fx->buf, fx->steps);
    }
    if (st == STATUS_ERR_NOT_FOUND) {
        return false;
    }
    TEST_ASSERT(st == STATUS_OK);
    TEST_ASSERT(
        syntax_on_undo(
            fx->cache, fx->buf, reinterpret_cast(const UndoStep*, byte_buffer_data(fx->steps)),
            byte_buffer_length(fx->steps) / static_cast(u64, sizeof(UndoStep))
        )
        == STATUS_OK
    );
    return true;
}

/**
 * read the entire fixture buffer into a contiguous byte buffer.
 *
 * @param fx syntax fixture supplying the buffer
 * @param out destination byte buffer
 */
static inline void syn_read_all(const SynFx* fx, ByteBuffer* out) {
    u64 total = buffer_total_bytes(fx->buf);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0) {
        TEST_ASSERT(buffer_read(fx->buf, 0, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * binary-search a reference lex result for a line starting at the given offset.
 *
 * @param ref reference lex result to search
 * @param start byte offset of the target line start
 * @return matching reference line pointer, or nullptr if absent
 */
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

/**
 * assert that every clean checkpoint matches the reference state record.
 *
 * @param fx syntax fixture holding checkpoints
 * @param ref reference lex result for the same document
 */
static inline void syn_check_exact_checkpoints(const SynFx* fx, const RefLex* ref) {
    u64 count = syntax_cache_checkpoints(fx->cache);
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

/**
 * assert that collected spans inside [top, bound) match the reference lex.
 *
 * @param fx syntax fixture to query
 * @param ref reference lex result for the same document
 * @param top inclusive start byte offset
 * @param bound exclusive end byte offset
 */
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

/**
 * compare checkpoints and sampled span windows against a fresh reference lex.
 *
 * @param fx syntax fixture to verify
 * @param window_stride line stride between sampled verification windows
 */
static inline void syn_check_against_reference(SynFx* fx, u64 window_stride) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    syn_read_all(fx, text);
    u64 text_len = byte_buffer_length(text);
    RefLex ref = { 0 };
    ref_lex(syntax_cache_kind(fx->cache), byte_buffer_data(text), text_len, &ref);
    syn_check_exact_checkpoints(fx, &ref);
    u64 lines = ref_line_count(&ref);
    for (u64 i = 0; i < lines; i += window_stride) {
        u64 top = ref_lines(&ref)[i].start;
        u64 end_idx = lines;
        if (i + 40U < lines) {
            end_idx = i + 40U;
        }
        u64 bound = text_len + 1U;
        if (end_idx < lines) {
            bound = ref_lines(&ref)[end_idx].start;
        }
        syn_check_window(fx, &ref, top, bound);
    }
    ref_destroy(&ref);
    byte_buffer_destroy(text);
}

/**
 * finish lexing and verify the syntax cache matches a fresh reference lex.
 *
 * @param fx syntax fixture to verify
 * @param window_stride line stride between sampled verification windows
 */
static inline void syn_check_clean(SynFx* fx, u64 window_stride) {
    syn_finish(fx);
    TEST_ASSERT(syntax_is_clean(fx->cache));
    syn_check_against_reference(fx, window_stride);
}
