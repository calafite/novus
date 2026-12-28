/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#include "editor/complete.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_paths.h"
#include "editor/comp_types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/picker.h"
#include "editor/textedit.h"
#include "editor/words.h"
#include "editor/workspace.h"
#include "lsp/feature.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/ui.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t HASH_SEED = 2166136261U;
constexpr uint32_t HASH_PRIME = 16777619U;
constexpr uint64_t NS_PER_MS_U64 = 1000000ULL;

[[nodiscard]] ExecStatus comp_cursor(const EditCtx* ed, CompCursor* out) {
    uint64_t head = sel_set_primary(ed->view->sel).head;
    uint64_t line = 0;
    uint64_t line_start = 0;
    ExecStatus st = buffer_byte_to_line(ed->buf, head, &line, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t line_end = 0;
    uint64_t range_start = 0;
    st = buffer_line_range(ed->buf, line, &range_start, &line_end);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t col = head - line_start;
    if (col > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t take = min_u64(col, COMP_PATH_SCAN_MAX);
    uint8_t bytes[COMP_PATH_SCAN_MAX];
    st = buffer_read(ed->buf, head - take, take, bytes);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t back = 0;
    while (back < take && back < COMP_WORD_SCAN_MAX && word_is_byte(bytes[take - back - 1U])) {
        back += 1U;
    }
    uint32_t path_len = 0;
    uint32_t path_back = 0;
    if (!comp_path_token(slice_from_parts(bytes, take), &path_len, &path_back)) {
        path_len = 0;
        path_back = 0;
    }
    *out = (CompCursor){
        .head = head,
        .line_start = line_start,
        .line_end = line_end,
        .col = (uint32_t)col,
        .word_back = (uint32_t)back,
        .path_len = path_len,
        .path_back = path_back,
    };
    return STATUS_OK;
}

static bool cursor_context(const EditCtx* ed, const CompState* comp, int64_t* out_delta) {
    if (!buffer_id_eq(ed->view->buffer, (BufferId){ .raw = comp->buffer })) {
        return false;
    }
    CompCursor cur = { 0 };
    if (comp_cursor(ed, &cur) != STATUS_OK || cur.line_start != comp->line_start) {
        return false;
    }
    *out_delta = (int64_t)cur.col - (int64_t)comp->req_col;
    return true;
}

static int compare_matches(const CompState* comp, const CompMatch* a, const CompMatch* b) {
    if (a->score != b->score) {
        return a->score > b->score ? -1 : 1;
    }
    const CompItem* items = comp_items(comp);
    const CompItem* ia = &items[a->item];
    const CompItem* ib = &items[b->item];
    if (ia->source != ib->source) {
        return ia->source < ib->source ? -1 : 1;
    }
    if (ia->seq != ib->seq) {
        return ia->seq < ib->seq ? -1 : 1;
    }
    return a->item < b->item ? -1 : (a->item > b->item ? 1 : 0);
}

static void sift_down(const CompState* comp, CompMatch* m, uint64_t start, uint64_t end) {
    uint64_t root = start;
    while (root * 2U + 1U < end) {
        uint64_t child = root * 2U + 1U;
        if (child + 1U < end && compare_matches(comp, &m[child], &m[child + 1U]) < 0) {
            child += 1U;
        }
        if (compare_matches(comp, &m[root], &m[child]) >= 0) {
            return;
        }
        CompMatch tmp = m[root];
        m[root] = m[child];
        m[child] = tmp;
        root = child;
    }
}

static void sort_matches(const CompState* comp, CompMatch* m, uint64_t count) {
    for (uint64_t start = count / 2U; start > 0; start -= 1U) {
        sift_down(comp, m, start - 1U, count);
    }
    for (uint64_t end = count; end > 1U; end -= 1U) {
        CompMatch tmp = m[0];
        m[0] = m[end - 1U];
        m[end - 1U] = tmp;
        sift_down(comp, m, 0, end - 1U);
    }
}

typedef struct {
    HeapBuf slots;
    uint64_t mask;
} TextSet;

static uint32_t hash_text(ByteSlice text) {
    uint32_t hash = HASH_SEED;
    for (uint64_t i = 0; i < text.len; i += 1U) {
        hash = (hash ^ text.ptr[i]) * HASH_PRIME;
    }
    return hash;
}

static ExecStatus set_init(TextSet* set, uint64_t expected) {
    uint64_t cap = 64;
    while (cap < expected * 2U) {
        cap *= 2U;
    }
    heap_buf_init(&set->slots);
    set->mask = cap - 1U;
    ExecStatus st = heap_buf_resize(&set->slots, cap * (uint64_t)sizeof(uint32_t));
    if (st == STATUS_OK) {
        core_memset(set->slots.data, 0, set->slots.len);
    }
    return st;
}

static ByteSlice item_text(const CompState* comp, uint64_t index) {
    const CompItem* item = &comp_items(comp)[index];
    return comp_string(comp, item->text_off, item->text_len);
}

static bool set_has(const TextSet* set, const CompState* comp, ByteSlice text) {
    const uint32_t* slots = (const uint32_t*)set->slots.data;
    uint64_t at = hash_text(text) & set->mask;
    while (slots[at] != 0) {
        if (slice_eq(item_text(comp, slots[at] - 1U), text)) {
            return true;
        }
        at = (at + 1U) & set->mask;
    }
    return false;
}

static void set_add(TextSet* set, const CompState* comp, uint64_t index) {
    uint32_t* slots = (uint32_t*)set->slots.data;
    uint64_t at = hash_text(item_text(comp, index)) & set->mask;
    while (slots[at] != 0) {
        at = (at + 1U) & set->mask;
    }
    slots[at] = u32_from_u64(index + 1U);
}

static ExecStatus add_word_item(CompState* comp, ByteSlice text, uint32_t back) {
    CompItem item = { .back = back, .source = COMP_SRC_WORD, .seq = comp->seq };
    ExecStatus st = comp_store(comp, text, &item.filter_off, &item.filter_len);
    if (st != STATUS_OK) {
        return st;
    }
    item.label_off = item.filter_off;
    item.label_len = item.filter_len;
    item.text_off = item.filter_off;
    item.text_len = item.filter_len;
    st = heap_buf_append(&comp->items, &item, (uint64_t)sizeof(item));
    comp->seq += 1U;
    return st;
}

typedef struct {
    TextSet set;
    ByteSlice prefix;
    uint64_t head;
    uint32_t back;
    uint32_t added;
    bool focused;
} WordPass;

static ExecStatus take_word(
    CompState* comp,
    const Buffer* buf,
    const WordOcc* occ,
    WordPass* pass
) {
    uint8_t bytes[WORD_LEN_MAX];
    ExecStatus st = buffer_read(buf, occ->start, occ->len, bytes);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice text = slice_from_parts(bytes, occ->len);
    int32_t score = 0;
    bool wanted = !set_has(&pass->set, comp, text) && !slice_eq(text, pass->prefix)
                  && (pass->prefix.len == 0 || picker_fuzzy_score(text, pass->prefix, &score));
    if (!wanted) {
        return STATUS_OK;
    }
    st = add_word_item(comp, text, pass->back);
    if (st == STATUS_OK) {
        set_add(&pass->set, comp, comp_item_count(comp) - 1U);
        pass->added += 1U;
    }
    return st;
}

static uint64_t first_at_or_after(const WordOcc* occ, uint64_t count, uint64_t pos) {
    uint64_t lo = 0;
    uint64_t hi = count;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (occ[mid].start < pos) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool is_being_typed(const WordOcc* occ, uint64_t head) {
    return occ->start <= head && head <= occ->start + occ->len;
}

static ExecStatus words_nearest_first(
    CompState* comp,
    const Buffer* buf,
    const WordIndex* idx,
    WordPass* pass
) {
    const WordOcc* occ = words_items(idx);
    uint64_t count = words_count(idx);
    uint64_t split = first_at_or_after(occ, count, pass->head);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = split; st == STATUS_OK && i > 0 && pass->added < COMP_WORD_ITEMS_MAX;
         i -= 1U) {
        if (!is_being_typed(&occ[i - 1U], pass->head)) {
            st = take_word(comp, buf, &occ[i - 1U], pass);
        }
    }
    for (uint64_t i = split; st == STATUS_OK && i < count && pass->added < COMP_WORD_ITEMS_MAX;
         i += 1U) {
        if (!is_being_typed(&occ[i], pass->head)) {
            st = take_word(comp, buf, &occ[i], pass);
        }
    }
    return st;
}

static ExecStatus words_in_order(
    CompState* comp,
    const Buffer* buf,
    const WordIndex* idx,
    WordPass* pass
) {
    const WordOcc* occ = words_items(idx);
    uint64_t count = words_count(idx);
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; st == STATUS_OK && i < count && pass->added < COMP_WORD_ITEMS_MAX;
         i += 1U) {
        st = take_word(comp, buf, &occ[i], pass);
    }
    return st;
}

static ExecStatus add_words(Workspace* ws, const EditCtx* ed, const CompCursor* cur) {
    CompState* comp = &ws->comp;
    uint8_t prefix[COMP_WORD_SCAN_MAX];
    uint64_t plen = min_u64(cur->word_back, COMP_WORD_SCAN_MAX);
    ExecStatus st = buffer_read(ed->buf, cur->head - plen, plen, prefix);
    if (st != STATUS_OK) {
        return st;
    }
    WordPass pass = {
        .prefix = slice_from_parts(prefix, plen),
        .head = cur->head,
        .back = comp->word_back,
    };
    st = set_init(&pass.set, comp_item_count(comp) + COMP_WORD_ITEMS_MAX);
    for (uint64_t i = 0; st == STATUS_OK && i < comp_item_count(comp); i += 1U) {
        set_add(&pass.set, comp, i);
    }
    BufferSlot* focus = ed->slot;
    st = st == STATUS_OK ? words_ensure(&focus->words, focus->buf) : st;
    if (st == STATUS_OK) {
        st = words_nearest_first(comp, focus->buf, &focus->words, &pass);
    } else if (st == STATUS_ERR_OVERFLOW) {
        st = STATUS_OK;
    }
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL);
         st == STATUS_OK && !buffer_id_is_null(id) && pass.added < COMP_WORD_ITEMS_MAX;
         id = ws_buffer_next_id(ws, id)) {
        BufferSlot* slot = ws_buffer(ws, id);
        if (slot == focus) {
            continue;
        }
        ExecStatus idx_st = words_ensure(&slot->words, slot->buf);
        if (idx_st == STATUS_OK) {
            st = words_in_order(comp, slot->buf, &slot->words, &pass);
        } else if (idx_st != STATUS_ERR_OVERFLOW) {
            st = idx_st;
        }
    }
    comp->gather_plen = u32_from_u64(plen);
    heap_buf_destroy(&pass.set.slots);
    return st;
}

static ExecStatus add_paths(Workspace* ws, const EditCtx* ed, const CompCursor* cur) {
    uint8_t bytes[COMP_PATH_SCAN_MAX];
    uint64_t take = min_u64(cur->path_len, COMP_PATH_SCAN_MAX);
    ExecStatus st = buffer_read(ed->buf, cur->head - take, take, bytes);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice path = buffer_file_path(ed->buf);
    return comp_paths_gather(
        &ws->comp, slice_from_parts(bytes, take), path, cur->path_back, &ws->comp.seq
    );
}

static ExecStatus add_local(Workspace* ws, const EditCtx* ed, const CompCursor* cur) {
    if (!ws->comp.want_local) {
        return STATUS_OK;
    }
    return ws->comp.path_mode ? add_paths(ws, ed, cur) : add_words(ws, ed, cur);
}

static void truncate_local(CompState* comp) {
    comp->items.len = comp->lsp_items * (uint64_t)sizeof(CompItem);
    comp->strings.len = comp->lsp_strings;
    comp->seq = u32_from_u64(comp->lsp_items);
}

[[nodiscard]] ExecStatus comp_refilter(Workspace* ws) {
    CompState* comp = &ws->comp;
    assert(comp->open);
    EditCtx ed = editor_focus(ws);
    int64_t delta = 0;
    if (ws->mode != MODE_INSERT || !cursor_context(&ed, comp, &delta)
        || delta + (int64_t)comp->word_back < 0) {
        comp_close(ws);
        return STATUS_OK;
    }
    uint64_t plen = (uint64_t)((int64_t)comp->word_back + delta);
    uint64_t head = sel_set_primary(ed.view->sel).head;
    uint8_t prefix_bytes[COMP_PATH_SCAN_MAX];
    if (plen > COMP_PATH_SCAN_MAX || plen > head) {
        comp_close(ws);
        return STATUS_OK;
    }
    ExecStatus st = buffer_read(ed.buf, head - plen, plen, prefix_bytes);
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice prefix = slice_from_parts(prefix_bytes, plen);
    bool dotted = plen > 0 && prefix_bytes[0] == '.';
    if (comp->want_local && !comp->path_mode && plen < comp->gather_plen
        && plen <= COMP_WORD_SCAN_MAX) {
        CompCursor cur = { 0 };
        st = comp_cursor(&ed, &cur);
        if (st == STATUS_OK) {
            cur.word_back = (uint32_t)plen;
            truncate_local(comp);
            st = add_words(ws, &ed, &cur);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    comp->matches.len = 0;
    const CompItem* items = comp_items(comp);
    uint64_t count = comp_item_count(comp);
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        const CompItem* item = &items[i];
        ByteSlice text = comp_string(comp, item->text_off, item->text_len);
        bool local = item->source != COMP_SRC_LSP;
        bool hidden = (item->flags & COMP_FLAG_HIDDEN) != 0 && !dotted;
        if (local && (hidden || slice_eq(text, prefix))) {
            continue;
        }
        int32_t score = 0;
        ByteSlice filter = comp_string(comp, item->filter_off, item->filter_len);
        if (!picker_fuzzy_score(filter, prefix, &score)) {
            continue;
        }
        CompMatch match = { .item = u32_from_u64(i), .score = plen == 0 ? 0 : score };
        st = heap_buf_append(&comp->matches, &match, (uint64_t)sizeof(match));
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (comp_match_count(comp) > 1U) {
        sort_matches(comp, (CompMatch*)comp->matches.data, comp_match_count(comp));
    }
    comp->selected = 0;
    comp->scroll = 0;
    if (comp_match_count(comp) == 0 && !comp->incomplete) {
        comp_close(ws);
    }
    return STATUS_OK;
}

void comp_move(Workspace* ws, bool down) {
    CompState* comp = &ws->comp;
    uint64_t count = comp_match_count(comp);
    if (count == 0) {
        return;
    }
    if (down) {
        comp->selected = comp->selected + 1U >= count ? 0U : comp->selected + 1U;
    } else {
        comp->selected = comp->selected == 0 ? u32_from_u64(count - 1U) : comp->selected - 1U;
    }
    if (comp->selected < comp->scroll) {
        comp->scroll = comp->selected;
    } else if (comp->selected >= comp->scroll + COMP_ROWS) {
        comp->scroll = comp->selected - COMP_ROWS + 1U;
    }
}

void comp_close(Workspace* ws) {
    comp_state_reset(&ws->comp);
    ws->comp.dirs.len = 0;
    ws->comp.armed = false;
}

void comp_close_popups(Workspace* ws) {
    lsp_ui_close_all(&ws->lspui);
    comp_close(ws);
}

static bool has_lsp(Workspace* ws) {
    return lfeat_can_complete(&ws->lsp);
}

[[nodiscard]] ExecStatus comp_open(Workspace* ws, bool manual) {
    if (ws->mode != MODE_INSERT) {
        return STATUS_OK;
    }
    EditCtx ed = editor_focus(ws);
    CompCursor cur = { 0 };
    ExecStatus st = comp_cursor(&ed, &cur);
    if (st != STATUS_OK) {
        return st;
    }
    CompState* comp = &ws->comp;
    bool continuing = comp->open && comp->path_mode && cur.path_len > 0;
    comp_state_reset(comp);
    if (!continuing) {
        comp->dirs.len = 0;
    }
    bool path = cur.path_len > 0;
    comp->armed = false;
    comp->manual = manual;
    comp->path_mode = path;
    comp->buffer = ed.view->buffer.raw;
    comp->line_start = cur.line_start;
    comp->req_col = cur.col;
    comp->word_back = path ? cur.path_back : cur.word_back;
    comp->want_local = manual || path || cur.word_back >= ws->options.completion_min_chars;
    st = add_local(ws, &ed, &cur);
    if (st != STATUS_OK) {
        comp_close(ws);
        return st;
    }
    comp->lsp_items = 0;
    comp->lsp_strings = 0;
    comp->open = true;
    st = comp_refilter(ws);
    if (st != STATUS_OK) {
        return st;
    }
    bool lsp = !path && has_lsp(ws);
    if (lsp) {
        st = lfeat_complete(&ws->lsp);
    } else if (manual && !comp->open) {
        ws_set_message(ws, "no completions");
    }
    return st;
}

[[nodiscard]] ExecStatus comp_lsp_begin(Workspace* ws, const CompCursor* cur) {
    CompState* comp = &ws->comp;
    EditCtx ed = editor_focus(ws);
    comp_state_reset(comp);
    comp->path_mode = false;
    comp->buffer = ed.view->buffer.raw;
    comp->line_start = cur->line_start;
    comp->req_col = cur->col;
    comp->word_back = cur->word_back;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus comp_lsp_finish(Workspace* ws, bool incomplete) {
    CompState* comp = &ws->comp;
    EditCtx ed = editor_focus(ws);
    CompCursor cur = { 0 };
    ExecStatus st = comp_cursor(&ed, &cur);
    if (st != STATUS_OK) {
        comp_close(ws);
        return st;
    }
    comp->lsp_items = comp_item_count(comp);
    comp->lsp_strings = comp->strings.len;
    comp->seq = u32_from_u64(comp->lsp_items);
    comp->incomplete = incomplete;
    st = add_local(ws, &ed, &cur);
    if (st != STATUS_OK) {
        comp_close(ws);
        return st;
    }
    comp->open = true;
    st = comp_refilter(ws);
    if (st == STATUS_OK && !comp->open && comp->manual) {
        ws_set_message(ws, "no completions");
    }
    return st;
}

static bool path_scalar(uint32_t scalar) {
    return scalar >= 0x80U || (scalar < 0x80U && comp_path_byte((uint8_t)scalar));
}

static void arm_if_eligible(Workspace* ws, const CompCursor* cur) {
    CompState* comp = &ws->comp;
    uint32_t min = ws->options.completion_min_chars;
    bool path = cur->path_len > 0 && cur->path_len >= min;
    bool word = cur->word_back > 0 && cur->word_back >= min;
    comp->armed = ws->options.auto_completion && (path || word);
    comp->armed_ns = ws->last_edit_ns;
}

[[nodiscard]] ExecStatus comp_on_typed(Workspace* ws, uint32_t scalar) {
    CompState* comp = &ws->comp;
    EditCtx ed = editor_focus(ws);
    CompCursor cur = { 0 };
    ExecStatus st = comp_cursor(&ed, &cur);
    if (st != STATUS_OK) {
        return st;
    }
    bool word = scalar >= 0x80U || word_is_byte((uint8_t)scalar);
    if (comp->open) {
        if (comp->path_mode && scalar == '/') {
            return ws->options.auto_completion ? comp_open(ws, false) : STATUS_OK;
        }
        bool keep = comp->path_mode ? path_scalar(scalar) : word;
        if (keep) {
            st = comp_refilter(ws);
        } else {
            comp_close(ws);
        }
        if (st != STATUS_OK || comp->open) {
            return st;
        }
    }
    if (ws->options.auto_completion && scalar == '/' && cur.path_len > 0) {
        return comp_open(ws, false);
    }
    arm_if_eligible(ws, &cur);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus comp_on_deleted(Workspace* ws) {
    CompState* comp = &ws->comp;
    ExecStatus st = STATUS_OK;
    if (comp->open) {
        st = comp_refilter(ws);
        if (st != STATUS_OK || comp->open) {
            return st;
        }
    }
    EditCtx ed = editor_focus(ws);
    CompCursor cur = { 0 };
    st = comp_cursor(&ed, &cur);
    if (st != STATUS_OK) {
        return st;
    }
    arm_if_eligible(ws, &cur);
    return STATUS_OK;
}

static uint64_t delay_ns(const Workspace* ws) {
    return (uint64_t)ws->options.completion_delay_ms * NS_PER_MS_U64;
}

[[nodiscard]] ExecStatus comp_tick(Workspace* ws, uint64_t now_ns) {
    CompState* comp = &ws->comp;
    if (!comp->armed) {
        return STATUS_OK;
    }
    if (ws->mode != MODE_INSERT || comp->open || !ws->options.auto_completion) {
        comp->armed = false;
        return STATUS_OK;
    }
    if (now_ns < comp->armed_ns || now_ns - comp->armed_ns < delay_ns(ws)) {
        return STATUS_OK;
    }
    comp->armed = false;
    return comp_open(ws, false);
}

int32_t comp_timeout_ms(const Workspace* ws, uint64_t now_ns) {
    const CompState* comp = &ws->comp;
    if (!comp->armed || ws->mode != MODE_INSERT) {
        return -1;
    }
    uint64_t deadline = comp->armed_ns + delay_ns(ws);
    if (now_ns >= deadline) {
        return 0;
    }
    return i32_from_u64((deadline - now_ns + NS_PER_MS_U64 - 1U) / NS_PER_MS_U64);
}

static bool is_boundary(const Buffer* buf, uint64_t pos) {
    if (pos >= buffer_total_bytes(buf)) {
        return true;
    }
    uint8_t byte = 0;
    return buffer_read(buf, pos, 1, &byte) == STATUS_OK && (byte & 0xC0U) != 0x80U;
}

static ExecStatus push_cursor_edits(
    const EditCtx* ed,
    const CompItem* item,
    ByteSlice text,
    int64_t delta,
    TextEditList* list,
    bool* out_fit
) {
    const SelectionSet* set = ed->view->sel;
    uint64_t count = sel_set_count(set);
    int64_t back = (int64_t)item->back + delta;
    uint64_t total = buffer_total_bytes(ed->buf);
    *out_fit = back >= 0;
    for (uint64_t i = 0; *out_fit && i < count; i += 1U) {
        uint64_t head = sel_set_items(set)[i].head;
        if (head < (uint64_t)back || head + item->fwd > total) {
            *out_fit = false;
            break;
        }
        uint64_t start = head - (uint64_t)back;
        uint64_t end = head + item->fwd;
        if (!is_boundary(ed->buf, start) || !is_boundary(ed->buf, end)) {
            *out_fit = false;
            break;
        }
        ExecStatus st =
            tedit_push(list, start, end, text, i == sel_set_primary_index(set) ? 2U : 1U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus push_extra_edits(
    const Workspace* ws,
    const EditCtx* ed,
    const CompState* comp,
    const CompItem* item,
    TextEditList* list,
    bool* out_fit
) {
    *out_fit = true;
    if (item->extra_count == 0) {
        return STATUS_OK;
    }
    const LspDoc* doc = &ws_buffer_const(ws, ed->view->buffer)->lsp;
    const LspServer* srv = doc->server == 0 ? nullptr : &ws->lsp.servers[doc->server - 1U];
    if (srv == nullptr || doc->state != LSP_DOC_OPEN) {
        *out_fit = false;
        return STATUS_OK;
    }
    const CompExtra* extras = (const CompExtra*)comp->extras.data;
    for (uint32_t k = 0; *out_fit && k < item->extra_count; k += 1U) {
        const CompExtra* e = &extras[item->extra_off + k];
        LspPos from = { .line = e->start_line, .character = e->start_char };
        LspPos to = { .line = e->end_line, .character = e->end_char };
        if (from.line >= lsp_mirror_line_count(&doc->mirror)
            || to.line >= lsp_mirror_line_count(&doc->mirror)) {
            *out_fit = false;
            break;
        }
        uint64_t start = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, from);
        uint64_t end = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, to);
        ByteSlice text = comp_string(comp, e->text_off, e->text_len);
        ExecStatus st = tedit_push(list, start, end, text, 0);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus cursors_after(
    const TextEditList* list,
    const SelectionSet* swept,
    const ChangeSet* changes,
    SelectionSet* out
) {
    const TextEdit* edits = tedit_items(list);
    const Selection* spans = sel_set_items(swept);
    uint64_t count = tedit_count(list);
    bool aligned = sel_set_count(swept) == count;
    uint64_t primary = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        if (edits[i].tag == 0) {
            continue;
        }
        if (edits[i].tag == 2U) {
            primary = sel_set_count(out);
        }
        uint64_t at =
            aligned ? sel_end(spans[i]) : change_map_pos(changes, edits[i].end, ASSOC_AFTER);
        ExecStatus st = sel_set_push(out, sel_point(at));
        if (st != STATUS_OK) {
            return st;
        }
    }
    sel_set_set_primary(out, primary);
    return STATUS_OK;
}

typedef struct {
    TextEditList list;
    SelectionSet* swept;
    SelectionSet* cursors;
    HeapBuf texts;
} AcceptEdit;

static ExecStatus apply_accept(Workspace* ws, EditCtx* ed, AcceptEdit* edit) {
    ExecStatus st = STATUS_OK;
    if (!ed->slot->group_open) {
        st = ed_group_begin(ed);
    }
    if (st == STATUS_OK) {
        st = ed_sweep_other(
            ed, edit->swept, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
            (const ByteSlice*)edit->texts.data, tedit_count(&edit->list)
        );
    }
    if (st == STATUS_OK) {
        st = cursors_after(&edit->list, edit->swept, ws->changes, edit->cursors);
    }
    if (st == STATUS_OK) {
        ed_swap_set(ed, &edit->cursors);
        st = ed_changes_finish(ed, false, ASSOC_AFTER);
    }
    return st;
}

[[nodiscard]] ExecStatus comp_accept(Workspace* ws) {
    CompState* comp = &ws->comp;
    assert(comp->open);
    EditCtx ed = editor_focus(ws);
    int64_t delta = 0;
    uint64_t matches = comp_match_count(comp);
    if (ws->mode != MODE_INSERT || matches == 0 || !cursor_context(&ed, comp, &delta)) {
        comp_close(ws);
        return STATUS_OK;
    }
    const CompMatch* match = &comp_matches(comp)[min_u64(comp->selected, matches - 1U)];
    const CompItem item = comp_items(comp)[match->item];
    AcceptEdit edit = { 0 };
    tedit_init(&edit.list);
    ExecStatus st = sel_set_create(allocator_heap(), &edit.swept);
    if (st == STATUS_OK) {
        st = sel_set_create(allocator_heap(), &edit.cursors);
    }
    if (st != STATUS_OK) {
        sel_set_destroy(edit.cursors);
        sel_set_destroy(edit.swept);
        tedit_destroy(&edit.list);
        heap_buf_destroy(&edit.texts);
        return st;
    }
    heap_buf_init(&edit.texts);
    bool fit = false;
    bool fit_extra = false;
    ByteSlice text = comp_string(comp, item.text_off, item.text_len);
    st = push_cursor_edits(&ed, &item, text, delta, &edit.list, &fit);
    if (st == STATUS_OK && fit) {
        st = push_extra_edits(ws, &ed, comp, &item, &edit.list, &fit_extra);
    }
    if (st == STATUS_OK && fit) {
        st = tedit_prepare(&edit.list, buffer_total_bytes(ed.buf), false);
        fit = st == STATUS_OK && fit_extra;
        st = st == STATUS_ERR_INVALID ? STATUS_OK : st;
    }
    if (st == STATUS_OK && fit) {
        st = tedit_to_set(&edit.list, edit.swept, &edit.texts);
        fit = st == STATUS_OK;
        st = st == STATUS_ERR_INVALID ? STATUS_OK : st;
    }
    if (st == STATUS_OK && !fit) {
        ws_set_message(ws, "completion: the edit does not fit the text");
        comp_close(ws);
    }
    bool reopen = (item.flags & COMP_FLAG_DIR) != 0;
    if (st == STATUS_OK && fit) {
        st = apply_accept(ws, &ed, &edit);
        comp_close(ws);
    }
    heap_buf_destroy(&edit.texts);
    sel_set_destroy(edit.cursors);
    sel_set_destroy(edit.swept);
    tedit_destroy(&edit.list);
    if (st == STATUS_OK && fit && reopen) {
        return comp_open(ws, false);
    }
    return st;
}
