/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "textedit.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "workspace_internal.h"
#include "ws_bus.h"
#include "lsp/ui.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdlib.h>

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
        if (left->start < right->start) {
            return -1;
        }
        return 1;
    }
    if (left->end != right->end) {
        if (left->end < right->end) {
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

    TextEdit* items =
        reinterpret_cast(TextEdit*, reinterpret_cast(void*, byte_buffer_mutable_data(list->edits)));
    const u64 count = tedit_count(list);
    ByteBuffer* merged_text = nullptr;
    TRY(byte_buffer_create(list->allocator, 0, &merged_text));

    u64 kept = 0;
    ExecStatus status = STATUS_OK;
    for (u64 index = 0; index < count; index += 1U) {
        TextEdit current = items[index];
        const ByteSlice current_text = tedit_text(list, &current);
        const u64 text_offset = byte_buffer_length(merged_text);
        status = byte_buffer_append(merged_text, current_text);
        if (status != STATUS_OK) {
            break;
        }
        while (index + 1U < count && edits_can_merge(&current, &items[index + 1U])) {
            const TextEdit next = items[index + 1U];
            const ByteSlice next_text = tedit_text(list, &next);
            status = byte_buffer_append(merged_text, next_text);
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
        byte_buffer_destroy(merged_text);
        return status;
    }
    if (list->edits != nullptr) {
        const ExecStatus resize_status =
            byte_buffer_resize(list->edits, kept * static_cast(u64, sizeof(TextEdit)));
        assert(resize_status == STATUS_OK);
        static_cast(void, resize_status);
    }
    byte_buffer_destroy(list->text);
    list->text = merged_text;
    return STATUS_OK;
}

/**
 * encodes either the focused view's selections when it displays the edited
 * buffer or the fallback edit selection set into the workspace scratch buffer.
 *
 * @param workspace workspace holding view and scratch state, must not be null.
 * @param buffer target buffer identifier.
 * @param fallback edit selection set used when focus is elsewhere, must not be null.
 * @param blob destination scratch buffer cleared before encoding, must not be null.
 * @return success on encode, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus encode_undo_selections(
    const Workspace* workspace,
    BufferId buffer,
    const SelectionSet* fallback,
    ByteBuffer* blob
) {
    assert(workspace != nullptr);
    assert(fallback != nullptr);
    assert(blob != nullptr);

    byte_buffer_clear(blob);
    const View* focused = ws_view_const(workspace, session_focus(workspace->session));
    const SelectionSet* source = fallback;
    if (buffer_id_eq(focused->buffer, buffer)) {
        source = focused->sel;
    }
    return sel_set_encode(source, blob);
}

/**
 * encodes the selections to restore after the batch is redone into the workspace
 * scratch buffer, before any view has been remapped.
 *
 * @param workspace workspace holding view and scratch state, must not be null.
 * @param buffer target buffer identifier.
 * @param edits edit selection set used when focus is elsewhere, must not be null.
 * @param blob destination scratch buffer cleared before encoding, must not be null.
 * @return success on encode, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus encode_landed(
    const Workspace* workspace,
    BufferId buffer,
    const SelectionSet* edits,
    ByteBuffer* blob
) {
    assert(workspace != nullptr);
    assert(edits != nullptr);
    assert(blob != nullptr);

    const View* focused = ws_view_const(workspace, session_focus(workspace->session));
    if (!buffer_id_eq(focused->buffer, buffer)) {
        return encode_undo_selections(workspace, buffer, edits, blob);
    }
    SelectionSet* landed = nullptr;
    TRY(sel_set_clone(workspace->allocator, focused->sel, &landed));
    ExecStatus status =
        sel_set_map(landed, session_changes(workspace->session), SEL_MAP_FORWARD, ASSOC_BEFORE);
    if (status == STATUS_OK) {
        byte_buffer_clear(blob);
        status = sel_set_encode(landed, blob);
    }
    sel_set_destroy(landed);
    return status;
}

/**
 * executes a prepared batch of edits as a single undo group on the target
 * buffer and remaps all views displaying that buffer. the text stays as it was
 * when the batch cannot be committed.
 *
 * @param workspace workspace owning the target buffer, must not be null.
 * @param buffer target buffer identifier.
 * @param edits normalized selection set covering edited ranges, must not be null.
 * @param texts buffer of replacement byte slices matching the edits, must not be null.
 * @param count number of edits in the batch.
 * @return success on commit, or a buffer edit, sweep, remap, or allocation error.
 */
[[nodiscard]] static ExecStatus apply_group(
    Workspace* workspace,
    BufferId buffer,
    SelectionSet* edits,
    const ByteBuffer* texts,
    u64 count
) {
    assert(workspace != nullptr);
    assert(edits != nullptr);
    assert(texts != nullptr);

    TRY(ensure_buf(&workspace->scratch_buf, workspace->allocator));
    ByteBuffer* blob = workspace->scratch_buf;
    TRY(encode_undo_selections(workspace, buffer, edits, blob));
    const bool was_dirty = ws_buffer_dirty(workspace, buffer);
    Buffer* target = ws_buffer(workspace, buffer)->buf;
    BufferEdit group = { 0 };
    TRY(buffer_edit_begin(target, byte_buffer_slice(blob), &group));
    const ByteSlice* slices =
        reinterpret_cast(const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(texts)));
    ExecStatus status = sel_edit_sweep(
        target, edits, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
        (SelEditTexts){ slices, count }, session_changes(workspace->session)
    );
    if (status == STATUS_OK) {
        status = encode_landed(workspace, buffer, edits, blob);
    }
    if (status == STATUS_OK) {
        status = buffer_edit_commit(&group, byte_buffer_slice(blob), nullptr);
    }
    if (status != STATUS_OK) {
        buffer_edit_abort(&group);
        return status;
    }
    TRY(ws_remap_views(workspace, buffer, VIEW_NULL, session_changes(workspace->session)));
    if (ws_buffer_dirty(workspace, buffer) != was_dirty) {
        WsEvent dirty_evt = {
            .kind = WS_EVT_DIRTY_CHANGED,
            .buffer = buffer,
            .view = VIEW_NULL,
            .path = slice_empty(),
        };
        ws_bus_emit(workspace->bus, &dirty_evt);
    }
    return STATUS_OK;
}

/**
 * initializes an empty text edit list.
 *
 * @param list edit list to initialize, must not be null.
 */
void tedit_init(TextEditList* list, Allocator allocator) {
    assert(list != nullptr);

    *list = (TextEditList){ .allocator = allocator };
}

/**
 * releases all heap buffers owned by a text edit list.
 *
 * @param list edit list to destroy, must not be null.
 */
void tedit_destroy(TextEditList* list) {
    assert(list != nullptr);

    byte_buffer_destroy(list->edits);
    byte_buffer_destroy(list->text);
    list->edits = nullptr;
    list->text = nullptr;
}

/**
 * resets a text edit list to empty while retaining allocated buffer capacity.
 *
 * @param list edit list to clear, must not be null.
 */
void tedit_clear(TextEditList* list) {
    assert(list != nullptr);

    byte_buffer_clear(list->edits);
    byte_buffer_clear(list->text);
}

/**
 * returns the number of edits currently stored in a text edit list.
 *
 * @param list edit list to inspect, must not be null.
 * @return number of staged text edits.
 */
[[nodiscard]] u64 tedit_count(const TextEditList* list) {
    assert(list != nullptr);

    return byte_buffer_length(list->edits) / static_cast(u64, sizeof(TextEdit));
}

/**
 * returns a read-only pointer to the contiguous array of staged text edits.
 *
 * @param list edit list to inspect, must not be null.
 * @return pointer to staged edit entries, or null when empty.
 */
[[nodiscard]] const TextEdit* tedit_items(const TextEditList* list) {
    assert(list != nullptr);

    return reinterpret_cast(
        const TextEdit*, reinterpret_cast(const void*, byte_buffer_data(list->edits))
    );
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
    assert(edit->text_off <= byte_buffer_length(list->text));
    assert(edit->text_len <= byte_buffer_length(list->text) - edit->text_off);

    if (edit->text_len == 0) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(list->text) + edit->text_off, edit->text_len);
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
    u64 start,
    u64 end,
    ByteSlice text,
    u32 tag
) {
    assert(list != nullptr);
    assert(text.len == 0 || text.ptr != nullptr);

    const u64 count = tedit_count(list);
    if (count >= LSP_EDITS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }

    TRY(ensure_buf(&list->text, list->allocator));
    TRY(ensure_buf(&list->edits, list->allocator));
    const TextEdit edit = {
        .start = start,
        .end = end,
        .text_off = byte_buffer_length(list->text),
        .text_len = text.len,
        .order = u32_from_u64(count),
        .tag = tag,
    };
    ExecStatus status = byte_buffer_append(list->text, text);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(
        list->edits, slice_from_parts(reinterpret_cast(const u8*, &edit), sizeof(edit))
    );
    if (status != STATUS_OK) {
        const ExecStatus rollback = byte_buffer_resize(list->text, edit.text_off);
        assert(rollback == STATUS_OK);
        static_cast(void, rollback);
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
[[nodiscard]] ExecStatus tedit_prepare(TextEditList* list, u64 total, bool merge_touching) {
    assert(list != nullptr);

    TextEdit* items =
        reinterpret_cast(TextEdit*, reinterpret_cast(void*, byte_buffer_mutable_data(list->edits)));
    const u64 count = tedit_count(list);
    if (count > 1U) {
        qsort(items, static_cast(usize, count), sizeof(TextEdit), compare_edits);
    }
    for (u64 index = 0; index < count; index += 1U) {
        const bool invalid_range =
            items[index].start > items[index].end || items[index].end > total;
        const bool overlaps_previous = index > 0 && items[index].start < items[index - 1U].end;
        if (invalid_range || overlaps_previous) {
            return STATUS_ERR_INVALID;
        }
    }
    if (merge_touching) {
        return merge_edits(list);
    }
    return STATUS_OK;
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
    ByteBuffer* out_texts
) {
    assert(list != nullptr);
    assert(out_set != nullptr);
    assert(out_texts != nullptr);

    const TextEdit* items = tedit_items(list);
    const u64 count = tedit_count(list);
    ExecStatus status = byte_buffer_resize(out_texts, count * static_cast(u64, sizeof(ByteSlice)));
    if (status != STATUS_OK) {
        return status;
    }

    ByteSlice* texts =
        reinterpret_cast(ByteSlice*, reinterpret_cast(void*, byte_buffer_mutable_data(out_texts)));
    for (u64 index = 0; index < count; index += 1U) {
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
 * @param workspace workspace owning the target buffer, must not be null.
 * @param buffer target buffer identifier.
 * @param list staged edit list sorted and applied in place, must not be null.
 * @return success on commit or empty list, invalid if ranges fail validation,
 * or a sweep or out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_apply(Workspace* workspace, BufferId buffer, TextEditList* list) {
    assert(workspace != nullptr);
    assert(list != nullptr);
    assert(!ws_buffer_const(workspace, buffer)->group_open);

    const Buffer* target = ws_buffer_const(workspace, buffer)->buf;
    ExecStatus status = tedit_prepare(list, buffer_total_bytes(target), true);
    if (status != STATUS_OK || tedit_count(list) == 0) {
        return status;
    }

    SelectionSet* edits = nullptr;
    ByteBuffer* texts = nullptr;
    status = byte_buffer_create(workspace->allocator, 0, &texts);
    if (status == STATUS_OK) {
        status = sel_set_create(workspace->allocator, &edits);
    }
    if (status == STATUS_OK) {
        status = tedit_to_set(list, edits, texts);
    }
    if (status == STATUS_OK) {
        status = apply_group(workspace, buffer, edits, texts, tedit_count(list));
    }

    byte_buffer_destroy(texts);
    sel_set_destroy(edits);
    return status;
}
