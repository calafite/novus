/*
 * author: Walter Linhares
 * created: 2026-10-10
 * modified: 2026-12-27
 */
#include "selection/surround.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/edit.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/textobj.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    uint8_t bytes[4];
    uint8_t len;
} Delim;

typedef struct {
    Delim open;
    Delim close;
} DelimPair;

typedef struct {
    uint64_t pos;
    uint64_t order;
    bool is_close;
} DelimSite;

static bool valid_key(uint32_t key) {
    return key <= 0x10FFFF && !(key >= 0xD800 && key <= 0xDFFF);
}

static Delim delim_from_ascii(uint8_t byte) {
    return (Delim){ .bytes = { byte, 0, 0, 0 }, .len = 1 };
}

static bool pair_for_key(uint32_t key, DelimPair* out) {
    if (!valid_key(key)) {
        return false;
    }
    uint8_t open = 0;
    uint8_t close = 0;
    if (textobj_pair_for_char(key, &open, &close)) {
        out->open = delim_from_ascii(open);
        out->close = delim_from_ascii(close);
        return true;
    }
    Delim same = { 0 };
    same.len = utf8_encode(key, same.bytes);
    out->open = same;
    out->close = same;
    return true;
}

static bool search_chars_for_key(uint32_t key, uint8_t* open, uint8_t* close) {
    if (key >= 0x80) {
        return false;
    }
    if (!textobj_pair_for_char(key, open, close)) {
        *open = u8_from_u32(key);
        *close = u8_from_u32(key);
    }
    return true;
}

static void snap_set(Scan* scan, SelectionSet* set) {
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        items[i].anchor = scan_snap(scan, items[i].anchor);
        items[i].head = scan_snap(scan, items[i].head);
    }
}

static ExecStatus prepare(Buffer* buf, SelectionSet* set) {
    Scan scan = { 0 };
    scan_init(&scan, buf);
    snap_set(&scan, set);
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}

static ExecStatus commit_group(
    Buffer* buf,
    const SelectionSet* set,
    HeapBuf* post,
    UndoId* out_undo_id
) {
    ExecStatus st = sel_set_encode(set, post);
    if (st != STATUS_OK) {
        return st;
    }
    return buffer_commit_edit(buf, slice_from_parts(post->data, post->len), out_undo_id);
}

[[nodiscard]] ExecStatus surround_add(
    Buffer* buf,
    SelectionSet* set,
    uint32_t key,
    UndoId* out_undo_id
) {
    assert(buf != nullptr);
    assert(set != nullptr);
    DelimPair pair = { 0 };
    if (!pair_for_key(key, &pair)) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = prepare(buf, set);
    if (st != STATUS_OK) {
        return st;
    }
    HeapBuf pre = { 0 };
    HeapBuf post = { 0 };
    heap_buf_init(&pre);
    heap_buf_init(&post);
    ByteSlice open = slice_from_parts(pair.open.bytes, pair.open.len);
    ByteSlice close = slice_from_parts(pair.close.bytes, pair.close.len);
    SelEditSpec before = { .kind = SEL_EDIT_INSERT_BEFORE, .landing = SEL_LAND_KEEP };
    SelEditSpec after = { .kind = SEL_EDIT_INSERT_AFTER, .landing = SEL_LAND_KEEP };

    st = sel_set_encode(set, &pre);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = buffer_begin_edit(buf, slice_from_parts(pre.data, pre.len));
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = sel_edit_sweep(buf, set, before, &open, 1, nullptr);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = sel_edit_sweep(buf, set, after, &close, 1, nullptr);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        items[i] = sel_from_range(
            sel_start(items[i]) - open.len, sel_end(items[i]) + close.len, sel_is_forward(items[i])
        );
    }
    st = commit_group(buf, set, &post, out_undo_id);

cleanup:
    heap_buf_destroy(&pre);
    heap_buf_destroy(&post);
    return st;
}

static int32_t compare_sites(const void* lhs, const void* rhs) {
    const DelimSite* a = lhs;
    const DelimSite* b = rhs;
    if (a->pos != b->pos) {
        return a->pos < b->pos ? -1 : 1;
    }
    if (a->order != b->order) {
        return a->order < b->order ? -1 : 1;
    }
    return 0;
}

static ExecStatus collect_sites(
    Buffer* buf,
    const SelectionSet* set,
    uint8_t open,
    uint8_t close,
    HeapBuf* sites,
    uint64_t* out_count
) {
    Scan scan = { 0 };
    scan_init(&scan, buf);
    uint64_t count = sel_set_count(set);
    ExecStatus st = heap_buf_resize(sites, count * 2 * (uint64_t)sizeof(DelimSite));
    if (st != STATUS_OK) {
        return st;
    }
    DelimSite* out = (DelimSite*)sites->data;
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t cursor = scan_cursor(&scan, sel_set_items(set)[i]);
        uint64_t open_pos = 0;
        uint64_t close_pos = 0;
        if (!textobj_find_pair(&scan, open, close, cursor, 1, &open_pos, &close_pos)) {
            return scan.status != STATUS_OK ? scan.status : STATUS_ERR_NOT_FOUND;
        }
        out[2 * i] = (DelimSite){ .pos = open_pos, .order = 2 * i, .is_close = false };
        out[2 * i + 1] = (DelimSite){ .pos = close_pos, .order = 2 * i + 1, .is_close = true };
    }
    qsort(out, count * 2, sizeof(DelimSite), compare_sites);
    uint64_t unique = 0;
    for (uint64_t i = 0; i < count * 2; i += 1) {
        if (unique == 0 || out[unique - 1].pos != out[i].pos) {
            out[unique] = out[i];
            unique += 1;
        }
    }
    *out_count = unique;
    return STATUS_OK;
}

static ExecStatus rewrite_delimiters(
    Buffer* buf,
    SelectionSet* set,
    uint8_t open,
    uint8_t close,
    const DelimPair* replacement,
    UndoId* out_undo_id
) {
    HeapBuf sites = { 0 };
    HeapBuf texts = { 0 };
    HeapBuf pre = { 0 };
    HeapBuf post = { 0 };
    HeapBuf was_filled = { 0 };
    SelectionSet targets = { 0 };
    ChangeSet* changes = nullptr;
    heap_buf_init(&sites);
    heap_buf_init(&texts);
    heap_buf_init(&pre);
    heap_buf_init(&post);
    heap_buf_init(&was_filled);
    sel_set_init(&targets);

    uint64_t site_count = 0;
    ExecStatus st = change_set_create(allocator_heap(), &changes);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = collect_sites(buf, set, open, close, &sites, &site_count);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    const DelimSite* site_items = (const DelimSite*)sites.data;
    uint64_t text_count = replacement != nullptr ? site_count : 0;
    st = heap_buf_resize(&texts, text_count * (uint64_t)sizeof(ByteSlice));
    if (st == STATUS_OK) {
        st = heap_buf_resize(&was_filled, sel_set_count(set));
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }
    ByteSlice* text_items = (ByteSlice*)texts.data;
    for (uint64_t i = 0; i < site_count; i += 1) {
        st = sel_set_push(
            &targets, (Selection){ .anchor = site_items[i].pos, .head = site_items[i].pos + 1 }
        );
        if (st != STATUS_OK) {
            goto cleanup;
        }
        if (replacement != nullptr) {
            const Delim* d = site_items[i].is_close ? &replacement->close : &replacement->open;
            text_items[i] = slice_from_parts(d->bytes, d->len);
        }
    }
    for (uint64_t i = 0; i < sel_set_count(set); i += 1) {
        was_filled.data[i] = sel_is_empty(sel_set_items(set)[i]) ? 0 : 1;
    }
    uint64_t original_count = sel_set_count(set);

    st = sel_set_encode(set, &pre);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = buffer_begin_edit(buf, slice_from_parts(pre.data, pre.len));
    if (st != STATUS_OK) {
        goto cleanup;
    }
    SelEditSpec spec = { .kind = SEL_EDIT_REPLACE, .landing = SEL_LAND_COVER };
    st = sel_edit_sweep(buf, &targets, spec, text_items, text_count, changes);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = sel_set_map(set, changes, SEL_MAP_FORWARD, ASSOC_AFTER);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    if (sel_set_count(set) == original_count) {
        Scan scan = { 0 };
        scan_init(&scan, buf);
        Selection* items = sel_set_items_mut(set);
        for (uint64_t i = 0; i < original_count; i += 1) {
            if (was_filled.data[i] != 0 && sel_is_empty(items[i]) && items[i].head < scan.total) {
                items[i] = scan_cell(&scan, items[i].head);
            }
        }
        if (scan.status != STATUS_OK) {
            st = scan.status;
            goto cleanup;
        }
        st = sel_set_normalize(set);
        if (st != STATUS_OK) {
            goto cleanup;
        }
    }
    st = commit_group(buf, set, &post, out_undo_id);

cleanup:
    heap_buf_destroy(&sites);
    heap_buf_destroy(&texts);
    heap_buf_destroy(&pre);
    heap_buf_destroy(&post);
    heap_buf_destroy(&was_filled);
    sel_set_destroy(&targets);
    change_set_destroy(changes);
    return st;
}

[[nodiscard]] ExecStatus surround_delete(
    Buffer* buf,
    SelectionSet* set,
    uint32_t key,
    UndoId* out_undo_id
) {
    assert(buf != nullptr);
    assert(set != nullptr);
    uint8_t open = 0;
    uint8_t close = 0;
    if (!search_chars_for_key(key, &open, &close)) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = prepare(buf, set);
    if (st != STATUS_OK) {
        return st;
    }
    return rewrite_delimiters(buf, set, open, close, nullptr, out_undo_id);
}

[[nodiscard]] ExecStatus surround_replace(
    Buffer* buf,
    SelectionSet* set,
    uint32_t from_key,
    uint32_t to_key,
    UndoId* out_undo_id
) {
    assert(buf != nullptr);
    assert(set != nullptr);
    uint8_t open = 0;
    uint8_t close = 0;
    DelimPair replacement = { 0 };
    if (!search_chars_for_key(from_key, &open, &close) || !pair_for_key(to_key, &replacement)) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = prepare(buf, set);
    if (st != STATUS_OK) {
        return st;
    }
    return rewrite_delimiters(buf, set, open, close, &replacement, out_undo_id);
}
