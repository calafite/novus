/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#include "editor/textedit.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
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

/**
 * compares two staged text edits by start offset, then end offset, then
 * original insertion order for deterministic sorting.
 *
 * @param lhs pointer to first edit, must not be null.
 * @param rhs pointer to second edit, must not be null.
 * @return negative, zero, or positive ordering result for sorting.
 */
[[nodiscard]] static int compare_edits(const void* lhs, const void* rhs) {
    assert(lhs != nullptr);
    assert(rhs != nullptr);

    const TextEdit* left = lhs;
    const TextEdit* right = rhs;
    if (left->start != right->start) {
        return left->start < right->start ? -1 : 1;
    }
    if (left->end != right->end) {
        return left->end < right->end ? -1 : 1;
    }
    if (left->order != right->order) {
        return left->order < right->order ? -1 : 1;
    }
    return 0;
}

/**
 * reports whether two consecutive sorted edits can be combined into one edit.
 * touching edits merge only when at least one is a pure insertion so adjacent
 * replacements keep distinct sweep selections apart.
 *
 * @param current accumulated edit, must not be null.
 * @param next immediately following edit, must not be null.
 * @return true when both edits can be merged safely.
 */
[[nodiscard]] static bool edits_can_merge(const TextEdit* current, const TextEdit* next) {
    assert(current != nullptr);
    assert(next != nullptr);

    const bool touching = next->start == current->end;
    const bool has_insertion = current->start == current->end || next->start == next->end;
    return touching && has_insertion;
}

/**
 * merges consecutive touching insertion edits in a sorted and validated list
 * while preserving combined replacement text payloads.
 *
 * @param list validated and sorted edit list to compact, must not be null.
 * @return success on completion, or an out-of-memory error leaving the list
 * unchanged.
 */
[[nodiscard]] static ExecStatus merge_edits(TextEditList* list) {
    assert(list != nullptr);

    TextEdit* items = (TextEdit*)list->edits.data;
    const uint64_t count = tedit_count(list);
    HeapBuf merged_text = { 0 };
    heap_buf_init(&merged_text);

    uint64_t kept = 0;
    ExecStatus status = STATUS_OK;
    for (uint64_t index = 0; index < count; index += 1U) {
        TextEdit current = items[index];
        const ByteSlice current_text = tedit_text(list, &current);
        const uint64_t text_offset = merged_text.len;
        status = heap_buf_append(&merged_text, current_text.ptr, current_text.len);
        if (status != STATUS_OK) {
            break;
        }
        while (index + 1U < count && edits_can_merge(&current, &items[index + 1U])) {
            const TextEdit next = items[index + 1U];
            const ByteSlice next_text = tedit_text(list, &next);
            status = heap_buf_append(&merged_text, next_text.ptr, next_text.len);
            if (status != STATUS_OK) {
                break;
            }
            current.end = next.end;
            current.text_len += next.text_len;
            index += 1U;
        }
        if (status != STATUS_OK) {
            break;
        }
        current.text_off = text_offset;
        items[kept] = current;
        kept += 1U;
    }

    if (status != STATUS_OK) {
        heap_buf_destroy(&merged_text);
        return status;
    }
    list->edits.len = kept * (uint64_t)sizeof(TextEdit);
    heap_buf_destroy(&list->text);
    list->text = merged_text;
    return STATUS_OK;
}

/**
 * encodes either the focused view's selections when it displays the edited
 * buffer or the fallback edit selection set into the workspace scratch buffer.
 *
 * @param ws workspace holding view and scratch state, must not be null.
 * @param buffer target buffer identifier.
 * @param fallback edit selection set used when focus is elsewhere, must not be null.
 * @param blob destination scratch buffer cleared before encoding, must not be null.
 * @return success on encode, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus encode_undo_selections(
    const Workspace* ws,
    BufferId buffer,
    const SelectionSet* fallback,
    HeapBuf* blob
) {
    assert(ws != nullptr);
    assert(fallback != nullptr);
    assert(blob != nullptr);

    blob->len = 0;
    const View* focused = ws_view_const(ws, ws->focus);
    const bool use_view = buffer_id_eq(focused->buffer, buffer);
    ByteBuffer* encoded = nullptr;
    ExecStatus status = byte_buffer_create(allocator_heap(), 0U, &encoded);
    if (status != STATUS_OK) {
        return status;
    }
    status = sel_set_encode(use_view ? focused->sel : fallback, encoded);
    if (status == STATUS_OK) {
        const ByteSlice bytes = byte_buffer_slice(encoded);
        status = heap_buf_append(blob, bytes.ptr, bytes.len);
    }
    byte_buffer_destroy(encoded);
    return status;
}

/**
 * executes a prepared batch of edits as a single undo group on the target
 * buffer and remaps all views displaying that buffer.
 *
 * @param ws workspace owning the target buffer, must not be null.
 * @param buffer target buffer identifier.
 * @param edits normalized selection set covering edited ranges, must not be null.
 * @param texts buffer of replacement byte slices matching the edits, must not be null.
 * @param count number of edits in the batch.
 * @return success on commit, or a buffer edit, sweep, remap, or allocation error.
 */
[[nodiscard]] static ExecStatus apply_group(
    Workspace* ws,
    BufferId buffer,
    SelectionSet* edits,
    const HeapBuf* texts,
    uint64_t count
) {
    assert(ws != nullptr);
    assert(edits != nullptr);
    assert(texts != nullptr);

    BufferSlot* slot = ws_buffer(ws, buffer);
    HeapBuf* blob = &ws->scratch_buf;
    ExecStatus status = encode_undo_selections(ws, buffer, edits, blob);
    if (status != STATUS_OK) {
        return status;
    }
    status = buffer_begin_edit(slot->buf, slice_from_parts(blob->data, blob->len));
    if (status != STATUS_OK) {
        return status;
    }
    status = sel_edit_sweep(
        slot->buf, edits, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
        (SelEditTexts){ (const ByteSlice*)texts->data, count }, ws->changes
    );
    if (status != STATUS_OK) {
        return status;
    }
    status = ws_remap_views(ws, buffer, VIEW_NULL, ws->changes);
    if (status != STATUS_OK) {
        return status;
    }
    status = encode_undo_selections(ws, buffer, edits, blob);
    if (status != STATUS_OK) {
        return status;
    }
    return buffer_commit_edit(slot->buf, slice_from_parts(blob->data, blob->len), nullptr);
}

/**
 * initializes an empty text edit list.
 *
 * @param list edit list to initialize, must not be null.
 */
void tedit_init(TextEditList* list) {
    assert(list != nullptr);

    heap_buf_init(&list->edits);
    heap_buf_init(&list->text);
}

/**
 * releases all heap buffers owned by a text edit list.
 *
 * @param list edit list to destroy, must not be null.
 */
void tedit_destroy(TextEditList* list) {
    assert(list != nullptr);

    heap_buf_destroy(&list->edits);
    heap_buf_destroy(&list->text);
}

/**
 * resets a text edit list to empty while retaining allocated buffer capacity.
 *
 * @param list edit list to clear, must not be null.
 */
void tedit_clear(TextEditList* list) {
    assert(list != nullptr);

    list->edits.len = 0;
    list->text.len = 0;
}

/**
 * returns the number of edits currently stored in a text edit list.
 *
 * @param list edit list to inspect, must not be null.
 * @return number of staged text edits.
 */
[[nodiscard]] uint64_t tedit_count(const TextEditList* list) {
    assert(list != nullptr);

    return list->edits.len / (uint64_t)sizeof(TextEdit);
}

/**
 * returns a read-only pointer to the contiguous array of staged text edits.
 *
 * @param list edit list to inspect, must not be null.
 * @return pointer to staged edit entries, or null when empty.
 */
[[nodiscard]] const TextEdit* tedit_items(const TextEditList* list) {
    assert(list != nullptr);

    return (const TextEdit*)list->edits.data;
}

/**
 * returns the replacement text slice associated with an edit in the list.
 *
 * @param list edit list owning the text payload, must not be null.
 * @param edit edit descriptor belonging to the list, must not be null.
 * @return byte slice pointing into the list text storage.
 */
[[nodiscard]] ByteSlice tedit_text(const TextEditList* list, const TextEdit* edit) {
    assert(list != nullptr);
    assert(edit != nullptr);
    assert(edit->text_off <= list->text.len);
    assert(edit->text_len <= list->text.len - edit->text_off);

    return slice_from_parts(list->text.data + edit->text_off, edit->text_len);
}

/**
 * appends a replacement edit covering a byte range in pre-edit coordinates,
 * rolling back appended text bytes if recording the edit entry fails.
 *
 * @param list destination edit list, must not be null.
 * @param start inclusive start byte offset of the replaced range.
 * @param end exclusive end byte offset of the replaced range.
 * @param text replacement bytes; pointer must be valid when non-empty.
 * @param tag caller-defined label preserved across sorting, or zero for none.
 * @return success on append, overflow if edit capacity is exceeded, or an
 * out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_push(
    TextEditList* list,
    uint64_t start,
    uint64_t end,
    ByteSlice text,
    uint32_t tag
) {
    assert(list != nullptr);
    assert(text.len == 0 || text.ptr != nullptr);

    const uint64_t count = tedit_count(list);
    if (count >= LSP_EDITS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }

    const TextEdit edit = {
        .start = start,
        .end = end,
        .text_off = list->text.len,
        .text_len = text.len,
        .order = u32_from_u64(count),
        .tag = tag,
    };
    ExecStatus status = heap_buf_append(&list->text, text.ptr, text.len);
    if (status != STATUS_OK) {
        return status;
    }
    status = heap_buf_append(&list->edits, &edit, (uint64_t)sizeof(edit));
    if (status != STATUS_OK) {
        list->text.len = edit.text_off;
    }
    return status;
}

/**
 * sorts staged edits, validates ranges against buffer size, and optionally
 * merges touching insertion edits.
 *
 * @param list edit list to sort and validate, must not be null.
 * @param total total byte length of the target buffer.
 * @param merge_touching true to merge touching insertion edits for sweep safety.
 * @return success when valid, or an invalid-range or out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_prepare(TextEditList* list, uint64_t total, bool merge_touching) {
    assert(list != nullptr);

    TextEdit* items = (TextEdit*)list->edits.data;
    const uint64_t count = tedit_count(list);
    if (count > 1U) {
        qsort(items, (size_t)count, sizeof(TextEdit), compare_edits);
    }
    for (uint64_t index = 0; index < count; index += 1U) {
        const bool invalid_range =
            items[index].start > items[index].end || items[index].end > total;
        const bool overlaps_previous = index > 0 && items[index].start < items[index - 1U].end;
        if (invalid_range || overlaps_previous) {
            return STATUS_ERR_INVALID;
        }
    }
    return merge_touching ? merge_edits(list) : STATUS_OK;
}

/**
 * converts a prepared edit list into a normalized selection set and matching
 * array of replacement slices.
 *
 * @param list prepared edit list to convert, must not be null.
 * @param out_set destination selection set, must not be null.
 * @param out_texts destination byte buffer receiving replacement slices, must
 * not be null.
 * @return success on conversion, invalid if edits collapse during
 * normalization, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_to_set(
    const TextEditList* list,
    SelectionSet* out_set,
    HeapBuf* out_texts
) {
    assert(list != nullptr);
    assert(out_set != nullptr);
    assert(out_texts != nullptr);

    const TextEdit* items = tedit_items(list);
    const uint64_t count = tedit_count(list);
    ExecStatus status = heap_buf_resize(out_texts, count * (uint64_t)sizeof(ByteSlice));
    if (status != STATUS_OK) {
        return status;
    }

    ByteSlice* texts = (ByteSlice*)out_texts->data;
    for (uint64_t index = 0; index < count; index += 1U) {
        texts[index] = tedit_text(list, &items[index]);
        status = sel_set_push(out_set, sel_from_range(items[index].start, items[index].end, true));
        if (status != STATUS_OK) {
            return status;
        }
    }

    status = sel_set_normalize(out_set);
    if (status != STATUS_OK) {
        return status;
    }
    if (sel_set_count(out_set) != count) {
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}

/**
 * prepares and applies a text edit list to a buffer as a single undo group,
 * remapping all views displaying that buffer.
 *
 * @param ws workspace owning the target buffer, must not be null.
 * @param buffer target buffer identifier.
 * @param list staged edit list sorted and applied in place, must not be null.
 * @return success on commit or empty list, invalid if ranges fail validation,
 * or a sweep or out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_apply(Workspace* ws, BufferId buffer, TextEditList* list) {
    assert(ws != nullptr);
    assert(list != nullptr);
    assert(!ws_buffer_const(ws, buffer)->group_open);

    const Buffer* target = ws_buffer_const(ws, buffer)->buf;
    ExecStatus status = tedit_prepare(list, buffer_total_bytes(target), true);
    if (status != STATUS_OK || tedit_count(list) == 0) {
        return status;
    }

    SelectionSet* edits = nullptr;
    HeapBuf texts = { 0 };
    heap_buf_init(&texts);
    status = sel_set_create(allocator_heap(), &edits);
    if (status == STATUS_OK) {
        status = tedit_to_set(list, edits, &texts);
    }
    if (status == STATUS_OK) {
        status = apply_group(ws, buffer, edits, &texts, tedit_count(list));
    }

    heap_buf_destroy(&texts);
    sel_set_destroy(edits);
    return status;
}
