#include "selection/edit.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

static uint64_t shifted(uint64_t pos, uint64_t ins_acc, uint64_t del_acc) {
    return pos + ins_acc - del_acc;
}

static Selection landed(
    SelLanding landing,
    SelEditKind kind,
    Selection old,
    uint64_t actual_pos,
    uint64_t text_len,
    uint64_t ins_before,
    uint64_t del_before
) {
    bool forward = sel_is_forward(old);
    switch (landing) {
    case SEL_LAND_COVER:
        return sel_from_range(actual_pos, actual_pos + text_len, forward);
    case SEL_LAND_BEFORE:
        return sel_point(actual_pos);
    case SEL_LAND_AFTER:
        return sel_point(actual_pos + text_len);
    case SEL_LAND_KEEP:
        break;
    }
    if (kind == SEL_EDIT_REPLACE) {
        return sel_from_range(actual_pos, actual_pos + text_len, forward);
    }
    uint64_t ins = kind == SEL_EDIT_INSERT_BEFORE ? ins_before + text_len : ins_before;
    return sel_from_range(
        shifted(sel_start(old), ins, del_before),
        shifted(sel_end(old), ins, del_before),
        forward
    );
}

[[nodiscard]] ExecStatus sel_edit_sweep(
    Buffer* buf,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count,
    ChangeSet* out_changes
) {
    assert(buf != nullptr);
    assert(set != nullptr);
    assert(buf->open_gen != 0);
    assert(sel_set_is_normalized(set));
    uint64_t count = sel_set_count(set);
    assert(text_count == 0 || text_count == 1 || text_count == count);
    assert(texts != nullptr || text_count == 0);
    if (out_changes != nullptr) {
        change_set_clear(out_changes);
    }
    Selection* items = sel_set_items_mut(set);
    uint64_t ins_acc = 0;
    uint64_t del_acc = 0;
    for (uint64_t i = 0; i < count; i += 1) {
        Selection old = items[i];
        ByteSlice text = slice_empty();
        if (text_count == 1) {
            text = texts[0];
        } else if (text_count != 0) {
            text = texts[i];
        }
        uint64_t pre_pos = sel_start(old);
        uint64_t pre_del = 0;
        switch (spec.kind) {
        case SEL_EDIT_REPLACE:
            pre_del = sel_len(old);
            break;
        case SEL_EDIT_INSERT_BEFORE:
            break;
        case SEL_EDIT_INSERT_AFTER:
            pre_pos = sel_end(old);
            break;
        }
        uint64_t actual_pos = 0;
        uint64_t actual_del = 0;
        ExecStatus st = buffer_edit_replace(
            buf,
            shifted(pre_pos, ins_acc, del_acc),
            pre_del,
            text,
            &actual_pos,
            &actual_del
        );
        if (st != STATUS_OK) {
            return st;
        }
        if (out_changes != nullptr) {
            st = change_set_record_open(out_changes, actual_pos, actual_del, text.len);
            if (st != STATUS_OK) {
                return st;
            }
        }
        items[i] = landed(spec.landing, spec.kind, old, actual_pos, text.len, ins_acc, del_acc);
        ins_acc += text.len;
        del_acc += actual_del;
    }
    return sel_set_normalize(set);
}

[[nodiscard]] ExecStatus sel_edit_apply(
    Buffer* buf,
    SelectionSet* set,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count,
    UndoId* out_undo_id
) {
    assert(buf != nullptr);
    assert(set != nullptr);
    HeapBuf pre = { 0 };
    HeapBuf post = { 0 };
    heap_buf_init(&pre);
    heap_buf_init(&post);

    ExecStatus st = sel_set_encode(set, &pre);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = buffer_begin_edit(buf, slice_from_parts(pre.data, pre.len));
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = sel_edit_sweep(buf, set, spec, texts, text_count, nullptr);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = sel_set_encode(set, &post);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = buffer_commit_edit(buf, slice_from_parts(post.data, post.len), out_undo_id);

cleanup:
    heap_buf_destroy(&pre);
    heap_buf_destroy(&post);
    return st;
}
