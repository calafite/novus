/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2027-01-01
 */
#include "words.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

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

static constexpr u64 SCAN_CHUNK = 4096;
static constexpr u32 HASH_SEED = 2166136261U;
static constexpr u32 HASH_PRIME = 16777619U;

typedef struct {
    u64 start;
    u64 length;
    u32 hash;
    u8 first;
    bool active;
} Run;

typedef struct {
    u64 lo;
    u64 hi;
} Span;

/**
 * reports whether a byte belongs to an identifier-like word.
 *
 * @param byte raw byte to classify.
 * @return true when byte is ASCII alphanumeric, underscore, or non-ASCII UTF-8.
 */
[[nodiscard]] bool word_is_byte(u8 byte) {
    const bool is_lower = byte >= 'a' && byte <= 'z';
    const bool is_upper = byte >= 'A' && byte <= 'Z';
    const bool is_digit = byte >= '0' && byte <= '9';
    if (is_lower || is_upper) {
        return true;
    }
    if (is_digit || byte == '_') {
        return true;
    }
    return byte >= 0x80U;
}

/**
 * initializes an empty invalid word index.
 *
 * @param index word index to initialize, must not be null.
 * @param allocator allocator used for occurrence storage.
 */
void words_init(WordIndex* index, Allocator allocator) {
    assert(index != nullptr);

    *index = (WordIndex){ .allocator = allocator };
}

/**
 * releases heap storage owned by a word index and marks it invalid.
 *
 * @param index word index to destroy, must not be null.
 */
void words_destroy(WordIndex* index) {
    assert(index != nullptr);

    byte_buffer_destroy(index->occ);
    index->occ = nullptr;
    index->valid = false;
}

/**
 * clears all cached words and marks the index invalid.
 *
 * @param index word index to invalidate, must not be null.
 */
void words_invalidate(WordIndex* index) {
    assert(index != nullptr);

    index->valid = false;
    byte_buffer_clear(index->occ);
}

/**
 * returns the number of word occurrences currently stored in the index.
 *
 * @param index word index to inspect, must not be null.
 * @return stored occurrence count.
 */
[[nodiscard]] u64 words_count(const WordIndex* index) {
    assert(index != nullptr);

    return byte_buffer_length(index->occ) / static_cast(u64, sizeof(WordOcc));
}

/**
 * returns a read-only pointer to the contiguous occurrence array.
 *
 * @param index word index to inspect, must not be null.
 * @return pointer to stored occurrences, or null when empty.
 */
[[nodiscard]] const WordOcc* words_items(const WordIndex* index) {
    assert(index != nullptr);

    return reinterpret_cast(
        const WordOcc*, reinterpret_cast(const void*, byte_buffer_data(index->occ))
    );
}

/**
 * appends a completed word run when its length and leading byte qualify.
 *
 * @param out destination buffer receiving WordOcc entries.
 * @param run completed word run to emit.
 * @return success, overflow when WORD_OCC_MAX is reached, or out-of-memory.
 */
[[nodiscard]] static ExecStatus emit_run(ByteBuffer* out, const Run* run) {
    const bool valid_len = run->length >= WORD_LEN_MIN && run->length <= WORD_LEN_MAX;
    const bool starts_digit = run->first >= '0' && run->first <= '9';
    if (!valid_len || starts_digit) {
        return STATUS_OK;
    }
    if (byte_buffer_length(out) / static_cast(u64, sizeof(WordOcc)) >= WORD_OCC_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    const WordOcc occ = {
        .start = run->start,
        .len = u32_from_u64(run->length),
        .hash = run->hash,
    };
    return byte_buffer_append(
        out, slice_from_parts(reinterpret_cast(const u8*, &occ), sizeof(occ))
    );
}

/**
 * scans one chunk of bytes and updates the active word run, emitting completed words.
 *
 * @param bytes slice of bytes read from the buffer starting at offset.
 * @param offset absolute buffer byte offset of bytes[0].
 * @param run mutable active word run state carried across chunks.
 * @param out destination buffer receiving WordOcc entries.
 * @return success, overflow, or an allocation error.
 */
[[nodiscard]] static ExecStatus scan_chunk(ByteSlice bytes, u64 offset, Run* run, ByteBuffer* out) {
    for (u64 index = 0; index < bytes.len; index += 1U) {
        const u8 byte = bytes.ptr[index];
        if (!word_is_byte(byte)) {
            if (run->active) {
                TRY(emit_run(out, run));
                run->active = false;
            }
            continue;
        }
        if (!run->active) {
            run->start = offset + index;
            run->hash = HASH_SEED;
            run->first = byte;
            run->length = 0;
            run->active = true;
        }
        run->hash = (run->hash ^ byte) * HASH_PRIME;
        run->length += 1U;
    }
    return STATUS_OK;
}

/**
 * scans a word-boundary-aligned byte range and emits all qualifying words.
 *
 * @param buffer source buffer to read from.
 * @param start inclusive start offset aligned to a word boundary.
 * @param end exclusive end offset aligned to a word boundary.
 * @param out destination buffer receiving WordOcc entries.
 * @return success, overflow, or a buffer read/OOM error.
 */
[[nodiscard]] static ExecStatus scan_range(
    const Buffer* buffer,
    u64 start,
    u64 end,
    ByteBuffer* out
) {
    u8 chunk[SCAN_CHUNK];
    Run run = { 0 };
    ExecStatus status = STATUS_OK;
    u64 offset = start;
    while (status == STATUS_OK && offset < end) {
        const u64 take = min_u64(SCAN_CHUNK, end - offset);
        status = buffer_read(buffer, offset, take, chunk);
        if (status == STATUS_OK) {
            status = scan_chunk(slice_from_parts(chunk, take), offset, &run, out);
        }
        offset += take;
    }
    if (status == STATUS_OK && run.active) {
        status = emit_run(out, &run);
    }
    return status;
}

/**
 * scans the full buffer and rebuilds the word index.
 *
 * @param index word index to populate, must not be null.
 * @param buffer source buffer to scan, must not be null.
 * @return success, overflow when caps are exceeded, or a read/OOM error.
 */
[[nodiscard]] ExecStatus words_rebuild(WordIndex* index, const Buffer* buffer) {
    assert(index != nullptr);
    assert(buffer != nullptr);

    words_invalidate(index);
    const u64 total = buffer_total_bytes(buffer);
    if (total > WORD_BUFFER_BYTES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(ensure_buf(&index->occ, index->allocator));
    const ExecStatus status = scan_range(buffer, 0, total, index->occ);
    if (status != STATUS_OK) {
        words_invalidate(index);
        return status;
    }
    index->total = total;
    index->valid = true;
    return STATUS_OK;
}

/**
 * rebuilds the word index when it is invalid or out of sync with buffer size.
 *
 * @param index word index to validate or rebuild, must not be null.
 * @param buffer source buffer, must not be null.
 * @return success, overflow when caps are exceeded, or a read/OOM error.
 */
[[nodiscard]] ExecStatus words_ensure(WordIndex* index, const Buffer* buffer) {
    assert(index != nullptr);
    assert(buffer != nullptr);

    if (index->valid && index->total == buffer_total_bytes(buffer)) {
        return STATUS_OK;
    }
    return words_rebuild(index, buffer);
}

/**
 * reports whether the byte at offset belongs to an identifier-like word.
 *
 * @param buffer source buffer to inspect.
 * @param offset byte offset to read.
 * @return true when reading succeeds and the byte is a word byte.
 */
[[nodiscard]] static bool byte_is_word_at(const Buffer* buffer, u64 offset) {
    u8 byte = 0;
    return buffer_read(buffer, offset, 1, &byte) == STATUS_OK && word_is_byte(byte);
}

/**
 * appends a dirty span to spans, merging with the previous entry if overlapping.
 *
 * @param spans buffer of sorted Span entries.
 * @param lo inclusive start byte offset.
 * @param hi exclusive end byte offset.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus push_span(ByteBuffer* spans, u64 lo, u64 hi) {
    const u64 count = byte_buffer_length(spans) / static_cast(u64, sizeof(Span));
    if (count > 0) {
        Span* list =
            reinterpret_cast(Span*, reinterpret_cast(void*, byte_buffer_mutable_data(spans)));
        Span* last = &list[count - 1U];
        if (lo <= last->hi) {
            last->hi = max_u64(hi, last->hi);
            return STATUS_OK;
        }
    }
    const Span span = { .lo = lo, .hi = hi };
    return byte_buffer_append(
        spans, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
    );
}

/**
 * collects word-boundary-widened byte spans covering all changed regions.
 *
 * @param buffer post-edit buffer.
 * @param changes committed change set in pre-edit coordinates.
 * @param spans destination buffer receiving merged Span entries.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus dirty_spans(
    const Buffer* buffer,
    const ChangeSet* changes,
    ByteBuffer* spans
) {
    const u64 total = buffer_total_bytes(buffer);
    const Change* items = change_set_items(changes);
    const u64* starts = change_set_new_starts(changes);
    const u64 count = change_set_count(changes);
    ExecStatus status = STATUS_OK;
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        u64 lo = starts[index];
        u64 hi = lo + items[index].inserted_len;
        assert(hi <= total);
        while (lo > 0 && byte_is_word_at(buffer, lo - 1U)) {
            lo -= 1U;
        }
        while (hi < total && byte_is_word_at(buffer, hi)) {
            hi += 1U;
        }
        status = push_span(spans, lo, hi);
    }
    return status;
}

/**
 * reports whether a word occurrence touches any entry in the change set,
 * advancing cursor monotonically through sorted changes.
 *
 * @param items sorted change array.
 * @param count number of entries in items.
 * @param cursor monotonic scan cursor updated in place.
 * @param occ word occurrence in pre-edit coordinates.
 * @return true when the occurrence overlaps or touches a change.
 */
[[nodiscard]] static bool touches_change(
    const Change* items,
    u64 count,
    u64* cursor,
    const WordOcc* occ
) {
    const u64 end = occ->start + occ->len;
    while (*cursor < count && items[*cursor].pos + items[*cursor].deleted_len < occ->start) {
        *cursor += 1U;
    }
    return *cursor < count && items[*cursor].pos <= end;
}

/**
 * copies word occurrences unaffected by changes and maps their start offsets
 * into post-edit coordinates.
 *
 * @param index existing word index in pre-edit coordinates.
 * @param changes committed change set.
 * @param kept destination buffer receiving shifted survivors.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus keep_survivors(
    const WordIndex* index,
    const ChangeSet* changes,
    ByteBuffer* kept
) {
    const Change* items = change_set_items(changes);
    const u64 count = change_set_count(changes);
    const WordOcc* occ = words_items(index);
    const u64 total = words_count(index);
    u64 cursor = 0;
    ChangeCursor map = { 0 };
    change_cursor_init(&map, changes, false);
    ExecStatus status = STATUS_OK;
    for (u64 item_index = 0; status == STATUS_OK && item_index < total; item_index += 1U) {
        if (touches_change(items, count, &cursor, &occ[item_index])) {
            continue;
        }
        WordOcc moved = occ[item_index];
        moved.start = change_cursor_map(&map, occ[item_index].start, ASSOC_BEFORE);
        status = byte_buffer_append(
            kept, slice_from_parts(reinterpret_cast(const u8*, &moved), sizeof(moved))
        );
    }
    return status;
}

/**
 * reports whether the merge step should take the next entry from the left list.
 *
 * @param left left occurrence array.
 * @param left_pos current index into left.
 * @param left_count length of left.
 * @param right right occurrence array.
 * @param right_pos current index into right.
 * @param right_count length of right.
 * @return true when left should be picked next.
 */
[[nodiscard]] static bool pick_left(
    const WordOcc* left,
    u64 left_pos,
    u64 left_count,
    const WordOcc* right,
    u64 right_pos
) {
    if (left_pos >= left_count) {
        return false;
    }
    return left[left_pos].start < right[right_pos].start;
}

/**
 * merges two sorted WordOcc buffers into out, enforcing WORD_OCC_MAX.
 *
 * @param first first sorted occurrence buffer.
 * @param second second sorted occurrence buffer.
 * @param out destination buffer receiving merged occurrences.
 * @return success, overflow when caps are exceeded, or out-of-memory.
 */
[[nodiscard]] static ExecStatus merge_sorted(
    const ByteBuffer* first,
    const ByteBuffer* second,
    ByteBuffer* out
) {
    const WordOcc* left =
        reinterpret_cast(const WordOcc*, reinterpret_cast(const void*, byte_buffer_data(first)));
    const WordOcc* right =
        reinterpret_cast(const WordOcc*, reinterpret_cast(const void*, byte_buffer_data(second)));
    const u64 left_count = byte_buffer_length(first) / static_cast(u64, sizeof(WordOcc));
    const u64 right_count = byte_buffer_length(second) / static_cast(u64, sizeof(WordOcc));
    if (left_count + right_count > WORD_OCC_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus status = byte_buffer_reserve(out, (left_count + right_count) * sizeof(WordOcc));
    u64 left_pos = 0;
    u64 right_pos = 0;
    while (status == STATUS_OK) {
        if (left_pos >= left_count && right_pos >= right_count) {
            break;
        }
        bool take_left = right_pos >= right_count;
        if (!take_left) {
            take_left = pick_left(left, left_pos, left_count, right, right_pos);
        }
        const WordOcc* chosen = nullptr;
        if (take_left) {
            chosen = &left[left_pos];
            left_pos += 1U;
        } else {
            chosen = &right[right_pos];
            right_pos += 1U;
        }
        status = byte_buffer_append(
            out, slice_from_parts(reinterpret_cast(const u8*, chosen), sizeof(WordOcc))
        );
    }
    return status;
}

/**
 * updates the word index incrementally after a committed change set whose
 * coordinates describe the pre-edit buffer.
 *
 * @param index word index to update, must not be null.
 * @param buffer buffer already reflecting the committed changes.
 * @param changes committed change set in pre-edit coordinates.
 * @return success, or a read/OOM error, which leaves the index invalid.
 */
[[nodiscard]] ExecStatus words_on_changes(
    WordIndex* index,
    const Buffer* buffer,
    const ChangeSet* changes
) {
    assert(index != nullptr);
    assert(buffer != nullptr);
    assert(changes != nullptr);

    if (!index->valid) {
        return STATUS_OK;
    }
    const u64 total = buffer_total_bytes(buffer);
    if (total > WORD_BUFFER_BYTES_MAX) {
        words_invalidate(index);
        return STATUS_OK;
    }
    ByteBuffer* kept = nullptr;
    ByteBuffer* fresh = nullptr;
    ByteBuffer* spans = nullptr;
    ByteBuffer* merged = nullptr;
    ExecStatus status = byte_buffer_create(index->allocator, 0, &kept);
    if (status == STATUS_OK) {
        status = byte_buffer_create(index->allocator, 0, &fresh);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(index->allocator, 0, &spans);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(index->allocator, 0, &merged);
    }
    if (status == STATUS_OK) {
        status = keep_survivors(index, changes, kept);
    }
    if (status == STATUS_OK) {
        status = dirty_spans(buffer, changes, spans);
    }
    const Span* list =
        reinterpret_cast(const Span*, reinterpret_cast(const void*, byte_buffer_data(spans)));
    const u64 span_count = byte_buffer_length(spans) / static_cast(u64, sizeof(Span));
    for (u64 span_index = 0; status == STATUS_OK && span_index < span_count; span_index += 1U) {
        status = scan_range(buffer, list[span_index].lo, list[span_index].hi, fresh);
    }
    if (status == STATUS_OK) {
        status = merge_sorted(kept, fresh, merged);
    }
    if (status == STATUS_OK) {
        ByteBuffer* previous = index->occ;
        index->occ = merged;
        merged = previous;
        index->total = total;
    } else {
        words_invalidate(index);
    }
    if (status == STATUS_ERR_OVERFLOW) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(kept);
    byte_buffer_destroy(fresh);
    byte_buffer_destroy(spans);
    byte_buffer_destroy(merged);
    return status;
}

/**
 * updates the word index after undo or redo steps.
 *
 * @param index word index to update, must not be null.
 * @param buffer buffer already reflecting the undo or redo steps.
 * @param steps array of applied undo steps.
 * @param count number of entries in steps.
 * @return success, or a read/OOM error, which leaves the index invalid.
 */
[[nodiscard]] ExecStatus words_on_steps(
    WordIndex* index,
    const Buffer* buffer,
    const UndoStep* steps,
    u64 count
) {
    assert(index != nullptr);
    assert(buffer != nullptr);

    if (!index->valid) {
        return STATUS_OK;
    }
    if (count != 1U) {
        words_invalidate(index);
        return STATUS_OK;
    }
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buffer), steps[0].node_id);
    if (!steps[0].is_inverse) {
        return words_on_changes(index, buffer, undo_node_changes(node));
    }
    ChangeSet* inverse = nullptr;
    ExecStatus status = change_set_invert(index->allocator, undo_node_changes(node), &inverse);
    if (status == STATUS_OK) {
        status = words_on_changes(index, buffer, inverse);
    } else {
        words_invalidate(index);
    }
    change_set_destroy(inverse);
    return status;
}
