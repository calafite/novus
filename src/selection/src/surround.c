/*
 * author: Walter Linhares
 * created: 2026-10-10
 * modified: 2026-12-31
 */
#include "selection/surround.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/edit.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "selection/textobj.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdlib.h>

typedef struct {
    u8 bytes[4];
    u8 len;
} Delim;

typedef struct {
    Delim open;
    Delim close;
} DelimPair;

typedef struct {
    u64 position;
    u64 order;
    bool is_close;
} DelimSite;

typedef struct {
    Buffer* buffer;
    SelectionSet* set;
    u8 open;
    u8 close;
    const DelimPair* replacement;
} RewriteRequest;

typedef struct {
    ByteBuffer* sites;
    ByteBuffer* texts;
    ByteBuffer* pre_blob;
    ByteBuffer* post_blob;
    ByteBuffer* was_filled;
    SelectionSet* targets;
    ChangeSet* changes;
} RewriteScratch;

/**
 * test whether a codepoint is a valid Unicode scalar value.
 *
 * @param key candidate codepoint value
 * @return true when key lies outside surrogates and within Unicode range
 */
[[nodiscard]] static bool valid_key(u32 key) {
    return key <= 0x10FFFFU && !(key >= 0xD800U && key <= 0xDFFFU);
}

/**
 * construct a single-byte ASCII delimiter descriptor.
 *
 * @param byte ASCII delimiter byte
 * @return delimiter storing byte with length one
 */
[[nodiscard]] static Delim delim_from_ascii(u8 byte) {
    return (Delim){ .bytes = { byte, 0U, 0U, 0U }, .len = 1U };
}

/**
 * resolve a Unicode surround key into opening and closing UTF-8 delimiters.
 *
 * @param key unicode scalar codepoint naming the delimiter pair
 * @param out_pair non-null output receiving resolved delimiters
 * @return true when key is a valid Unicode scalar value
 */
[[nodiscard]] static bool pair_for_key(u32 key, DelimPair* out_pair) {
    if (!valid_key(key)) {
        return false;
    }
    u8 open = 0U;
    u8 close = 0U;
    if (textobj_pair_char(key, &open, &close)) {
        out_pair->open = delim_from_ascii(open);
        out_pair->close = delim_from_ascii(close);
        return true;
    }
    Delim same = { 0 };
    same.len = utf8_encode(key, same.bytes);
    out_pair->open = same;
    out_pair->close = same;
    return true;
}

/**
 * resolve an ASCII search key into open and close bytes for deletion or replacement.
 *
 * @param key candidate ASCII delimiter codepoint
 * @param out_open non-null output receiving open byte
 * @param out_close non-null output receiving close byte
 * @return true when key is ASCII
 */
[[nodiscard]] static bool search_chars_for_key(u32 key, u8* out_open, u8* out_close) {
    if (key >= 0x80U) {
        return false;
    }
    if (!textobj_pair_char(key, out_open, out_close)) {
        *out_open = narrow_u8(key);
        *out_close = narrow_u8(key);
    }
    return true;
}

/**
 * snap every endpoint in a selection set downward to grapheme boundaries.
 *
 * @param scan active buffer scanner
 * @param set selection set snapped in place
 */
static void snap_set(Scan* scan, SelectionSet* set) {
    const u64 count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < count; index += 1U) {
        items[index].anchor = scan_snap(scan, items[index].anchor);
        items[index].head = scan_snap(scan, items[index].head);
    }
}

/**
 * copy a selection set for a surround edit, snapped to grapheme boundaries and normalized.
 *
 * @param buffer target buffer
 * @param set selection set to copy
 * @param out_work non-null output receiving the caller-owned copy
 * @return execution status; STATUS_OK on success or allocation/read error
 */
[[nodiscard]] static ExecStatus prepare(
    const Buffer* buffer,
    const SelectionSet* set,
    SelectionSet** out_work
) {
    SelectionSet* work = nullptr;
    TRY(sel_set_clone(buffer_allocator(buffer), set, &work));
    Scan scan = { 0 };
    scan_init(&scan, buffer);
    snap_set(&scan, work);
    ExecStatus status = scan.status;
    if (status == STATUS_OK) {
        status = sel_set_normalize(work);
    }
    if (status != STATUS_OK) {
        sel_set_destroy(work);
        return status;
    }
    *out_work = work;
    return STATUS_OK;
}

/**
 * encode post-edit selections and commit an open buffer edit group.
 *
 * @param group active edit transaction
 * @param set updated selection set to persist
 * @param post_blob byte buffer receiving encoded post selections
 * @param out_undo_id optional output receiving resulting undo node id
 * @return execution status; STATUS_OK on success or encode/commit error
 */
[[nodiscard]] static ExecStatus commit_group(
    BufferEdit* group,
    const SelectionSet* set,
    ByteBuffer* post_blob,
    UndoId* out_undo_id
) {
    TRY(sel_set_encode(set, post_blob));
    return buffer_edit_commit(group, byte_buffer_slice(post_blob), out_undo_id);
}

/**
 * wrap every selection with delimiter characters matching key in one undo group.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null selection set snapped, normalized, and updated on success only
 * @param key unicode codepoint naming the delimiter pair
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success, invalid key, or edit error
 */
[[nodiscard]] ExecStatus surround_add(
    Buffer* buffer,
    SelectionSet* set,
    u32 key,
    UndoId* out_undo_id
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    DelimPair pair = { 0 };
    if (!pair_for_key(key, &pair)) {
        return STATUS_ERR_INVALID;
    }
    SelectionSet* work = nullptr;
    TRY(prepare(buffer, set, &work));

    const Allocator allocator = buffer_allocator(buffer);
    ByteBuffer* pre_blob = nullptr;
    ByteBuffer* post_blob = nullptr;
    BufferEdit group = { 0 };
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &pre_blob));
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &post_blob));

    const ByteSlice open = slice_from_parts(pair.open.bytes, pair.open.len);
    const ByteSlice close = slice_from_parts(pair.close.bytes, pair.close.len);
    const SelEditSpec before = { .kind = SEL_EDIT_INSERT_BEFORE, .landing = SEL_LAND_KEEP };
    const SelEditSpec after = { .kind = SEL_EDIT_INSERT_AFTER, .landing = SEL_LAND_KEEP };

    TRY_CLEANUP(sel_set_encode(work, pre_blob));
    TRY_CLEANUP(buffer_edit_begin(buffer, byte_buffer_slice(pre_blob), &group));
    TRY_CLEANUP(sel_edit_sweep(buffer, work, before, (SelEditTexts){ &open, 1U }, nullptr));
    TRY_CLEANUP(sel_edit_sweep(buffer, work, after, (SelEditTexts){ &close, 1U }, nullptr));

    const u64 count = sel_set_count(work);
    Selection* items = sel_set_items_mut(work);
    for (u64 index = 0U; index < count; index += 1U) {
        items[index] = sel_from_range(
            sel_start(items[index]) - open.len, sel_end(items[index]) + close.len,
            sel_is_forward(items[index])
        );
    }
    TRY_CLEANUP(commit_group(&group, work, post_blob, out_undo_id));
    sel_set_swap(set, work);

cleanup:
    buffer_edit_abort(&group);
    sel_set_destroy(work);
    byte_buffer_destroy(pre_blob);
    byte_buffer_destroy(post_blob);
    return status;
}

/**
 * compare two delimiter sites by buffer position and then original order.
 *
 * @param lhs pointer to first DelimSite
 * @param rhs pointer to second DelimSite
 * @return negative, zero, or positive ordering value for qsort
 */
[[nodiscard]] static i32 compare_sites(const void* lhs, const void* rhs) {
    const DelimSite* left = reinterpret_cast(const DelimSite*, lhs);
    const DelimSite* right = reinterpret_cast(const DelimSite*, rhs);
    if (left->position != right->position) {
        if (left->position < right->position) {
            return -1;
        }
        return 1;
    }
    if (left->order != right->order) {
        if (left->order < right->order) {
            return -1;
        }
        return 1;
    }
    return 0;
}

/**
 * gather, sort, and deduplicate surrounding delimiter sites for every selection.
 *
 * @param request buffer, selections, and target delimiter bytes
 * @param sites destination byte buffer resized to hold DelimSite entries
 * @param out_count non-null output receiving deduplicated site count
 * @return execution status; STATUS_OK on success or not-found/read/OOM error
 */
[[nodiscard]] static ExecStatus collect_sites(
    const RewriteRequest* request,
    ByteBuffer* sites,
    u64* out_count
) {
    Scan scan = { 0 };
    scan_init(&scan, request->buffer);
    const u64 count = sel_set_count(request->set);
    TRY(byte_buffer_resize(sites, count * 2U * static_cast(u64, sizeof(DelimSite))));
    DelimSite* entries = reinterpret_cast(DelimSite*, byte_buffer_mutable_data(sites));
    for (u64 index = 0U; index < count; index += 1U) {
        const TextObjPairQuery query = {
            .open = request->open,
            .close = request->close,
            .cursor = scan_cursor(&scan, sel_set_items(request->set)[index]),
            .level = 1U,
        };
        TextObjPairSpan span = { 0 };
        if (!textobj_find_pair(&scan, query, &span)) {
            if (scan.status != STATUS_OK) {
                return scan.status;
            }
            return STATUS_ERR_NOT_FOUND;
        }
        entries[2U * index] = (DelimSite){
            .position = span.open,
            .order = 2U * index,
            .is_close = false,
        };
        entries[2U * index + 1U] = (DelimSite){
            .position = span.close,
            .order = 2U * index + 1U,
            .is_close = true,
        };
    }
    qsort(entries, static_cast(usize, count * 2U), sizeof(DelimSite), compare_sites);
    u64 unique = 0U;
    for (u64 index = 0U; index < count * 2U; index += 1U) {
        if (unique == 0U || entries[unique - 1U].position != entries[index].position) {
            entries[unique] = entries[index];
            unique += 1U;
        }
    }
    *out_count = unique;
    return STATUS_OK;
}

/**
 * release all temporary buffers allocated for a delimiter rewrite operation.
 *
 * @param scratch scratch bundle whose fields may be null
 */
static void destroy_scratch(RewriteScratch* scratch) {
    byte_buffer_destroy(scratch->sites);
    byte_buffer_destroy(scratch->texts);
    byte_buffer_destroy(scratch->pre_blob);
    byte_buffer_destroy(scratch->post_blob);
    byte_buffer_destroy(scratch->was_filled);
    sel_set_destroy(scratch->targets);
    change_set_destroy(scratch->changes);
}

/**
 * allocate all temporary buffers needed for a delimiter rewrite operation.
 *
 * @param scratch destination scratch bundle initialized to null on failure
 * @param allocator valid allocator owning the scratch buffers
 * @return execution status; STATUS_OK on success or OOM error
 */
[[nodiscard]] static ExecStatus init_scratch(RewriteScratch* scratch, Allocator allocator) {
    *scratch = (RewriteScratch){ 0 };
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &scratch->sites));
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &scratch->texts));
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &scratch->pre_blob));
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &scratch->post_blob));
    TRY_CLEANUP(byte_buffer_create(allocator, 0U, &scratch->was_filled));
    TRY_CLEANUP(sel_set_create(allocator, &scratch->targets));
    TRY_CLEANUP(change_set_create(allocator, &scratch->changes));
    return STATUS_OK;

cleanup:
    destroy_scratch(scratch);
    return status;
}

/**
 * build target selections, replacement slices, and filled flags for a rewrite.
 *
 * @param request rewrite specification
 * @param scratch allocated scratch bundle containing sorted sites
 * @param site_count number of deduplicated delimiter sites
 * @return execution status; STATUS_OK on success or OOM error
 */
[[nodiscard]] static ExecStatus populate_targets(
    const RewriteRequest* request,
    RewriteScratch* scratch,
    u64 site_count
) {
    const DelimSite* entries = reinterpret_cast(const DelimSite*, byte_buffer_data(scratch->sites));
    u64 text_count = 0U;
    if (request->replacement != nullptr) {
        text_count = site_count;
    }
    TRY(byte_buffer_resize(scratch->texts, text_count * static_cast(u64, sizeof(ByteSlice))));
    TRY(byte_buffer_resize(scratch->was_filled, sel_set_count(request->set)));

    ByteSlice* text_items = reinterpret_cast(ByteSlice*, byte_buffer_mutable_data(scratch->texts));
    for (u64 index = 0U; index < site_count; index += 1U) {
        const Selection target = {
            .anchor = entries[index].position,
            .head = entries[index].position + 1U,
        };
        TRY(sel_set_push(scratch->targets, target));
        if (request->replacement != nullptr) {
            const Delim* delim = &request->replacement->open;
            if (entries[index].is_close) {
                delim = &request->replacement->close;
            }
            text_items[index] = slice_from_parts(delim->bytes, delim->len);
        }
    }
    u8* filled = byte_buffer_mutable_data(scratch->was_filled);
    const u64 sel_count = sel_set_count(request->set);
    for (u64 index = 0U; index < sel_count; index += 1U) {
        filled[index] = 1U;
        if (sel_is_empty(sel_set_items(request->set)[index])) {
            filled[index] = 0U;
        }
    }
    return STATUS_OK;
}

/**
 * expand collapsed selections that were non-empty prior to delimiter deletion.
 *
 * @param buffer target buffer after delimiter rewrite
 * @param set selection set mapped through rewrite changes
 * @param filled byte array marking originally non-empty selections
 * @param original_count selection count before the rewrite
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] static ExecStatus restore_filled_selections(
    const Buffer* buffer,
    SelectionSet* set,
    const u8* filled,
    u64 original_count
) {
    if (sel_set_count(set) != original_count) {
        return STATUS_OK;
    }
    Scan scan = { 0 };
    scan_init(&scan, buffer);
    Selection* items = sel_set_items_mut(set);
    for (u64 index = 0U; index < original_count; index += 1U) {
        if (filled[index] == 0U || !sel_is_empty(items[index])) {
            continue;
        }
        if (items[index].head < scan.total) {
            items[index] = scan_cell(&scan, items[index].head);
        }
    }
    if (scan.status != STATUS_OK) {
        return scan.status;
    }
    return sel_set_normalize(set);
}

/**
 * delete or replace surrounding ASCII delimiter pairs in a single undo group.
 *
 * @param request rewrite specification including optional replacement pair
 * @param out_undo_id optional output receiving resulting undo node id
 * @return execution status; STATUS_OK on success or not-found/edit error
 */
[[nodiscard]] static ExecStatus rewrite_delimiters(
    const RewriteRequest* request,
    UndoId* out_undo_id
) {
    RewriteScratch scratch = { 0 };
    BufferEdit group = { 0 };
    TRY(init_scratch(&scratch, buffer_allocator(request->buffer)));
    ExecStatus status = STATUS_OK;
    u64 site_count = 0U;
    TRY_CLEANUP(collect_sites(request, scratch.sites, &site_count));
    TRY_CLEANUP(populate_targets(request, &scratch, site_count));

    const u64 original_count = sel_set_count(request->set);
    u64 text_count = 0U;
    if (request->replacement != nullptr) {
        text_count = site_count;
    }
    const ByteSlice* text_items =
        reinterpret_cast(const ByteSlice*, byte_buffer_data(scratch.texts));

    TRY_CLEANUP(sel_set_encode(request->set, scratch.pre_blob));
    TRY_CLEANUP(buffer_edit_begin(request->buffer, byte_buffer_slice(scratch.pre_blob), &group));
    const SelEditSpec spec = { .kind = SEL_EDIT_REPLACE, .landing = SEL_LAND_COVER };
    TRY_CLEANUP(sel_edit_sweep(
        request->buffer, scratch.targets, spec, (SelEditTexts){ text_items, text_count },
        scratch.changes
    ));
    TRY_CLEANUP(sel_set_map(request->set, scratch.changes, SEL_MAP_FORWARD, ASSOC_AFTER));
    TRY_CLEANUP(restore_filled_selections(
        request->buffer, request->set, byte_buffer_data(scratch.was_filled), original_count
    ));
    TRY_CLEANUP(commit_group(&group, request->set, scratch.post_blob, out_undo_id));

cleanup:
    buffer_edit_abort(&group);
    destroy_scratch(&scratch);
    return status;
}

/**
 * delete the nearest surrounding ASCII delimiter pair for every selection.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null selection set snapped, normalized, and updated on success only
 * @param key ASCII codepoint naming the pair to delete
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success or invalid/not-found/edit error
 */
[[nodiscard]] ExecStatus surround_delete(
    Buffer* buffer,
    SelectionSet* set,
    u32 key,
    UndoId* out_undo_id
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    u8 open = 0U;
    u8 close = 0U;
    if (!search_chars_for_key(key, &open, &close)) {
        return STATUS_ERR_INVALID;
    }
    SelectionSet* work = nullptr;
    TRY(prepare(buffer, set, &work));
    const RewriteRequest request = {
        .buffer = buffer,
        .set = work,
        .open = open,
        .close = close,
        .replacement = nullptr,
    };
    const ExecStatus status = rewrite_delimiters(&request, out_undo_id);
    if (status == STATUS_OK) {
        sel_set_swap(set, work);
    }
    sel_set_destroy(work);
    return status;
}

/**
 * replace the nearest surrounding ASCII delimiter pair for every selection.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null selection set snapped, normalized, and updated on success only
 * @param from_key ASCII codepoint naming the existing delimiter pair
 * @param to_key unicode codepoint naming the replacement delimiter pair
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success or invalid/not-found/edit error
 */
[[nodiscard]] ExecStatus surround_replace(
    Buffer* buffer,
    SelectionSet* set,
    u32 from_key,
    u32 to_key,
    UndoId* out_undo_id
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    u8 open = 0U;
    u8 close = 0U;
    DelimPair replacement = { 0 };
    if (!search_chars_for_key(from_key, &open, &close) || !pair_for_key(to_key, &replacement)) {
        return STATUS_ERR_INVALID;
    }
    SelectionSet* work = nullptr;
    TRY(prepare(buffer, set, &work));
    const RewriteRequest request = {
        .buffer = buffer,
        .set = work,
        .open = open,
        .close = close,
        .replacement = &replacement,
    };
    const ExecStatus status = rewrite_delimiters(&request, out_undo_id);
    if (status == STATUS_OK) {
        sel_set_swap(set, work);
    }
    sel_set_destroy(work);
    return status;
}
