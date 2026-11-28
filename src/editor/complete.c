#include "editor/complete.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/picker.h"
#include "editor/textedit.h"
#include "editor/workspace.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/ui.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

bool comp_is_word_byte(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
        || (byte >= '0' && byte <= '9') || byte == '_' || byte >= 0x80U;
}

[[nodiscard]] ExecStatus comp_cursor(const EditCtx* ed, CompCursor* out) {
    uint64_t head = sel_set_primary(&ed->view->sel).head;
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
    uint64_t take = min_u64(col, COMP_WORD_SCAN_MAX);
    uint8_t bytes[COMP_WORD_SCAN_MAX];
    st = buffer_read(ed->buf, head - take, take, bytes);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t back = 0;
    while (back < take && comp_is_word_byte(bytes[take - back - 1U])) {
        back += 1U;
    }
    *out = (CompCursor){
        .head = head,
        .line_start = line_start,
        .line_end = line_end,
        .col = (uint32_t)col,
        .word_back = (uint32_t)back,
    };
    return STATUS_OK;
}

static bool cursor_context(const EditCtx* ed, const LspCompletion* comp, int64_t* out_delta) {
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

static int compare_matches(const LspCompMatch* a, const LspCompMatch* b) {
    if (a->score != b->score) {
        return a->score > b->score ? -1 : 1;
    }
    return a->item < b->item ? -1 : (a->item > b->item ? 1 : 0);
}

static void sift_down(LspCompMatch* m, uint64_t start, uint64_t end) {
    uint64_t root = start;
    while (root * 2U + 1U < end) {
        uint64_t child = root * 2U + 1U;
        if (child + 1U < end && compare_matches(&m[child], &m[child + 1U]) < 0) {
            child += 1U;
        }
        if (compare_matches(&m[root], &m[child]) >= 0) {
            return;
        }
        LspCompMatch tmp = m[root];
        m[root] = m[child];
        m[child] = tmp;
        root = child;
    }
}

static void sort_matches(LspCompMatch* m, uint64_t count) {
    for (uint64_t start = count / 2U; start > 0; start -= 1U) {
        sift_down(m, start - 1U, count);
    }
    for (uint64_t end = count; end > 1U; end -= 1U) {
        LspCompMatch tmp = m[0];
        m[0] = m[end - 1U];
        m[end - 1U] = tmp;
        sift_down(m, 0, end - 1U);
    }
}

[[nodiscard]] ExecStatus comp_refilter(Workspace* ws) {
    LspCompletion* comp = &ws->lspui.comp;
    assert(comp->open);
    EditCtx ed = editor_focus(ws);
    int64_t delta = 0;
    if (ws->mode != MODE_INSERT || !cursor_context(&ed, comp, &delta)
        || delta + (int64_t)comp->word_back < 0) {
        lsp_ui_close_completion(&ws->lspui);
        return STATUS_OK;
    }
    uint64_t plen = (uint64_t)((int64_t)comp->word_back + delta);
    uint64_t head = sel_set_primary(&ed.view->sel).head;
    uint8_t prefix[COMP_WORD_SCAN_MAX];
    if (plen > COMP_WORD_SCAN_MAX || plen > head) {
        lsp_ui_close_completion(&ws->lspui);
        return STATUS_OK;
    }
    ExecStatus st = buffer_read(ed.buf, head - plen, plen, prefix);
    if (st != STATUS_OK) {
        return st;
    }
    comp->matches.len = 0;
    const LspCompItem* items = lsp_comp_items(comp);
    uint64_t count = lsp_comp_item_count(comp);
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        int32_t score = 0;
        ByteSlice filter = lsp_comp_string(comp, items[i].filter_off, items[i].filter_len);
        if (!picker_fuzzy_score(filter, slice_from_parts(prefix, plen), &score)) {
            continue;
        }
        LspCompMatch match = { .item = u32_from_u64(i), .score = plen == 0 ? 0 : score };
        st = heap_buf_append(&comp->matches, &match, (uint64_t)sizeof(match));
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (plen > 0) {
        sort_matches((LspCompMatch*)comp->matches.data, lsp_comp_match_count(comp));
    }
    comp->selected = 0;
    comp->scroll = 0;
    if (lsp_comp_match_count(comp) == 0 && !comp->incomplete) {
        lsp_ui_close_completion(&ws->lspui);
    }
    return STATUS_OK;
}

void comp_move(Workspace* ws, bool down) {
    LspCompletion* comp = &ws->lspui.comp;
    uint64_t count = lsp_comp_match_count(comp);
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
    } else if (comp->selected >= comp->scroll + LSP_COMPLETION_ROWS) {
        comp->scroll = comp->selected - LSP_COMPLETION_ROWS + 1U;
    }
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
    const LspCompItem* item,
    ByteSlice text,
    int64_t delta,
    TextEditList* list,
    bool* out_fit
) {
    const SelectionSet* set = &ed->view->sel;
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
        ExecStatus st = tedit_push(list, start, end, text, i == set->primary ? 2U : 1U);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus push_extra_edits(
    const Workspace* ws,
    const EditCtx* ed,
    const LspCompletion* comp,
    const LspCompItem* item,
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
    const LspCompExtra* extras = (const LspCompExtra*)comp->extras.data;
    for (uint32_t k = 0; *out_fit && k < item->extra_count; k += 1U) {
        const LspCompExtra* e = &extras[item->extra_off + k];
        if (e->start.line >= lsp_mirror_line_count(&doc->mirror)
            || e->end.line >= lsp_mirror_line_count(&doc->mirror)) {
            *out_fit = false;
            break;
        }
        uint64_t start = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, e->start);
        uint64_t end = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, e->end);
        ByteSlice text = lsp_comp_string(comp, e->text_off, e->text_len);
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
        uint64_t at = aligned ? sel_end(spans[i])
                              : change_map_pos(changes, edits[i].end, ASSOC_AFTER);
        ExecStatus st = sel_set_push(out, sel_point(at));
        if (st != STATUS_OK) {
            return st;
        }
    }
    out->primary = primary;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus comp_accept(Workspace* ws) {
    LspCompletion* comp = &ws->lspui.comp;
    assert(comp->open);
    EditCtx ed = editor_focus(ws);
    int64_t delta = 0;
    uint64_t matches = lsp_comp_match_count(comp);
    if (ws->mode != MODE_INSERT || matches == 0 || !cursor_context(&ed, comp, &delta)) {
        lsp_ui_close_completion(&ws->lspui);
        return STATUS_OK;
    }
    const LspCompMatch* match = &lsp_comp_matches(comp)[min_u64(comp->selected, matches - 1U)];
    const LspCompItem item = lsp_comp_items(comp)[match->item];
    TextEditList list = { 0 };
    SelectionSet swept = { 0 };
    SelectionSet cursors = { 0 };
    HeapBuf texts = { 0 };
    tedit_init(&list);
    sel_set_init(&swept);
    sel_set_init(&cursors);
    heap_buf_init(&texts);
    bool fit = false;
    bool fit_extra = false;
    ByteSlice text = lsp_comp_string(comp, item.text_off, item.text_len);
    ExecStatus st = push_cursor_edits(&ed, &item, text, delta, &list, &fit);
    if (st == STATUS_OK && fit) {
        st = push_extra_edits(ws, &ed, comp, &item, &list, &fit_extra);
    }
    if (st == STATUS_OK && fit) {
        st = tedit_prepare(&list, buffer_total_bytes(ed.buf), false);
        fit = st == STATUS_OK && fit_extra;
        st = st == STATUS_ERR_INVALID ? STATUS_OK : st;
    }
    if (st == STATUS_OK && fit) {
        st = tedit_to_set(&list, &swept, &texts);
        fit = st == STATUS_OK;
        st = st == STATUS_ERR_INVALID ? STATUS_OK : st;
    }
    if (st == STATUS_OK && !fit) {
        ws_set_message(ws, "completion: the edit does not fit the text");
        lsp_ui_close_completion(&ws->lspui);
    }
    if (st == STATUS_OK && fit) {
        if (!ed.slot->group_open) {
            st = ed_group_begin(&ed);
        }
        if (st == STATUS_OK) {
            st = ed_sweep_other(
                &ed, &swept, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
                (const ByteSlice*)texts.data, tedit_count(&list)
            );
        }
        if (st == STATUS_OK) {
            st = cursors_after(&list, &swept, &ws->changes, &cursors);
        }
        if (st == STATUS_OK) {
            ed_swap_set(&ed, &cursors);
            st = ed_changes_finish(&ed, false, ASSOC_AFTER);
        }
        lsp_ui_close_completion(&ws->lspui);
    }
    heap_buf_destroy(&texts);
    sel_set_destroy(&cursors);
    sel_set_destroy(&swept);
    tedit_destroy(&list);
    return st;
}
