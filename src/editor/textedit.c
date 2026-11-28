#include "editor/textedit.h"

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "lsp/ui.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

void tedit_init(TextEditList* list) {
    heap_buf_init(&list->edits);
    heap_buf_init(&list->text);
}

void tedit_destroy(TextEditList* list) {
    heap_buf_destroy(&list->edits);
    heap_buf_destroy(&list->text);
}

void tedit_clear(TextEditList* list) {
    list->edits.len = 0;
    list->text.len = 0;
}

uint64_t tedit_count(const TextEditList* list) {
    return list->edits.len / (uint64_t)sizeof(TextEdit);
}

const TextEdit* tedit_items(const TextEditList* list) {
    return (const TextEdit*)list->edits.data;
}

ByteSlice tedit_text(const TextEditList* list, const TextEdit* edit) {
    return slice_from_parts(list->text.data + edit->text_off, edit->text_len);
}

[[nodiscard]] ExecStatus tedit_push(
    TextEditList* list,
    uint64_t start,
    uint64_t end,
    ByteSlice text,
    uint32_t tag
) {
    if (tedit_count(list) >= LSP_EDITS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TextEdit edit = {
        .start = start,
        .end = end,
        .text_off = list->text.len,
        .text_len = text.len,
        .order = u32_from_u64(tedit_count(list)),
        .tag = tag,
    };
    ExecStatus st = heap_buf_append(&list->text, text.ptr, text.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(&list->edits, &edit, (uint64_t)sizeof(edit));
    }
    return st;
}

static int compare_edits(const void* a, const void* b) {
    const TextEdit* ea = a;
    const TextEdit* eb = b;
    if (ea->start != eb->start) {
        return ea->start < eb->start ? -1 : 1;
    }
    if (ea->end != eb->end) {
        return ea->end < eb->end ? -1 : 1;
    }
    if (ea->order != eb->order) {
        return ea->order < eb->order ? -1 : 1;
    }
    return 0;
}

static ExecStatus merge_edits(TextEditList* list) {
    TextEdit* items = (TextEdit*)list->edits.data;
    uint64_t count = tedit_count(list);
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    uint64_t kept = 0;
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        TextEdit cur = items[i];
        ByteSlice cur_text = slice_from_parts(list->text.data + cur.text_off, cur.text_len);
        uint64_t off = text.len;
        st = heap_buf_append(&text, cur_text.ptr, cur_text.len);
        while (st == STATUS_OK && i + 1U < count && items[i + 1U].start == cur.end
               && (cur.start == cur.end || items[i + 1U].start == items[i + 1U].end)) {
            TextEdit next = items[i + 1U];
            st = heap_buf_append(&text, list->text.data + next.text_off, next.text_len);
            cur.end = next.end;
            cur.text_len += next.text_len;
            i += 1U;
        }
        cur.text_off = off;
        items[kept] = cur;
        kept += 1U;
    }
    if (st != STATUS_OK) {
        heap_buf_destroy(&text);
        return st;
    }
    list->edits.len = kept * (uint64_t)sizeof(TextEdit);
    heap_buf_destroy(&list->text);
    list->text = text;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tedit_prepare(TextEditList* list, uint64_t total, bool merge_touching) {
    TextEdit* items = (TextEdit*)list->edits.data;
    uint64_t count = tedit_count(list);
    if (count > 1U) {
        qsort(items, (size_t)count, sizeof(TextEdit), compare_edits);
    }
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].start > items[i].end || items[i].end > total) {
            return STATUS_ERR_INVALID;
        }
        if (i > 0 && items[i].start < items[i - 1U].end) {
            return STATUS_ERR_INVALID;
        }
    }
    return merge_touching ? merge_edits(list) : STATUS_OK;
}

[[nodiscard]] ExecStatus tedit_to_set(
    const TextEditList* list,
    SelectionSet* out_set,
    HeapBuf* out_texts
) {
    const TextEdit* items = tedit_items(list);
    uint64_t count = tedit_count(list);
    ExecStatus st = heap_buf_resize(out_texts, count * (uint64_t)sizeof(ByteSlice));
    ByteSlice* texts = (ByteSlice*)out_texts->data;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        texts[i] = tedit_text(list, &items[i]);
        st = sel_set_push(out_set, sel_from_range(items[i].start, items[i].end, true));
    }
    if (st == STATUS_OK) {
        st = sel_set_normalize(out_set);
    }
    if (st == STATUS_OK && sel_set_count(out_set) != count) {
        return STATUS_ERR_INVALID;
    }
    return st;
}

static ExecStatus apply_group(
    Workspace* ws,
    BufferId buffer,
    SelectionSet* edits,
    const HeapBuf* texts,
    uint64_t count
) {
    BufferSlot* slot = ws_buffer(ws, buffer);
    ViewId focus = ws->focus;
    bool use_view = buffer_id_eq(ws_view_const(ws, focus)->buffer, buffer);
    HeapBuf* blob = &ws->scratch_buf;
    blob->len = 0;
    ExecStatus st = sel_set_encode(use_view ? &ws_view(ws, focus)->sel : edits, blob);
    if (st == STATUS_OK) {
        st = buffer_begin_edit(&slot->buf, slice_from_parts(blob->data, blob->len));
    }
    if (st == STATUS_OK) {
        st = sel_edit_sweep(
            &slot->buf, edits, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
            (const ByteSlice*)texts->data, count, &ws->changes
        );
    }
    if (st == STATUS_OK) {
        st = ws_remap_views(ws, buffer, VIEW_NULL, &ws->changes);
    }
    if (st == STATUS_OK) {
        blob->len = 0;
        st = sel_set_encode(use_view ? &ws_view(ws, focus)->sel : edits, blob);
    }
    if (st == STATUS_OK) {
        st = buffer_commit_edit(&slot->buf, slice_from_parts(blob->data, blob->len), nullptr);
    }
    return st;
}

[[nodiscard]] ExecStatus tedit_apply(Workspace* ws, BufferId buffer, TextEditList* list) {
    assert(ws != nullptr);
    assert(!ws_buffer_const(ws, buffer)->group_open);
    const Buffer* buf = &ws_buffer_const(ws, buffer)->buf;
    ExecStatus st = tedit_prepare(list, buffer_total_bytes(buf), true);
    if (st != STATUS_OK || tedit_count(list) == 0) {
        return st;
    }
    SelectionSet edits = { 0 };
    HeapBuf texts = { 0 };
    sel_set_init(&edits);
    heap_buf_init(&texts);
    st = tedit_to_set(list, &edits, &texts);
    if (st == STATUS_OK) {
        st = apply_group(ws, buffer, &edits, &texts, tedit_count(list));
    }
    heap_buf_destroy(&texts);
    sel_set_destroy(&edits);
    return st;
}
