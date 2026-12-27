/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#include "grammar/parse.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/piece_tree.h"
#include "buffer/undo.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar/highlight.h"
#include "syntax/syntax.h"

#include <assert.h>
#include <stdint.h>
#include <tree_sitter/api.h>

typedef struct {
    uint64_t old_pos;
    uint64_t old_len;
    uint64_t new_pos;
    uint64_t new_len;
    uint64_t nl_first;
    uint64_t nl_count;
    uint64_t tail;
} EditRec;

void gparse_init(GrammarParse* p) {
    assert(p != nullptr);
    *p = (GrammarParse){ 0 };
    heap_buf_init(&p->lines);
    heap_buf_init(&p->lines_next);
    heap_buf_init(&p->edits);
    heap_buf_init(&p->newlines);
    ghl_scratch_init(&p->hl);
}

static void drop_tree(GrammarParse* p) {
    if (p->tree != nullptr) {
        ts_tree_delete(p->tree);
        p->tree = nullptr;
    }
    if (p->parser != nullptr) {
        ts_parser_reset(p->parser);
    }
    p->mirror_valid = false;
    p->in_progress = false;
    p->lines.len = 0;
    p->text_len = 0;
}

static void release_parser(GrammarParse* p) {
    drop_tree(p);
    if (p->cursor != nullptr) {
        ts_query_cursor_delete(p->cursor);
        p->cursor = nullptr;
    }
    if (p->parser != nullptr) {
        ts_parser_delete(p->parser);
        p->parser = nullptr;
    }
}

void gparse_destroy(GrammarParse* p) {
    assert(p != nullptr);
    release_parser(p);
    heap_buf_destroy(&p->lines);
    heap_buf_destroy(&p->lines_next);
    heap_buf_destroy(&p->edits);
    heap_buf_destroy(&p->newlines);
    ghl_scratch_destroy(&p->hl);
}

[[nodiscard]] ExecStatus gparse_attach(GrammarParse* p, const GrammarRegistry* reg, GrammarId id) {
    assert(p != nullptr);
    drop_tree(p);
    p->needs_parse = false;
    if (grammar_id_is_null(id)) {
        release_parser(p);
        p->lang = GRAMMAR_NULL;
        return STATUS_OK;
    }
    const GrammarLang* lang = grammar_lang(reg, id);
    assert(lang->loaded);
    if (p->parser == nullptr) {
        p->parser = ts_parser_new();
        if (p->parser == nullptr) {
            p->lang = GRAMMAR_NULL;
            return STATUS_ERR_OOM;
        }
    }
    if (!ts_parser_set_language(p->parser, lang->language)) {
        release_parser(p);
        p->lang = GRAMMAR_NULL;
        return STATUS_ERR_INVALID;
    }
    p->lang = id;
    p->needs_parse = true;
    return STATUS_OK;
}

void gparse_reset(GrammarParse* p) {
    assert(p != nullptr);
    drop_tree(p);
    p->needs_parse = !grammar_id_is_null(p->lang);
}

bool gparse_active(const GrammarParse* p) {
    assert(p != nullptr);
    return !grammar_id_is_null(p->lang);
}

bool gparse_has_work(const GrammarParse* p) {
    assert(p != nullptr);
    return gparse_active(p) && p->needs_parse;
}

const TSTree* gparse_tree(const GrammarParse* p) {
    assert(p != nullptr);
    return p->tree;
}

static const uint64_t* line_starts(const GrammarParse* p) {
    return (const uint64_t*)p->lines.data;
}

static uint64_t line_start_count(const GrammarParse* p) {
    return p->lines.len / (uint64_t)sizeof(uint64_t);
}

static TSPoint point_of(const GrammarParse* p, uint64_t pos) {
    const uint64_t* starts = line_starts(p);
    uint64_t lo = 0;
    uint64_t hi = line_start_count(p);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (starts[mid] <= pos) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    uint64_t line_start = lo == 0 ? 0 : starts[lo - 1U];
    return (TSPoint){ .row = u32_from_u64(lo), .column = u32_from_u64(pos - line_start) };
}

static ExecStatus build_mirror(GrammarParse* p, const Buffer* buf) {
    p->lines.len = 0;
    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, buffer_pieces(buf), buffer_active_root(buf), 0);
    ByteSlice chunk = slice_empty();
    uint64_t base = 0;
    while (piece_cursor_next_chunk(&cur, &chunk)) {
        uint64_t at = 0;
        uint64_t idx = 0;
        while (slice_find_byte(slice_drop(chunk, at), '\n', &idx)) {
            uint64_t start = base + at + idx + 1U;
            ExecStatus st = heap_buf_append(&p->lines, &start, sizeof(start));
            if (st != STATUS_OK) {
                return st;
            }
            at += idx + 1U;
        }
        base += chunk.len;
    }
    p->text_len = base;
    p->mirror_valid = true;
    return STATUS_OK;
}

static ExecStatus scan_inserted(GrammarParse* p, const Buffer* buf, NodeId root, EditRec* rec) {
    rec->nl_first = p->newlines.len / (uint64_t)sizeof(uint64_t);
    rec->nl_count = 0;
    rec->tail = rec->new_len;
    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, buffer_pieces(buf), root, rec->new_pos);
    ByteSlice chunk = slice_empty();
    uint64_t done = 0;
    while (done < rec->new_len && piece_cursor_next_chunk(&cur, &chunk)) {
        uint64_t take = min_u64(chunk.len, rec->new_len - done);
        ByteSlice part = slice_take(chunk, take);
        uint64_t at = 0;
        uint64_t idx = 0;
        while (slice_find_byte(slice_drop(part, at), '\n', &idx)) {
            uint64_t start = rec->new_pos + done + at + idx + 1U;
            ExecStatus st = heap_buf_append(&p->newlines, &start, sizeof(start));
            if (st != STATUS_OK) {
                return st;
            }
            rec->nl_count += 1U;
            at += idx + 1U;
            rec->tail = rec->new_len - (done + at);
        }
        done += take;
    }
    assert(done == rec->new_len);
    return STATUS_OK;
}

typedef struct {
    const Change* items;
    const uint64_t* new_starts;
    uint64_t count;
    bool inverse;
} StepView;

static EditRec step_edit(const StepView* v, uint64_t i) {
    const Change* c = &v->items[i];
    uint64_t moved = v->new_starts[i];
    return (EditRec){
        .old_pos = v->inverse ? moved : c->pos,
        .old_len = v->inverse ? c->inserted_len : c->deleted_len,
        .new_pos = v->inverse ? c->pos : moved,
        .new_len = v->inverse ? c->deleted_len : c->inserted_len,
    };
}

static ExecStatus gather_edits(GrammarParse* p, const Buffer* buf, NodeId root, const StepView* v) {
    p->edits.len = 0;
    p->newlines.len = 0;
    uint64_t end = 0;
    for (uint64_t i = 0; i < v->count; i += 1U) {
        EditRec rec = step_edit(v, i);
        if (rec.old_pos < end || rec.old_pos + rec.old_len > p->text_len) {
            return STATUS_ERR_CONFLICT;
        }
        end = rec.old_pos + rec.old_len;
        ExecStatus st = scan_inserted(p, buf, root, &rec);
        if (st != STATUS_OK) {
            return st;
        }
        st = heap_buf_append(&p->edits, &rec, sizeof(rec));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

/*
 * Edits go to the tree last to first so each one's byte offsets and points are still valid in
 * the text the tree holds when it is applied; every point comes from the mirror of the text
 * before the whole step, plus the newlines of the inserted text.
 */
static void edit_tree(GrammarParse* p) {
    const EditRec* recs = (const EditRec*)p->edits.data;
    uint64_t count = p->edits.len / (uint64_t)sizeof(EditRec);
    for (uint64_t i = count; i > 0; i -= 1U) {
        const EditRec* e = &recs[i - 1U];
        TSPoint start = point_of(p, e->old_pos);
        TSPoint old_end = point_of(p, e->old_pos + e->old_len);
        TSPoint new_end =
            e->nl_count == 0
                ? (TSPoint){ .row = start.row, .column = start.column + u32_from_u64(e->new_len) }
                : (TSPoint){ .row = start.row + u32_from_u64(e->nl_count),
                             .column = u32_from_u64(e->tail) };
        TSInputEdit edit = {
            .start_byte = u32_from_u64(e->old_pos),
            .old_end_byte = u32_from_u64(e->old_pos + e->old_len),
            .new_end_byte = u32_from_u64(e->old_pos + e->new_len),
            .start_point = start,
            .old_end_point = old_end,
            .new_end_point = new_end,
        };
        ts_tree_edit(p->tree, &edit);
    }
}

static ExecStatus merge_mirror(GrammarParse* p) {
    const EditRec* recs = (const EditRec*)p->edits.data;
    uint64_t count = p->edits.len / (uint64_t)sizeof(EditRec);
    uint64_t old_n = line_start_count(p);
    uint64_t new_nl = p->newlines.len / (uint64_t)sizeof(uint64_t);
    ExecStatus st = heap_buf_resize(&p->lines_next, (old_n + new_nl) * (uint64_t)sizeof(uint64_t));
    if (st != STATUS_OK) {
        return st;
    }
    const uint64_t* src = line_starts(p);
    const uint64_t* fresh = (const uint64_t*)p->newlines.data;
    uint64_t* dst = (uint64_t*)p->lines_next.data;
    uint64_t si = 0;
    uint64_t di = 0;
    uint64_t grown = 0;
    uint64_t shrunk = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        const EditRec* e = &recs[i];
        while (si < old_n && src[si] <= e->old_pos) {
            dst[di] = src[si] + grown - shrunk;
            di += 1U;
            si += 1U;
        }
        while (si < old_n && src[si] <= e->old_pos + e->old_len) {
            si += 1U;
        }
        for (uint64_t k = 0; k < e->nl_count; k += 1U) {
            dst[di] = fresh[e->nl_first + k];
            di += 1U;
        }
        grown += e->new_len;
        shrunk += e->old_len;
    }
    while (si < old_n) {
        dst[di] = src[si] + grown - shrunk;
        di += 1U;
        si += 1U;
    }
    p->lines_next.len = di * (uint64_t)sizeof(uint64_t);
    HeapBuf swap = p->lines;
    p->lines = p->lines_next;
    p->lines_next = swap;
    p->text_len = p->text_len + grown - shrunk;
    return STATUS_OK;
}

static ExecStatus apply_step(GrammarParse* p, const Buffer* buf, NodeId root, const StepView* v) {
    ExecStatus st = gather_edits(p, buf, root, v);
    if (st == STATUS_ERR_CONFLICT) {
        drop_tree(p);
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    edit_tree(p);
    return merge_mirror(p);
}

static void begin_edit(GrammarParse* p) {
    p->needs_parse = true;
    if (p->in_progress) {
        ts_parser_reset(p->parser);
        p->in_progress = false;
    }
}

static void finish_edit(GrammarParse* p, const Buffer* buf) {
    if (p->tree != nullptr
        && (p->text_len != buffer_total_bytes(buf) || p->text_len > GPARSE_MAX_BYTES)) {
        drop_tree(p);
    }
}

static StepView view_of(const ChangeSet* cs, bool inverse) {
    return (StepView){
        .items = change_set_items(cs),
        .new_starts = change_set_new_starts(cs),
        .count = change_set_count(cs),
        .inverse = inverse,
    };
}

[[nodiscard]] ExecStatus gparse_on_changes(
    GrammarParse* p,
    const Buffer* buf,
    const ChangeSet* changes
) {
    assert(p != nullptr);
    assert(buf != nullptr);
    if (!gparse_active(p) || change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    begin_edit(p);
    if (p->tree == nullptr) {
        return STATUS_OK;
    }
    StepView v = view_of(changes, false);
    ExecStatus st = apply_step(p, buf, buffer_active_root(buf), &v);
    if (st != STATUS_OK) {
        drop_tree(p);
        return st;
    }
    finish_edit(p, buf);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gparse_on_undo_steps(
    GrammarParse* p,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
) {
    assert(p != nullptr);
    assert(buf != nullptr);
    assert(steps != nullptr || count == 0);
    if (!gparse_active(p) || count == 0) {
        return STATUS_OK;
    }
    begin_edit(p);
    for (uint64_t i = 0; i < count && p->tree != nullptr; i += 1U) {
        const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), steps[i].node_id);
        NodeId root = undo_node_tree_root(node);
        if (steps[i].is_inverse) {
            UndoId parent = undo_node_parent(node);
            if (undo_id_is_null(parent)) {
                drop_tree(p);
                return STATUS_OK;
            }
            root = undo_node_tree_root(undo_tree_get_const(buffer_undo_tree(buf), parent));
        }
        StepView v = view_of(undo_node_changes(node), steps[i].is_inverse);
        ExecStatus st = apply_step(p, buf, root, &v);
        if (st != STATUS_OK) {
            drop_tree(p);
            return st;
        }
    }
    finish_edit(p, buf);
    return STATUS_OK;
}

static const char* read_input(
    void* payload,
    uint32_t byte,
    TSPoint position,
    uint32_t* bytes_read
) {
    (void)position;
    GrammarParse* p = payload;
    *bytes_read = 0;
    if ((uint64_t)byte >= p->input_total) {
        return "";
    }
    bool inside = p->input_chunk.len > 0 && (uint64_t)byte >= p->input_chunk_start
                  && (uint64_t)byte < p->input_chunk_start + p->input_chunk.len;
    if (!inside) {
        bool sequential =
            p->input_chunk.len > 0 && (uint64_t)byte == p->input_chunk_start + p->input_chunk.len;
        if (!sequential) {
            const Buffer* buf = p->input_buf;
            piece_cursor_seek(&p->input_cur, buffer_pieces(buf), buffer_active_root(buf), byte);
        }
        if (!piece_cursor_next_chunk(&p->input_cur, &p->input_chunk)) {
            p->input_chunk = slice_empty();
            return "";
        }
        p->input_chunk_start = byte;
    }
    uint64_t offset = (uint64_t)byte - p->input_chunk_start;
    *bytes_read = u32_from_u64(min_u64(p->input_chunk.len - offset, UINT32_MAX));
    return (const char*)p->input_chunk.ptr + offset;
}

static bool deadline_passed(TSParseState* state) {
    const GrammarParse* p = state->payload;
    return p->deadline_ns != 0 && fs_monotonic_ns() >= p->deadline_ns;
}

[[nodiscard]] ExecStatus gparse_advance(GrammarParse* p, const Buffer* buf, uint64_t deadline_ns) {
    assert(p != nullptr);
    assert(buf != nullptr);
    if (!gparse_has_work(p)) {
        return STATUS_OK;
    }
    uint64_t total = buffer_total_bytes(buf);
    if (total > GPARSE_MAX_BYTES) {
        drop_tree(p);
        p->needs_parse = false;
        return STATUS_OK;
    }
    p->input_buf = buf;
    p->input_total = total;
    p->input_chunk = slice_empty();
    p->input_chunk_start = 0;
    p->deadline_ns = deadline_ns;
    TSInput input = {
        .payload = p,
        .read = read_input,
        .encoding = TSInputEncodingUTF8,
        .decode = nullptr,
    };
    TSParseOptions options = { .payload = p, .progress_callback = deadline_passed };
    TSTree* fresh = ts_parser_parse_with_options(p->parser, p->tree, input, options);
    p->input_buf = nullptr;
    if (fresh == nullptr) {
        p->in_progress = true;
        return STATUS_OK;
    }
    if (p->tree != nullptr) {
        ts_tree_delete(p->tree);
    }
    p->tree = fresh;
    p->in_progress = false;
    p->needs_parse = false;
    if (!p->mirror_valid || p->text_len != total) {
        return build_mirror(p, buf);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gparse_collect(
    GrammarParse* p,
    const GrammarRegistry* reg,
    const Buffer* buf,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** out_spans,
    uint64_t* out_count
) {
    assert(p != nullptr);
    *out_spans = nullptr;
    *out_count = 0;
    if (!gparse_active(p) || p->tree == nullptr) {
        return STATUS_OK;
    }
    if (p->cursor == nullptr) {
        p->cursor = ts_query_cursor_new();
        if (p->cursor == nullptr) {
            return STATUS_ERR_OOM;
        }
    }
    const GrammarLang* lang = grammar_lang(reg, p->lang);
    return ghl_collect(
        &p->hl, &lang->hl, p->cursor, p->tree, buf, top, min_u64(bound, buffer_total_bytes(buf)),
        out_spans, out_count
    );
}
