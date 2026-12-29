/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-29
 */
#include "complete.h"
#include "comp_accept.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "comp_paths.h"
#include "comp_types.h"
#include "snippet.h"
#include "editor.h"
#include "picker.h"
#include "textedit.h"
#include "words.h"
#include "workspace_internal.h"
#include "lsp/feature.h"
#include "lsp/ui.h"
#include "selection/selection.h"

#include <assert.h>

static constexpr u32 HASH_SEED = 2166136261U;
static constexpr u32 HASH_PRIME = 16777619U;
static constexpr u64 NS_PER_MS_U64 = 1000000ULL;

typedef struct {
    const EditCtx* edit;
    const u8* bytes;
    u64 head;
    u64 take;
    u64 column;
    u64 back;
} SnipBoundary;

/**
 * detect an at-sign trigger using the true preceding byte.
 *
 * @param boundary scan inputs for the candidate trigger.
 * @param out_at destination for whether a trigger exists.
 * @param out_back destination for trigger replacement width.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus snip_boundary_check(
    SnipBoundary boundary,
    bool* out_at,
    u32* out_back
) {
    *out_at = false;
    *out_back = 0U;
    if (boundary.back >= boundary.take) {
        return STATUS_OK;
    }
    if (boundary.bytes[boundary.take - boundary.back - 1U] != '@') {
        return STATUS_OK;
    }
    u64 at = boundary.take - boundary.back - 1U;
    bool is_boundary = at == 0U || !word_is_byte(boundary.bytes[at - 1U]);
    if (at == 0U && boundary.take < boundary.column) {
        u8 previous = 0U;
        TRY(buffer_read(boundary.edit->buf, boundary.head - boundary.take - 1U, 1U, &previous));
        is_boundary = !word_is_byte(previous);
    }
    if (is_boundary) {
        *out_at = true;
        *out_back = u32_from_u64(boundary.back + 1U);
    }
    return STATUS_OK;
}

typedef struct {
    ByteBuffer* slots;
    u64 mask;
} TextSet;

typedef struct {
    TextSet set;
    ByteSlice prefix;
    u64 head;
    u32 back;
    u32 added;
    bool focused;
} WordPass;

typedef struct {
    const CompItem* item;
    ByteSlice text;
    i64 delta;
} CursorEditSpec;

typedef struct {
    TextEditList list;
    SelectionSet* swept;
    SelectionSet* cursors;
    ByteBuffer* texts;
} AcceptEdit;

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * inspects the primary cursor to record its line bounds, column, identifier
 * prefix length, and trailing path token lengths.
 *
 * @param edit active edit context, must not be null.
 * @param out destination cursor snapshot, must not be null.
 * @return success on read, or a buffer read or overflow error.
 */
[[nodiscard]] ExecStatus comp_cursor(const EditCtx* edit, CompCursor* out) {
    assert(edit != nullptr);
    assert(out != nullptr);

    u64 head = sel_set_primary(edit->view->sel).head;
    u64 line = 0;
    u64 line_start = 0;
    ExecStatus status = buffer_line_at(edit->buf, head, &line, &line_start);
    if (status != STATUS_OK) {
        return status;
    }
    u64 line_end = 0;
    u64 range_start = 0;
    status = buffer_line_range(edit->buf, line, &range_start, &line_end);
    if (status != STATUS_OK) {
        return status;
    }
    u64 column = head - line_start;
    if (column > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 take = min_u64(column, COMP_PATH_SCAN_MAX);
    u8 bytes[COMP_PATH_SCAN_MAX];
    status = buffer_read(edit->buf, head - take, take, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    u64 word_limit = min_u64(take, COMP_WORD_SCAN_MAX);
    u64 back = 0;
    while (back < word_limit && word_is_byte(bytes[take - back - 1U])) {
        back += 1U;
    }
    u32 path_len = 0;
    u32 path_back = 0;
    if (!comp_path_token(slice_from_parts(bytes, take), &path_len, &path_back)) {
        path_len = 0;
        path_back = 0;
    }
    bool snip_at = false;
    u32 snip_back = 0U;
    TRY(snip_boundary_check(
        (SnipBoundary){
            .edit = edit,
            .bytes = bytes,
            .head = head,
            .take = take,
            .column = column,
            .back = back,
        },
        &snip_at, &snip_back
    ));
    *out = (CompCursor){
        .head = head,
        .line_start = line_start,
        .line_end = line_end,
        .col = u32_from_u64(column),
        .word_back = u32_from_u64(back),
        .path_len = path_len,
        .path_back = path_back,
        .snip_back = snip_back,
        .snip_at = snip_at,
    };
    return STATUS_OK;
}

/**
 * checks whether the primary cursor remains in the buffer and line of the active
 * completion request and computes its column delta since request time.
 *
 * @param edit active edit context, must not be null.
 * @param comp active completion state, must not be null.
 * @param out_delta destination for signed column offset from request column.
 * @return true when the cursor is still on the same buffer and line.
 */
bool comp_cursor_context(const EditCtx* edit, const CompState* comp, i64* out_delta) {
    assert(edit != nullptr);
    assert(comp != nullptr);
    assert(out_delta != nullptr);

    if (!buffer_id_eq(edit->view->buffer, (BufferId){ .raw = comp->buffer })) {
        return false;
    }
    CompCursor cursor = { 0 };
    if (comp_cursor(edit, &cursor) != STATUS_OK || cursor.line_start != comp->line_start) {
        return false;
    }
    *out_delta = static_cast(i64, cursor.col) - static_cast(i64, comp->req_col);
    return true;
}

/**
 * orders two candidate matches by descending score, then ascending source,
 * sequence number, and item index.
 *
 * @param comp completion state owning the candidate items, must not be null.
 * @param left first match entry, must not be null.
 * @param right second match entry, must not be null.
 * @return negative if left ranks before right, positive if after, zero if equal.
 */
static i32 compare_matches(const CompState* comp, const CompMatch* left, const CompMatch* right) {
    assert(comp != nullptr);
    assert(left != nullptr);
    assert(right != nullptr);

    if (left->score != right->score) {
        if (left->score > right->score) {
            return -1;
        }
        return 1;
    }
    const CompItem* items = comp_items(comp);
    const CompItem* item_left = &items[left->item];
    const CompItem* item_right = &items[right->item];
    if (item_left->source != item_right->source) {
        if (item_left->source < item_right->source) {
            return -1;
        }
        return 1;
    }
    if (item_left->seq != item_right->seq) {
        if (item_left->seq < item_right->seq) {
            return -1;
        }
        return 1;
    }
    if (left->item < right->item) {
        return -1;
    }
    if (left->item > right->item) {
        return 1;
    }
    return 0;
}

/**
 * restores the max-heap invariant downward from start within the match slice.
 *
 * @param comp completion state owning the candidate items, must not be null.
 * @param matches match array being heaped, must not be null.
 * @param start root index to sift down.
 * @param end exclusive upper index bound.
 */
static void sift_down(const CompState* comp, CompMatch* matches, u64 start, u64 end) {
    u64 root = start;
    while (root * 2U + 1U < end) {
        u64 child = root * 2U + 1U;
        if (child + 1U < end && compare_matches(comp, &matches[child], &matches[child + 1U]) < 0) {
            child += 1U;
        }
        if (compare_matches(comp, &matches[root], &matches[child]) >= 0) {
            return;
        }
        CompMatch tmp = matches[root];
        matches[root] = matches[child];
        matches[child] = tmp;
        root = child;
    }
}

/**
 * sorts completion matches in place using heapsort according to rank order.
 *
 * @param comp completion state owning the candidate items, must not be null.
 * @param matches match array to sort, must not be null.
 * @param count number of elements in the match array.
 */
static void sort_matches(const CompState* comp, CompMatch* matches, u64 count) {
    for (u64 start = count / 2U; start > 0; start -= 1U) {
        sift_down(comp, matches, start - 1U, count);
    }
    for (u64 end = count; end > 1U; end -= 1U) {
        CompMatch tmp = matches[0];
        matches[0] = matches[end - 1U];
        matches[end - 1U] = tmp;
        sift_down(comp, matches, 0, end - 1U);
    }
}

/**
 * computes a 32-bit FNV-1a hash over a byte slice.
 *
 * @param text byte slice to hash.
 * @return 32-bit hash value.
 */
static u32 hash_text(ByteSlice text) {
    u32 hash = HASH_SEED;
    for (u64 index = 0; index < text.len; index += 1U) {
        hash = (hash ^ text.ptr[index]) * HASH_PRIME;
    }
    return hash;
}

/**
 * initializes a power-of-two open-addressing hash set sized for expected items.
 *
 * @param set hash set to initialize, must not be null.
 * @param expected minimum expected entry count.
 * @return success on allocation, or out-of-memory.
 */
static ExecStatus set_init(TextSet* set, Allocator allocator, u64 expected) {
    u64 cap = 64;
    while (cap < expected * 2U) {
        cap *= 2U;
    }
    set->slots = nullptr;
    set->mask = cap - 1U;
    ExecStatus status = byte_buffer_create(allocator, 0, &set->slots);
    if (status == STATUS_OK) {
        status = byte_buffer_resize(set->slots, cap * static_cast(u64, sizeof(u32)));
    }
    return status;
}

/**
 * returns the insertion text slice for the candidate item at index.
 *
 * @param comp completion state owning the candidate items, must not be null.
 * @param index candidate item index.
 * @return insertion text slice from the state string pool.
 */
static ByteSlice item_text(const CompState* comp, u64 index) {
    const CompItem* item = &comp_items(comp)[index];
    return comp_string(comp, item->text_off, item->text_len);
}

/**
 * reports whether the deduplication set already contains an item matching text.
 *
 * @param set deduplication set to query, must not be null.
 * @param comp completion state owning stored item strings, must not be null.
 * @param text candidate insertion text to look up.
 * @return true when text is already present in the set.
 */
static bool set_has(const TextSet* set, const CompState* comp, ByteSlice text) {
    const u32* slots =
        reinterpret_cast(const u32*, reinterpret_cast(const void*, byte_buffer_data(set->slots)));
    u64 slot = hash_text(text) & set->mask;
    while (slots[slot] != 0) {
        if (slice_eq(item_text(comp, slots[slot] - 1U), text)) {
            return true;
        }
        slot = (slot + 1U) & set->mask;
    }
    return false;
}

/**
 * inserts the candidate item at index into the deduplication set.
 *
 * @param set deduplication set to update, must not be null.
 * @param comp completion state owning stored item strings, must not be null.
 * @param index candidate item index to record.
 */
static void set_add(TextSet* set, const CompState* comp, u64 index) {
    u32* slots =
        reinterpret_cast(u32*, reinterpret_cast(void*, byte_buffer_mutable_data(set->slots)));
    u64 slot = hash_text(item_text(comp, index)) & set->mask;
    while (slots[slot] != 0) {
        slot = (slot + 1U) & set->mask;
    }
    slots[slot] = u32_from_u64(index + 1U);
}

/**
 * appends a word completion item to the completion state and advances seq.
 *
 * @param comp completion state to update, must not be null.
 * @param text identifier text for label, filter, and insertion.
 * @param back byte count before cursor replaced by this item.
 * @return success on append, or out-of-memory.
 */
static ExecStatus add_word_item(CompState* comp, ByteSlice text, u32 back) {
    CompItem item = { .back = back, .source = COMP_SRC_WORD, .seq = comp->seq };
    ExecStatus status = comp_store(comp, text, &item.filter_off, &item.filter_len);
    if (status != STATUS_OK) {
        return status;
    }
    item.label_off = item.filter_off;
    item.label_len = item.filter_len;
    item.text_off = item.filter_off;
    item.text_len = item.filter_len;
    TRY(ensure_buf(&comp->items, comp->allocator));
    status = byte_buffer_append(
        comp->items, slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item))
    );
    comp->seq += 1U;
    return status;
}

/**
 * reads one word occurrence from buffer and adds it as a completion candidate
 * if unseen, distinct from the prefix, and matching any non-empty prefix.
 *
 * @param comp completion state to append to, must not be null.
 * @param buffer source buffer containing the word, must not be null.
 * @param occ word span inside the buffer, must not be null.
 * @param pass shared word-gathering state and deduplication set, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
static ExecStatus take_word(
    CompState* comp,
    const Buffer* buffer,
    const WordOcc* occ,
    WordPass* pass
) {
    u8 bytes[WORD_LEN_MAX];
    ExecStatus status = buffer_read(buffer, occ->start, occ->len, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    ByteSlice text = slice_from_parts(bytes, occ->len);
    if (set_has(&pass->set, comp, text) || slice_eq(text, pass->prefix)) {
        return STATUS_OK;
    }
    i32 score = 0;
    if (pass->prefix.len > 0 && !picker_fuzzy_score(text, pass->prefix, &score)) {
        return STATUS_OK;
    }
    status = add_word_item(comp, text, pass->back);
    if (status == STATUS_OK) {
        set_add(&pass->set, comp, comp_item_count(comp) - 1U);
        pass->added += 1U;
    }
    return status;
}

/**
 * finds the first word occurrence whose start offset is at or after offset.
 *
 * @param occ sorted word occurrence array, must not be null when count > 0.
 * @param count number of entries in the array.
 * @param offset target byte offset.
 * @return lowest index with start >= offset, or count if none.
 */
static u64 first_at_or_after(const WordOcc* occ, u64 count, u64 offset) {
    u64 lo = 0;
    u64 hi = count;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2U;
        if (occ[mid].start < offset) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/**
 * reports whether head falls inside or at the edge of the given word span.
 *
 * @param occ word occurrence to inspect, must not be null.
 * @param head cursor byte offset.
 * @return true when head lies within the occurrence span.
 */
static bool is_being_typed(const WordOcc* occ, u64 head) {
    return occ->start <= head && head <= occ->start + occ->len;
}

/**
 * gathers word candidates from the focused buffer radiating outward from the
 * cursor position so nearer words receive lower sequence numbers.
 *
 * @param comp completion state receiving items, must not be null.
 * @param buffer focused buffer, must not be null.
 * @param index word index of the focused buffer, must not be null.
 * @param pass shared word-gathering pass state, must not be null.
 * @return success on completion, or a read or allocation error.
 */
static ExecStatus words_nearest_first(
    CompState* comp,
    const Buffer* buffer,
    const WordIndex* index,
    WordPass* pass
) {
    const WordOcc* occ = words_items(index);
    u64 count = words_count(index);
    u64 split = first_at_or_after(occ, count, pass->head);
    ExecStatus status = STATUS_OK;
    for (u64 occurrence_index = split;
         status == STATUS_OK && occurrence_index > 0 && pass->added < COMP_WORD_ITEMS_MAX;
         occurrence_index -= 1U) {
        if (!is_being_typed(&occ[occurrence_index - 1U], pass->head)) {
            status = take_word(comp, buffer, &occ[occurrence_index - 1U], pass);
        }
    }
    for (u64 occurrence_index = split;
         status == STATUS_OK && occurrence_index < count && pass->added < COMP_WORD_ITEMS_MAX;
         occurrence_index += 1U) {
        if (!is_being_typed(&occ[occurrence_index], pass->head)) {
            status = take_word(comp, buffer, &occ[occurrence_index], pass);
        }
    }
    return status;
}

/**
 * gathers word candidates sequentially from a non-focused open buffer.
 *
 * @param comp completion state receiving items, must not be null.
 * @param buffer open buffer to scan, must not be null.
 * @param index word index for the buffer, must not be null.
 * @param pass shared word-gathering pass state, must not be null.
 * @return success on completion, or a read or allocation error.
 */
static ExecStatus words_in_order(
    CompState* comp,
    const Buffer* buffer,
    const WordIndex* index,
    WordPass* pass
) {
    const WordOcc* occ = words_items(index);
    u64 count = words_count(index);
    ExecStatus status = STATUS_OK;
    for (u64 occurrence_index = 0;
         status == STATUS_OK && occurrence_index < count && pass->added < COMP_WORD_ITEMS_MAX;
         occurrence_index += 1U) {
        status = take_word(comp, buffer, &occ[occurrence_index], pass);
    }
    return status;
}

/**
 * gathers identifier word completions from the focused buffer and other open
 * workspace buffers, skipping duplicates and overflows.
 *
 * @param workspace active workspace, must not be null.
 * @param edit focused edit context, must not be null.
 * @param cursor request cursor snapshot, must not be null.
 * @return success on completion, or a read or allocation error.
 */
static ExecStatus add_words(Workspace* workspace, const EditCtx* edit, const CompCursor* cursor) {
    CompState* comp = &workspace->comp;
    u8 prefix[COMP_WORD_SCAN_MAX];
    u64 plen = min_u64(cursor->word_back, COMP_WORD_SCAN_MAX);
    ExecStatus status = buffer_read(edit->buf, cursor->head - plen, plen, prefix);
    if (status != STATUS_OK) {
        return status;
    }
    WordPass pass = {
        .prefix = slice_from_parts(prefix, plen),
        .head = cursor->head,
        .back = comp->word_back,
    };
    status = set_init(&pass.set, workspace->allocator, comp_item_count(comp) + COMP_WORD_ITEMS_MAX);
    for (u64 item_index = 0; status == STATUS_OK && item_index < comp_item_count(comp);
         item_index += 1U) {
        set_add(&pass.set, comp, item_index);
    }
    BufferSlot* focus = edit->slot;
    if (status == STATUS_OK) {
        status = words_ensure(&focus->words, focus->buf);
    }
    if (status == STATUS_OK) {
        status = words_nearest_first(comp, focus->buf, &focus->words, &pass);
    } else if (status == STATUS_ERR_OVERFLOW) {
        status = STATUS_OK;
    }
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL);
         status == STATUS_OK && !buffer_id_is_null(id) && pass.added < COMP_WORD_ITEMS_MAX;
         id = ws_next_buffer(workspace, id)) {
        BufferSlot* slot = ws_buffer(workspace, id);
        if (slot == focus) {
            continue;
        }
        ExecStatus idx_status = words_ensure(&slot->words, slot->buf);
        if (idx_status == STATUS_OK) {
            status = words_in_order(comp, slot->buf, &slot->words, &pass);
        } else if (idx_status != STATUS_ERR_OVERFLOW) {
            status = idx_status;
        }
    }
    comp->gather_plen = u32_from_u64(plen);
    byte_buffer_destroy(pass.set.slots);
    return status;
}

/**
 * gathers filesystem path completions for the path token preceding the cursor.
 *
 * @param workspace active workspace, must not be null.
 * @param edit focused edit context, must not be null.
 * @param cursor request cursor snapshot, must not be null.
 * @return success on completion, or a read or directory gather error.
 */
static ExecStatus add_paths(Workspace* workspace, const EditCtx* edit, const CompCursor* cursor) {
    u8 bytes[COMP_PATH_SCAN_MAX];
    u64 take = min_u64(cursor->path_len, COMP_PATH_SCAN_MAX);
    ExecStatus status = buffer_read(edit->buf, cursor->head - take, take, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    ByteSlice path = buffer_file_path(edit->buf);
    return comp_paths_gather(
        &workspace->comp, slice_from_parts(bytes, take), path, cursor->path_back,
        &workspace->comp.seq
    );
}

/**
 * appends one snippet candidate, sharing its stored name between the label and
 * the replacement text, which also carries the trigger.
 *
 * @param comp completion state receiving the candidate, must not be null.
 * @param view snippet definition to offer, must not be null.
 * @param back bytes replaced before the request cursor, including the trigger.
 * @return success, overflow when a pool cap is exceeded, or out-of-memory.
 */
static ExecStatus add_snippet(CompState* comp, const SnipView* view, u32 back) {
    CompItem item = {
        .back = back,
        .seq = comp->seq,
        .source = COMP_SRC_SNIPPET,
        .ref = view->id,
    };
    TRY(comp_store(comp, SLICE_LIT("@"), &item.text_off, &item.text_len));
    TRY(comp_store(comp, view->name, &item.label_off, &item.label_len));
    item.text_len += item.label_len;
    item.filter_off = item.label_off;
    item.filter_len = item.label_len;
    TRY(comp_store(comp, view->detail, &item.detail_off, &item.detail_len));
    TRY(ensure_buf(&comp->items, comp->allocator));
    TRY(byte_buffer_append(
        comp->items, slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item))
    ));
    comp->seq += 1U;
    return STATUS_OK;
}

/**
 * appends every snippet available in the buffer's language when the cursor
 * follows a trigger. automatic requests offer none while auto-completion is off.
 *
 * @param workspace active workspace, must not be null.
 * @param edit focused edit context, must not be null.
 * @param cursor current cursor snapshot, must not be null.
 * @return success on completion or skip, or a candidate storage error.
 */
static ExecStatus add_snippets(
    Workspace* workspace,
    const EditCtx* edit,
    const CompCursor* cursor
) {
    CompState* comp = &workspace->comp;
    const bool enabled = workspace->options.auto_completion || comp->manual;
    if (!cursor->snip_at || !enabled) {
        return STATUS_OK;
    }
    const i64 moved = static_cast(i64, cursor->col) - static_cast(i64, comp->req_col);
    const i64 back = static_cast(i64, cursor->snip_back) - moved;
    if (back < 0 || back > static_cast(i64, UINT32_MAX)) {
        return STATUS_OK;
    }
    ByteSlice language = slice_empty();
    static_cast(void, ws_buffer_language(workspace, edit->slot, &language));
    u32 index = 0U;
    SnipView view = { 0 };
    while (snip_reg_next(workspace->snippets, language, &index, &view)) {
        TRY(add_snippet(comp, &view, static_cast(u32, back)));
    }
    return STATUS_OK;
}

/**
 * populates local completion items (paths or words) when enabled for the
 * active completion request.
 *
 * @param workspace active workspace, must not be null.
 * @param edit focused edit context, must not be null.
 * @param cursor request cursor snapshot, must not be null.
 * @return success on completion, or a local gather error.
 */
static ExecStatus add_local(Workspace* workspace, const EditCtx* edit, const CompCursor* cursor) {
    TRY(add_snippets(workspace, edit, cursor));
    if (!workspace->comp.want_local) {
        return STATUS_OK;
    }
    if (workspace->comp.path_mode) {
        return add_paths(workspace, edit, cursor);
    }
    return add_words(workspace, edit, cursor);
}

/**
 * discards previously gathered local items while preserving any LSP items.
 *
 * @param comp completion state to truncate, must not be null.
 */
static void truncate_local(CompState* comp) {
    if (comp->items != nullptr) {
        const ExecStatus status =
            byte_buffer_resize(comp->items, comp->lsp_items * static_cast(u64, sizeof(CompItem)));
        assert(status == STATUS_OK);
        static_cast(void, status);
    }
    if (comp->strings != nullptr) {
        const ExecStatus status = byte_buffer_resize(comp->strings, comp->lsp_strings);
        assert(status == STATUS_OK);
        static_cast(void, status);
    }
    comp->seq = u32_from_u64(comp->lsp_items);
}

/**
 * regathers local word completions when the prefix shortened below the length
 * used during the initial word scan.
 *
 * @param workspace active workspace, must not be null.
 * @param edit focused edit context, must not be null.
 * @param plen current prefix byte length before the cursor.
 * @return success on completion or skip, or a cursor or word gather error.
 */
static ExecStatus regather_words(Workspace* workspace, const EditCtx* edit, u64 plen) {
    CompState* comp = &workspace->comp;
    if (!comp->want_local || comp->path_mode) {
        return STATUS_OK;
    }
    if (plen >= comp->gather_plen || plen > COMP_WORD_SCAN_MAX) {
        return STATUS_OK;
    }
    CompCursor cursor = { 0 };
    ExecStatus status = comp_cursor(edit, &cursor);
    if (status != STATUS_OK) {
        return status;
    }
    cursor.word_back = u32_from_u64(plen);
    truncate_local(comp);
    return add_local(workspace, edit, &cursor);
}

/**
 * return the snippet name prefix following the nearest at sign.
 *
 * @param prefix current completion text, possibly containing path context.
 * @return borrowed name prefix after the last at sign, or the full prefix.
 */
[[nodiscard]] static ByteSlice snippet_prefix(ByteSlice prefix) {
    for (u64 index = prefix.len; index > 0U; index -= 1U) {
        if (prefix.ptr[index - 1U] == '@') {
            return slice_sub(prefix, index, prefix.len);
        }
    }
    return prefix;
}

/**
 * reports whether the typed prefix still contains a snippet trigger.
 *
 * only path prefixes include the trigger; other prefixes start after it, and
 * their popup closes when it is deleted.
 *
 * @param comp completion state, must not be null.
 * @param prefix current typed prefix slice.
 * @return true when snippets may still be offered.
 */
static bool trigger_present(const CompState* comp, ByteSlice prefix) {
    if (!comp->path_mode) {
        return true;
    }
    for (u64 index = 0U; index < prefix.len; index += 1U) {
        if (prefix.ptr[index] == '@') {
            return true;
        }
    }
    return false;
}

/**
 * scores all stored completion items against prefix and appends matching
 * entries to comp->matches.
 *
 * @param comp completion state holding items and destination matches, must not be null.
 * @param prefix current typed prefix slice.
 * @param dotted true when the prefix begins with a dot to show hidden entries.
 * @return success on completion, or out-of-memory.
 */
static ExecStatus collect_matches(CompState* comp, ByteSlice prefix, bool dotted) {
    byte_buffer_clear(comp->matches);
    const bool triggered = trigger_present(comp, prefix);
    const CompItem* items = comp_items(comp);
    u64 count = comp_item_count(comp);
    for (u64 item_index = 0; item_index < count; item_index += 1U) {
        const CompItem* item = &items[item_index];
        ByteSlice text = comp_string(comp, item->text_off, item->text_len);
        bool local = item->source != COMP_SRC_LSP;
        bool hidden = (item->flags & COMP_FLAG_HIDDEN) != 0 && !dotted;
        if (local && hidden) {
            continue;
        }
        const bool snippet = item->source == COMP_SRC_SNIPPET;
        if (snippet && !triggered) {
            continue;
        }
        const bool typed = !snippet && slice_eq(text, prefix);
        if (local && typed) {
            continue;
        }
        ByteSlice filter = comp_string(comp, item->filter_off, item->filter_len);
        i32 score = 0;
        if (snippet) {
            const ByteSlice name_prefix = snippet_prefix(prefix);
            if (name_prefix.len > filter.len) {
                continue;
            }
            if (!slice_eq(slice_sub(filter, 0U, name_prefix.len), name_prefix)) {
                continue;
            }
            score = INT32_MAX;
        } else if (!picker_fuzzy_score(filter, prefix, &score)) {
            continue;
        }
        i32 match_score = score;
        if (prefix.len == 0) {
            match_score = 0;
        }
        CompMatch match = { .item = u32_from_u64(item_index), .score = match_score };
        TRY(ensure_buf(&comp->matches, comp->allocator));
        ExecStatus status = byte_buffer_append(
            comp->matches, slice_from_parts(reinterpret_cast(const u8*, &match), sizeof(match))
        );
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * recomputes matching completion candidates in score order for the current
 * prefix, closing the popup if nothing matches or the cursor moved back.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] ExecStatus comp_refilter(Workspace* workspace) {
    CompState* comp = &workspace->comp;
    assert(comp->open);
    EditCtx edit = editor_focus(workspace);
    i64 delta = 0;
    if (workspace->modal.mode != MODE_INSERT || !comp_cursor_context(&edit, comp, &delta)) {
        comp_close(workspace);
        return STATUS_OK;
    }
    i64 raw_plen = static_cast(i64, comp->word_back) + delta;
    if (raw_plen < 0) {
        comp_close(workspace);
        return STATUS_OK;
    }
    u64 plen = static_cast(u64, raw_plen);
    u64 head = sel_set_primary(edit.view->sel).head;
    u8 prefix_bytes[COMP_PATH_SCAN_MAX];
    if (plen > COMP_PATH_SCAN_MAX || plen > head) {
        comp_close(workspace);
        return STATUS_OK;
    }
    ExecStatus status = buffer_read(edit.buf, head - plen, plen, prefix_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    status = regather_words(workspace, &edit, plen);
    if (status != STATUS_OK) {
        return status;
    }
    ByteSlice prefix = slice_from_parts(prefix_bytes, plen);
    bool dotted = plen > 0 && prefix_bytes[0] == '.';
    status = collect_matches(comp, prefix, dotted);
    if (status != STATUS_OK) {
        return status;
    }
    if (comp_match_count(comp) > 1U) {
        sort_matches(
            comp,
            reinterpret_cast(
                CompMatch*, reinterpret_cast(void*, byte_buffer_mutable_data(comp->matches))
            ),
            comp_match_count(comp)
        );
    }
    comp->selected = 0;
    comp->scroll = 0;
    if (comp_match_count(comp) == 0 && !comp->incomplete) {
        comp_close(workspace);
    }
    return STATUS_OK;
}

/**
 * moves the popup selection up or down by one entry and adjusts scroll offset.
 *
 * @param workspace active workspace, must not be null.
 * @param down true to move toward later items, false toward earlier items.
 */
void comp_move(Workspace* workspace, bool down) {
    CompState* comp = &workspace->comp;
    u64 count = comp_match_count(comp);
    if (count == 0) {
        return;
    }
    if (down) {
        if (comp->selected + 1U >= count) {
            comp->selected = 0U;
        } else {
            comp->selected += 1U;
        }
    } else if (comp->selected == 0) {
        comp->selected = u32_from_u64(count - 1U);
    } else {
        comp->selected -= 1U;
    }
    if (comp->selected < comp->scroll) {
        comp->scroll = comp->selected;
    } else if (comp->selected >= comp->scroll + COMP_ROWS) {
        comp->scroll = comp->selected - COMP_ROWS + 1U;
    }
}

/**
 * dismisses the completion popup and clears any pending auto-open timer.
 *
 * @param workspace active workspace, must not be null.
 */
void comp_close(Workspace* workspace) {
    comp_state_reset(&workspace->comp);
    byte_buffer_clear(workspace->comp.dirs);
    workspace->comp.armed = false;
}

/**
 * dismisses the completion popup and LSP hover and signature popups.
 *
 * @param workspace active workspace, must not be null.
 */
void comp_close_popups(Workspace* workspace) {
    lsp_ui_close_all(workspace->lspui);
    comp_close(workspace);
}

/**
 * reports whether an LSP server supporting completion is attached.
 *
 * @param workspace active workspace, must not be null.
 * @return true when LSP completion can be requested.
 */
static bool has_lsp(Workspace* workspace) {
    return lfeat_can_complete(workspace->lsp);
}

/**
 * opens the completion popup for the primary cursor from buffer words, path
 * entries when a path precedes the cursor, and the language server.
 *
 * @param workspace active workspace, must not be null.
 * @param manual true when explicitly triggered by the user.
 * @return success on completion, or a buffer, directory, or LSP error.
 */
[[nodiscard]] ExecStatus comp_open(Workspace* workspace, bool manual) {
    if (workspace->modal.mode != MODE_INSERT) {
        return STATUS_OK;
    }
    EditCtx edit = editor_focus(workspace);
    CompCursor cursor = { 0 };
    ExecStatus status = comp_cursor(&edit, &cursor);
    if (status != STATUS_OK) {
        return status;
    }
    CompState* comp = &workspace->comp;
    bool continuing = comp->open && comp->path_mode && cursor.path_len > 0;
    comp_state_reset(comp);
    if (!continuing) {
        byte_buffer_clear(comp->dirs);
    }
    bool path = cursor.path_len > 0;
    comp->armed = false;
    comp->manual = manual;
    comp->path_mode = path;
    comp->buffer = edit.view->buffer.raw;
    comp->line_start = cursor.line_start;
    comp->req_col = cursor.col;
    if (path) {
        comp->word_back = cursor.path_back;
    } else {
        comp->word_back = cursor.word_back;
    }
    const bool bare_trigger = !manual && cursor.snip_at && cursor.word_back == 0U;
    const bool enough = cursor.word_back >= workspace->options.completion_min_chars;
    comp->want_local = manual || path;
    if (!bare_trigger && enough) {
        comp->want_local = true;
    }
    status = add_local(workspace, &edit, &cursor);
    if (status != STATUS_OK) {
        comp_close(workspace);
        return status;
    }
    comp->lsp_items = 0;
    comp->lsp_strings = 0;
    comp->open = true;
    status = comp_refilter(workspace);
    if (status != STATUS_OK) {
        return status;
    }
    bool lsp = !path && !bare_trigger && has_lsp(workspace);
    if (lsp) {
        status = lfeat_complete(workspace->lsp);
    } else if (manual && !comp->open) {
        ws_set_message(workspace, "no completions");
    }
    return status;
}

/**
 * prepares completion state for incoming LSP completion candidates matching
 * the given request cursor snapshot.
 *
 * @param workspace active workspace, must not be null.
 * @param cursor cursor snapshot captured for the request, must not be null.
 * @return success on reset.
 */
[[nodiscard]] ExecStatus comp_lsp_begin(Workspace* workspace, const CompCursor* cursor) {
    CompState* comp = &workspace->comp;
    EditCtx edit = editor_focus(workspace);
    comp_state_reset(comp);
    comp->path_mode = false;
    comp->buffer = edit.view->buffer.raw;
    comp->line_start = cursor->line_start;
    comp->req_col = cursor->col;
    comp->word_back = cursor->word_back;
    return STATUS_OK;
}

/**
 * appends local completion sources after LSP items, filters, and opens the
 * completion popup.
 *
 * @param workspace active workspace, must not be null.
 * @param incomplete true when the server reported an incomplete item list.
 * @return success on completion, or a local gather or filter error.
 */
[[nodiscard]] ExecStatus comp_lsp_finish(Workspace* workspace, bool incomplete) {
    CompState* comp = &workspace->comp;
    EditCtx edit = editor_focus(workspace);
    CompCursor cursor = { 0 };
    ExecStatus status = comp_cursor(&edit, &cursor);
    if (status != STATUS_OK) {
        comp_close(workspace);
        return status;
    }
    comp->lsp_items = comp_item_count(comp);
    comp->lsp_strings = byte_buffer_length(comp->strings);
    comp->seq = u32_from_u64(comp->lsp_items);
    comp->incomplete = incomplete;
    status = add_local(workspace, &edit, &cursor);
    if (status != STATUS_OK) {
        comp_close(workspace);
        return status;
    }
    comp->open = true;
    status = comp_refilter(workspace);
    if (status != STATUS_OK) {
        return status;
    }
    if (!comp->open && comp->manual) {
        ws_set_message(workspace, "no completions");
    }
    return STATUS_OK;
}

/**
 * reports whether scalar is valid inside a path completion token.
 *
 * @param scalar unicode scalar value to classify.
 * @return true when scalar may appear in a path token.
 */
static bool path_scalar(u32 scalar) {
    return scalar >= 0x80U || comp_path_byte(static_cast(u8, scalar));
}

/**
 * arms idle auto-completion timing when auto-completion is enabled and the
 * cursor prefix meets the configured minimum length.
 *
 * @param workspace active workspace, must not be null.
 * @param cursor cursor snapshot to evaluate, must not be null.
 */
static void arm_if_eligible(Workspace* workspace, const CompCursor* cursor) {
    CompState* comp = &workspace->comp;
    u32 min = workspace->options.completion_min_chars;
    bool path = cursor->path_len > 0 && cursor->path_len >= min;
    bool word = cursor->word_back > 0 && cursor->word_back >= min;
    comp->armed = workspace->options.auto_completion && (path || word);
    comp->armed_ns = workspace->timing.last_edit_ns;
}

/**
 * report whether the focused buffer has any snippet available by language.
 *
 * @param workspace active workspace.
 * @param edit focused edit context.
 * @return true when at least one snippet is visible.
 */
[[nodiscard]] static bool has_snippet(const Workspace* workspace, const EditCtx* edit) {
    ByteSlice language = slice_empty();
    static_cast(void, ws_buffer_language(workspace, edit->slot, &language));
    u32 index = 0U;
    SnipView view = { 0 };
    return snip_reg_next(workspace->snippets, language, &index, &view);
}

/**
 * reports whether the selected completion candidate is a snippet.
 *
 * @param workspace active workspace, must not be null.
 * @return true when a snippet is selected, false for other sources or no selection.
 */
[[nodiscard]] bool comp_snippet_selected(const Workspace* workspace) {
    const CompState* comp = &workspace->comp;
    if (comp->selected >= comp_match_count(comp)) {
        return false;
    }
    const u32 item = comp_matches(comp)[comp->selected].item;
    return comp_items(comp)[item].source == COMP_SRC_SNIPPET;
}

/**
 * reports whether the popup was opened by a snippet trigger alone, before
 * enough was typed to gather words and server items. a candidate the user has
 * moved to is left alone, since gathering resets the selection.
 *
 * @param workspace active workspace, must not be null.
 * @return true when the other sources are still missing from the popup.
 */
static bool awaits_words(const Workspace* workspace) {
    const CompState* comp = &workspace->comp;
    if (!comp->open || comp->want_local) {
        return false;
    }
    if (comp->selected != 0U) {
        return false;
    }
    return comp_snippet_selected(workspace);
}

/**
 * updates an open completion popup or arms idle auto-open after typing one
 * scalar, opening paths immediately on a slash and snippets on their trigger.
 *
 * @param workspace active workspace, must not be null.
 * @param scalar unicode scalar value that was typed.
 * @return success on completion, or a cursor, filter, or open error.
 */
[[nodiscard]] ExecStatus comp_on_typed(Workspace* workspace, u32 scalar) {
    CompState* comp = &workspace->comp;
    EditCtx edit = editor_focus(workspace);
    CompCursor cursor = { 0 };
    ExecStatus status = comp_cursor(&edit, &cursor);
    if (status != STATUS_OK) {
        return status;
    }
    bool word = scalar >= 0x80U || word_is_byte(static_cast(u8, scalar));
    if (comp->open) {
        if (comp->path_mode && scalar == '/') {
            if (workspace->options.auto_completion) {
                return comp_open(workspace, false);
            }
            return STATUS_OK;
        }
        bool keep = word;
        if (comp->path_mode) {
            keep = path_scalar(scalar);
        }
        if (keep) {
            status = comp_refilter(workspace);
        } else {
            comp_close(workspace);
        }
        if (status != STATUS_OK) {
            return status;
        }
        if (comp->open) {
            if (awaits_words(workspace)) {
                arm_if_eligible(workspace, &cursor);
            }
            return STATUS_OK;
        }
    }
    if (scalar == '/' && cursor.path_len > 0) {
        if (workspace->options.auto_completion) {
            return comp_open(workspace, false);
        }
    }
    if (scalar == '@') {
        const bool enabled = cursor.snip_at && workspace->options.auto_completion;
        if (enabled && has_snippet(workspace, &edit)) {
            return comp_open(workspace, false);
        }
    }
    arm_if_eligible(workspace, &cursor);
    return STATUS_OK;
}

/**
 * updates an open completion popup or re-arms idle auto-open after text is
 * deleted at the cursors.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a cursor or filter error.
 */
[[nodiscard]] ExecStatus comp_on_deleted(Workspace* workspace) {
    CompState* comp = &workspace->comp;
    ExecStatus status = STATUS_OK;
    if (comp->open) {
        status = comp_refilter(workspace);
        if (status != STATUS_OK || comp->open) {
            return status;
        }
    }
    EditCtx edit = editor_focus(workspace);
    CompCursor cursor = { 0 };
    status = comp_cursor(&edit, &cursor);
    if (status != STATUS_OK) {
        return status;
    }
    arm_if_eligible(workspace, &cursor);
    return STATUS_OK;
}

/**
 * converts the configured completion auto-open delay from milliseconds to
 * nanoseconds.
 *
 * @param workspace active workspace, must not be null.
 * @return completion delay in nanoseconds.
 */
static u64 delay_ns(const Workspace* workspace) {
    return static_cast(u64, workspace->options.completion_delay_ms) * NS_PER_MS_U64;
}

/**
 * opens a pending auto-open popup, or completes one holding only snippets, once
 * the completion delay has elapsed since the last keystroke.
 *
 * @param workspace active workspace, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return success on completion, or an open error.
 */
[[nodiscard]] ExecStatus comp_tick(Workspace* workspace, u64 now_ns) {
    CompState* comp = &workspace->comp;
    if (!comp->armed) {
        return STATUS_OK;
    }
    const bool blocked = comp->open && !awaits_words(workspace);
    if (workspace->modal.mode != MODE_INSERT || blocked) {
        comp->armed = false;
        return STATUS_OK;
    }
    if (!workspace->options.auto_completion) {
        comp->armed = false;
        return STATUS_OK;
    }
    if (now_ns < comp->armed_ns || now_ns - comp->armed_ns < delay_ns(workspace)) {
        return STATUS_OK;
    }
    comp->armed = false;
    return comp_open(workspace, false);
}

/**
 * returns milliseconds remaining until comp_tick would open the popup, or
 * negative one when no auto-open is armed.
 *
 * @param workspace active workspace, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return remaining wait in milliseconds, or negative one when idle.
 */
i32 comp_timeout_ms(const Workspace* workspace, u64 now_ns) {
    const CompState* comp = &workspace->comp;
    if (!comp->armed || workspace->modal.mode != MODE_INSERT) {
        return -1;
    }
    u64 deadline = comp->armed_ns + delay_ns(workspace);
    if (now_ns >= deadline) {
        return 0;
    }
    return i32_from_u64((deadline - now_ns + NS_PER_MS_U64 - 1U) / NS_PER_MS_U64);
}
