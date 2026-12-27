/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/mirror.h"

#include "buffer/buffer.h"
#include "buffer/piece_tree.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/encoding.h"
#include "lsp/jsonw.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t POS_LIMIT = INT32_MAX;

void lsp_mirror_init(LspMirror* m) {
    assert(m != nullptr);
    *m = (LspMirror){ 0 };
    heap_buf_init(&m->text);
    heap_buf_init(&m->lines);
    heap_buf_init(&m->text_next);
    heap_buf_init(&m->lines_next);
    heap_buf_init(&m->newlines);
}

void lsp_mirror_destroy(LspMirror* m) {
    assert(m != nullptr);
    heap_buf_destroy(&m->text);
    heap_buf_destroy(&m->lines);
    heap_buf_destroy(&m->text_next);
    heap_buf_destroy(&m->lines_next);
    heap_buf_destroy(&m->newlines);
}

void lsp_mirror_clear(LspMirror* m) {
    assert(m != nullptr);
    m->text.len = 0;
    m->lines.len = 0;
}

static const uint64_t* line_starts(const LspMirror* m) {
    return (const uint64_t*)m->lines.data;
}

static uint64_t starts_count(const LspMirror* m) {
    return m->lines.len / (uint64_t)sizeof(uint64_t);
}

uint64_t lsp_mirror_line_count(const LspMirror* m) {
    return starts_count(m) + 1U;
}

static ExecStatus index_lines(LspMirror* m) {
    m->lines.len = 0;
    uint64_t at = 0;
    uint64_t idx = 0;
    ByteSlice all = slice_from_parts(m->text.data, m->text.len);
    while (slice_find_byte(slice_drop(all, at), '\n', &idx)) {
        uint64_t start = at + idx + 1U;
        ExecStatus st = heap_buf_append(&m->lines, &start, sizeof(start));
        if (st != STATUS_OK) {
            return st;
        }
        at = start;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_mirror_set_text(LspMirror* m, ByteSlice text) {
    assert(m != nullptr);
    if (text.len > LSP_DOC_MAX_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    m->text.len = 0;
    ExecStatus st = heap_buf_append(&m->text, text.ptr, text.len);
    if (st == STATUS_OK) {
        st = index_lines(m);
    }
    return st;
}

[[nodiscard]] ExecStatus lsp_mirror_load_buffer(LspMirror* m, const Buffer* buf) {
    assert(m != nullptr);
    assert(buf != nullptr);
    uint64_t total = buffer_total_bytes(buf);
    if (total > LSP_DOC_MAX_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    m->text.len = 0;
    ExecStatus st = heap_buf_reserve(&m->text, total);
    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, buffer_pieces(buf), buffer_active_root(buf), 0);
    ByteSlice chunk = slice_empty();
    while (st == STATUS_OK && piece_cursor_next_chunk(&cur, &chunk)) {
        st = heap_buf_append(&m->text, chunk.ptr, chunk.len);
    }
    if (st == STATUS_OK) {
        st = index_lines(m);
    }
    return st;
}

static uint64_t line_of(const LspMirror* m, uint64_t byte) {
    const uint64_t* starts = line_starts(m);
    uint64_t lo = 0;
    uint64_t hi = starts_count(m);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (starts[mid] <= byte) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static uint64_t line_begin(const LspMirror* m, uint64_t line) {
    return line == 0 ? 0 : line_starts(m)[line - 1U];
}

static uint64_t line_end_raw(const LspMirror* m, uint64_t line) {
    return line < starts_count(m) ? line_starts(m)[line] - 1U : m->text.len;
}

static uint64_t line_end(const LspMirror* m, uint64_t line) {
    uint64_t end = line_end_raw(m, line);
    bool has_lf = line < starts_count(m);
    bool crlf = has_lf && end > line_begin(m, line) && m->text.data[end - 1U] == '\r';
    return crlf ? end - 1U : end;
}

ByteSlice lsp_mirror_line(const LspMirror* m, uint64_t line) {
    assert(line < lsp_mirror_line_count(m));
    uint64_t begin = line_begin(m, line);
    return slice_from_parts(m->text.data + begin, line_end(m, line) - begin);
}

bool lsp_mirror_pos_from_byte(const LspMirror* m, LspEncoding enc, uint64_t byte, LspPos* out) {
    uint64_t at = min_u64(byte, m->text.len);
    uint64_t line = line_of(m, at);
    uint64_t begin = line_begin(m, line);
    uint64_t end = line_end(m, line);
    if (at > end) {
        return false;
    }
    uint64_t col =
        lsp_col_from_byte(slice_from_parts(m->text.data + begin, end - begin), at - begin, enc);
    if (line > POS_LIMIT || col > POS_LIMIT) {
        return false;
    }
    *out = (LspPos){ .line = u32_from_u64(line), .character = u32_from_u64(col) };
    return true;
}

uint64_t lsp_mirror_byte_from_pos(const LspMirror* m, LspEncoding enc, LspPos pos) {
    uint64_t lines = lsp_mirror_line_count(m);
    if (pos.line >= lines) {
        return m->text.len;
    }
    uint64_t begin = line_begin(m, pos.line);
    ByteSlice line = lsp_mirror_line(m, pos.line);
    return begin + lsp_byte_from_col(line, pos.character, enc);
}

static ExecStatus emit_pos(PageList* out, LspPos pos) {
    ExecStatus st = jsonw_raw(out, slice_from_cstr("{\"line\":"));
    if (st == STATUS_OK) {
        st = jsonw_u64(out, pos.line);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr(",\"character\":"));
    }
    if (st == STATUS_OK) {
        st = jsonw_u64(out, pos.character);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr("}"));
    }
    return st;
}

static ExecStatus emit_change(PageList* out, LspPos start, LspPos end, ByteSlice text) {
    ExecStatus st = STATUS_OK;
    if (page_list_length(out) > 0) {
        st = jsonw_raw(out, slice_from_cstr(","));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr("{\"range\":{\"start\":"));
    }
    if (st == STATUS_OK) {
        st = emit_pos(out, start);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr(",\"end\":"));
    }
    if (st == STATUS_OK) {
        st = emit_pos(out, end);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr("},\"text\":"));
    }
    if (st == STATUS_OK) {
        st = jsonw_string(out, text);
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr("}"));
    }
    return st;
}

static bool edits_fit(const LspMirror* m, const LspEdit* edits, uint64_t count) {
    uint64_t end = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        const LspEdit* e = &edits[i];
        if (e->pos < end || e->del_len > m->text.len || e->pos > m->text.len - e->del_len) {
            return false;
        }
        end = e->pos + e->del_len;
    }
    return true;
}

static ExecStatus emit_edits(
    const LspMirror* m,
    LspEncoding enc,
    const LspEdit* edits,
    uint64_t count,
    ByteSlice ins,
    PageList* out,
    bool* out_need_full
) {
    uint64_t ins_end = ins.len;
    for (uint64_t i = count; i > 0; i -= 1U) {
        const LspEdit* e = &edits[i - 1U];
        ins_end -= e->ins_len;
        LspPos start = { 0 };
        LspPos end = { 0 };
        bool ok = lsp_mirror_pos_from_byte(m, enc, e->pos, &start)
                  && lsp_mirror_pos_from_byte(m, enc, e->pos + e->del_len, &end);
        if (!ok) {
            *out_need_full = true;
            return STATUS_OK;
        }
        ExecStatus st = emit_change(out, start, end, slice_sub(ins, ins_end, ins_end + e->ins_len));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus scan_inserted_lines(LspMirror* m, const LspEdit* e, ByteSlice text) {
    uint64_t at = 0;
    uint64_t idx = 0;
    while (slice_find_byte(slice_drop(text, at), '\n', &idx)) {
        uint64_t start = e->new_pos + at + idx + 1U;
        ExecStatus st = heap_buf_append(&m->newlines, &start, sizeof(start));
        if (st != STATUS_OK) {
            return st;
        }
        at += idx + 1U;
    }
    return STATUS_OK;
}

static ExecStatus rebuild(LspMirror* m, const LspEdit* edits, uint64_t count, ByteSlice ins) {
    uint64_t grown = 0;
    uint64_t shrunk = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        grown += edits[i].ins_len;
        shrunk += edits[i].del_len;
    }
    m->text_next.len = 0;
    m->newlines.len = 0;
    ExecStatus st = heap_buf_reserve(&m->text_next, m->text.len + grown - shrunk);
    uint64_t prev = 0;
    uint64_t ins_off = 0;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        const LspEdit* e = &edits[i];
        st = heap_buf_append(&m->text_next, m->text.data + prev, e->pos - prev);
        ByteSlice piece = slice_sub(ins, ins_off, ins_off + e->ins_len);
        if (st == STATUS_OK) {
            st = heap_buf_append(&m->text_next, piece.ptr, piece.len);
        }
        if (st == STATUS_OK) {
            st = scan_inserted_lines(m, e, piece);
        }
        prev = e->pos + e->del_len;
        ins_off += e->ins_len;
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&m->text_next, m->text.data + prev, m->text.len - prev);
    }
    return st;
}

static ExecStatus merge_lines(LspMirror* m, const LspEdit* edits, uint64_t count) {
    uint64_t old_n = starts_count(m);
    uint64_t new_nl = m->newlines.len / (uint64_t)sizeof(uint64_t);
    ExecStatus st = heap_buf_resize(&m->lines_next, (old_n + new_nl) * (uint64_t)sizeof(uint64_t));
    if (st != STATUS_OK) {
        return st;
    }
    const uint64_t* src = line_starts(m);
    const uint64_t* fresh = (const uint64_t*)m->newlines.data;
    uint64_t* dst = (uint64_t*)m->lines_next.data;
    uint64_t si = 0;
    uint64_t di = 0;
    uint64_t fi = 0;
    uint64_t grown = 0;
    uint64_t shrunk = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        const LspEdit* e = &edits[i];
        while (si < old_n && src[si] <= e->pos) {
            dst[di] = src[si] + grown - shrunk;
            di += 1U;
            si += 1U;
        }
        while (si < old_n && src[si] <= e->pos + e->del_len) {
            si += 1U;
        }
        while (fi < new_nl && fresh[fi] <= e->new_pos + e->ins_len) {
            dst[di] = fresh[fi];
            di += 1U;
            fi += 1U;
        }
        grown += e->ins_len;
        shrunk += e->del_len;
    }
    while (si < old_n) {
        dst[di] = src[si] + grown - shrunk;
        di += 1U;
        si += 1U;
    }
    m->lines_next.len = di * (uint64_t)sizeof(uint64_t);
    return STATUS_OK;
}

static void swap_bufs(HeapBuf* a, HeapBuf* b) {
    HeapBuf tmp = *a;
    *a = *b;
    *b = tmp;
}

[[nodiscard]] ExecStatus lsp_mirror_apply(
    LspMirror* m,
    LspEncoding enc,
    bool incremental,
    const LspEdit* edits,
    uint64_t count,
    ByteSlice ins,
    PageList* out,
    bool* out_need_full
) {
    assert(m != nullptr);
    assert(out_need_full != nullptr);
    if (!edits_fit(m, edits, count)) {
        return STATUS_ERR_CONFLICT;
    }
    uint64_t ins_total = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        ins_total += edits[i].ins_len;
    }
    if (ins_total != ins.len) {
        return STATUS_ERR_CONFLICT;
    }
    ExecStatus st = STATUS_OK;
    if (incremental && !*out_need_full) {
        st = emit_edits(m, enc, edits, count, ins, out, out_need_full);
    }
    if (st == STATUS_OK) {
        st = rebuild(m, edits, count, ins);
    }
    if (st == STATUS_OK) {
        st = merge_lines(m, edits, count);
    }
    if (st != STATUS_OK) {
        return st;
    }
    swap_bufs(&m->text, &m->text_next);
    swap_bufs(&m->lines, &m->lines_next);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_mirror_emit_full(const LspMirror* m, PageList* out) {
    ExecStatus st = jsonw_raw(out, slice_from_cstr("{\"text\":"));
    if (st == STATUS_OK) {
        st = jsonw_string(out, slice_from_parts(m->text.data, m->text.len));
    }
    if (st == STATUS_OK) {
        st = jsonw_raw(out, slice_from_cstr("}"));
    }
    return st;
}
